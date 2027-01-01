// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeWeather/Weather.h>
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace Maho::ComputeWeather
{
FSample Create(std::uint32_t Width, std::uint32_t Height, float LooseDepth)
{
    auto Snow = ComputeSnow::MakeField(Width,Height,1.f,{LooseDepth,0});
    if (Snow.Cells.empty()) return {};
    auto Water = ComputeField::MakeField(Width,Height);
    if (Water.Cells.empty()) return {};
    return {std::make_shared<const FState>(FState{std::move(Snow),std::move(Water)}),1,0};
}

bool Advance(const FState& Previous, const FForcing& Inputs, FState& Next)
{
    const auto& Old = Previous.Snow;
    const auto& Water = Previous.Water;
    const auto& Tracks = Inputs.Tracks;
    if (&Previous==&Next || !ComputeField::IsValid(Water) || Water.Step==UINT32_MAX ||
        Old.Step!=Water.Step || Old.Width!=Water.Width || Old.Height!=Water.Height ||
        Old.Spacing!=1.f || Tracks.Step!=Old.Step+1 || Inputs.Rain.size()>ComputeSnow::MaxBatch) return false;
    for (const auto& Event:Inputs.Rain)
        if (Event.Step!=Tracks.Step || !ComputeField::IsValid(Event,Water)) return false;

    FState Candidate;
    if (!ComputeSnow::Advance(Old,Tracks,{Tracks.Step,Old.LastFlake,{}},Candidate.Snow)) return false;
    auto Pulses = Inputs.Rain;
    for (std::uint32_t I=0; I<Old.Cells.size(); ++I)
    {
        const float Compression = Candidate.Snow.Cells[I].Compaction - Old.Cells[I].Compaction;
        if (Compression>0.f)
            Pulses.push_back({static_cast<std::uint32_t>(Tracks.Step),I%Old.Width,I/Old.Width,.125f*Compression});
    }
    if (!ComputeField::Advance(Water,Pulses,Candidate.Water)) return false;
    Next = std::move(Candidate);
    return true;
}

bool SampleAt(const FState& State,float U,float V,FCell& Out) noexcept
{
    const auto& Water=State.Water;
    const auto& Snow=State.Snow;
    if (!(U>=0 && U<=1 && V>=0 && V<=1) || Snow.Step!=Water.Step || !Snow.Width || !Snow.Height ||
        Snow.Cells.size()>ComputeSnow::MaxCells || Snow.Cells.size()!=std::uint64_t(Snow.Width)*Snow.Height ||
        !Water.Width || !Water.Height || Water.Cells.size()>ComputeField::MaxCells ||
        Water.Cells.size()!=std::uint64_t(Water.Width)*Water.Height) return false;
    const auto Read=[&](const auto& Field,auto Get,float& A,float& B)
    {
        const auto X=U*float(Field.Width-1), Y=V*float(Field.Height-1);
        const auto I=std::uint32_t(X), J=std::uint32_t(Y);
        const auto R=std::min(I+1,Field.Width-1), T=std::min(J+1,Field.Height-1);
        const auto Fx=X-float(I), Fy=Y-float(J);
        float P[4]{}, Q[4]{};
        if (!Get(I,J,P[0],Q[0]) || !Get(R,J,P[1],Q[1]) ||
            !Get(I,T,P[2],Q[2]) || !Get(R,T,P[3],Q[3])) return false;
        const auto Filter=[&](const float* Row)
        {
            return std::lerp(std::lerp(Row[0],Row[1],Fx),std::lerp(Row[2],Row[3],Fx),Fy);
        };
        A=Filter(P);
        B=Filter(Q);
        return std::isfinite(A) && std::isfinite(B);
    };
    FCell Result;
    if (!Read(Snow,[&](auto X,auto Y,float& D,float& P)
        {
            ComputeSnow::FCell Cell;
            if (!ComputeSnow::Probe(Snow,{X,Y},Cell)) return false;
            D=Cell.Depth;
            P=Cell.Compaction;
            return true;
        },Result.Depth,Result.Packing)) return false;
    if (!Read(Water,[&](auto X,auto Y,float& H,float& Speed)
        {
            const auto Cell=Water.Cells[Y*Water.Width+X];
            H=Cell.Height;
            Speed=Cell.Velocity;
            return std::isfinite(H) && std::isfinite(Speed);
        },Result.Wave,Result.Velocity)) return false;
    Out=Result;
    return true;
}

namespace
{
using namespace Compute;

std::shared_ptr<const Expr::FProgram> Build(std::initializer_list<std::string_view> Outputs)
{
    Expr::FBuilder B;
    const auto Velocity = B.Argument("Velocity");
    const auto Packing = B.Argument("Packing");
    const auto Depth = B.Argument("Depth");
    const auto Wave = B.Argument("Wave");
    const auto Along = B.Argument("Along");
    const auto Wind = B.Capture("Wind");
    const auto Tint = B.Capture("Tint");
    B.Output("Lean",(Velocity+Wind)*(1.f-Packing*.5f)*Along);
    B.Output("Lift",Depth*.5f+Wave*.25f);
    B.Output("Red",Saturate(.125f+.5f*Packing));
    B.Output("Green",Saturate(Depth+Tint));
    B.Output("Blue",Saturate(.5f+Wave));
    auto Program = std::make_shared<Expr::FProgram>();
    std::string Error;
    if (!B.Compile(Outputs,*Program,Error)) throw std::runtime_error(Error);
    return Program;
}

bool Integrate(FContext& C)
{
    FState Candidate;
    return Advance(C.Read<FState>(0),C.Read<FForcing>(1),Candidate) && C.Write(std::move(Candidate));
}

bool Sample(FContext& C)
{
    const auto& State = C.Read<FState>(0);
    const auto& Water = State.Water;
    const auto Point = C.Read<ComputeSnow::FProbe>(1);
    ComputeSnow::FCell Snow;
    if (Water.Width!=State.Snow.Width || Water.Height!=State.Snow.Height ||
        Water.Step!=State.Snow.Step || !ComputeSnow::Probe(State.Snow,Point,Snow) ||
        Water.Cells.size()!=State.Snow.Cells.size()) return false;
    const auto W = Water.Cells[Point.Y*Water.Width+Point.X];
    return std::isfinite(W.Height) && std::isfinite(W.Velocity) &&
        C.Write(FCell{W.Velocity,Snow.Compaction,Snow.Depth,W.Height});
}

bool Bend(const Expr::FProgram& Program,FContext& C)
{
    const auto Cell = C.Read<FCell>(0);
    const auto Wind = C.Read<float>(1);
    if (!std::isfinite(Wind)) return false;
    const std::array<Expr::FValue,6> Args{Cell.Velocity,Cell.Packing,Cell.Depth,Cell.Wave,1.f,Wind};
    std::array<Expr::FValue,2> Outputs{};
    std::string Error;
    if (!Program.Evaluate(Args,Outputs,Error)) return false;
    const FStem Result{Outputs[0].Data[0],Outputs[1].Data[0]};
    // These conservative axis bounds are part of the rendered mesh envelope.
    if (!(std::abs(Result.Lean)<=.375f && std::abs(Result.Lift)<=.25f)) return false;
    return C.Write(Result);
}

bool Shade(const Expr::FProgram& Program,FContext& C)
{
    const auto Cell = C.Read<FCell>(0);
    const auto Tint = C.Read<float>(1);
    if (!(Tint>=0 && Tint<=1)) return false;
    const std::array<Expr::FValue,4> Args{Cell.Packing,Cell.Depth,Cell.Wave,Tint};
    std::array<Expr::FValue,3> Outputs{};
    std::string Error;
    return Program.Evaluate(Args,Outputs,Error) &&
        C.Write(FColor{Outputs[0].Data[0],Outputs[1].Data[0],Outputs[2].Data[0]});
}

bool Project(FContext& C)
{
    const auto Stem = C.Read<FStem>(0);
    const auto View = C.Read<FView>(1);
    if (!(View.Scale>0 && View.Scale<=1 && std::abs(View.Shift)<=1)) return false;
    return C.Write(FProjection{View.Shift,View.Shift+View.Scale*Stem.Lean,.5f+Stem.Lift});
}
}

FPlan::FPlan()
    : Deformation(Build({"Lean","Lift"}))
    , Appearance(Build({"Red","Green","Blue"}))
    , Previous(Graph.Input<FState>("Weather.World"))
    , Forcing(Graph.Input<FForcing>("Weather.Events"))
    , Next(Graph.Add<FState>("Weather.Integrate",{Previous,Forcing},Integrate,1,Compute::EPolicy::Evolution))
    , Point(Graph.Input<ComputeSnow::FProbe>("Weather.Cell"))
    , Probe(Graph.Add<FCell>("Weather.Sample",{Previous,Point},Sample))
    , Wind(Graph.Input<float>("Weather.Wind"))
    , Tint(Graph.Input<float>("Weather.Tint"))
    , Stem(Graph.Add<FStem>("Weather.Bend",{Probe,Wind},[P=Deformation](Compute::FContext& C){return Bend(*P,C);}))
    , Color(Graph.Add<FColor>("Weather.Shade",{Probe,Tint},[P=Appearance](Compute::FContext& C){return Shade(*P,C);}))
    , Camera(Graph.Input<FView>("Weather.Camera",true))
    , Projection(Graph.Add<FProjection>("Weather.Project",{Stem,Camera},Project))
{
    std::string Error;
    if (!Graph.Compile(Error,{.Recording=false})) throw std::runtime_error(Error);
}
} // namespace Maho::ComputeWeather
