// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeDunes/Runtime.h>
#include <ComputeGraph/Timeline.h>
#include "Initial.h"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace Maho::ComputeDunes
{
namespace
{
using FSnapshot=FDuneRuntime::FSnapshot;
using FRing=std::array<FSnapshot,DustLifetime+1>;
constexpr std::uint32_t Magic=0x52554E44, Format=1; // DNUR v1
constexpr std::size_t HeaderBytes=44;
static_assert(HeaderBytes+Side*Side*8+DustLifetime*(12+12*MaxPrints)+8<=MaxCheckpointBytes);
}

struct FDuneRuntime::FImpl
{
    Compute::FGraph Plan;
    Compute::TResourceRef<FField> Prior=Plan.Input<FField>("Dunes.Prior");
    Compute::TResourceRef<FForcing> Input=Plan.Input<FForcing>("Dunes.Input");
    Compute::TResourceRef<FField> Next=Plan.Add<FField>("Dunes.Transport",{Prior,Input},[](Compute::FContext& C)
    {
        FField Out;
        return Advance(C.Read<FField>(0),C.Read<FForcing>(1),Out) && C.Write(std::move(Out));
    },1,Compute::EPolicy::Evolution);
    Compute::TTimeline<FField> Clock;
    Compute::TTimeline<FField>::FTicket Ticket;
    Compute::FRevision RecipeId{},Serial{};
    FReplayWindow Window;
    FRing Ring{};
    FSnapshot Staged;
    FForcing Pending;

    FImpl()
    {
        std::string Error;
        if (!Plan.Compile(Error,{.Recording=false})) throw std::runtime_error(Error);
    }

    bool Install(Compute::FRevision Id,FReplayWindow History)
    {
        // Rebuild the short ring as well as the current field. Otherwise the
        // next tick could not advance the start of the retained window.
        FRing Frames{};
        auto State=std::make_shared<const FField>(History.Base);
        Frames[State->Step%Frames.size()]=State;
        for (const auto& Force:History.Inputs)
        {
            auto New=std::make_shared<FField>();
            if (!Advance(*State,Force,*New)) return false;
            State=std::move(New);
            Frames[State->Step%Frames.size()]=State;
        }
        History.Inputs.reserve(DustLifetime);
        if (!Clock.Reset({State,1,State->Step})) return false;
        Ticket={};
        RecipeId=Id;
        Serial=1;
        Window=std::move(History);
        Ring=std::move(Frames);
        Staged.reset();
        Pending={};
        return true;
    }
};

FDuneRuntime::FDuneRuntime():Impl(std::make_unique<FImpl>()) {}
FDuneRuntime::~FDuneRuntime()=default;

bool FDuneRuntime::Reset(FRecipe Recipe,FSnapshot Initial)
{
    const auto Id=Identify(Recipe);
    if (!Id) return false;
    // Reject a mismatched caller-supplied initial state before replacing the world.
    const auto Expected=Generate(Recipe);
    if (Initial && *Initial!=Expected) return false;
    return Impl->Install(Id,{Initial ? *Initial:Expected,{}});
}

FDuneRuntime::FSnapshot FDuneRuntime::Current() const noexcept {return Impl->Clock.Current().Value;}
const FReplayWindow& FDuneRuntime::History() const noexcept {return Impl->Window;}

FDuneRuntime::FSnapshot FDuneRuntime::Prepare(std::uint64_t Step,const FForcing& Input)
{
    auto& S=*Impl;
    if (!Current() || S.Staged || !Step || Step-1!=S.Clock.Current().Step ||
        !Valid(Input) || S.Serial==std::numeric_limits<Compute::FRevision>::max()) return {};
    auto Run=S.Clock.Begin(S.Plan,S.Prior);
    const auto Version=++S.Serial;
    if (!Run.BindSample<FForcing>(S.Input,{std::make_shared<const FForcing>(Input),Version,Step},{Step,0})
        || !Run.Require(S.Next) || !Run.Execute()) return {};
    auto Result=Run.Get<FField>(S.Next);
    if (!Result || Result->Step!=Step) return {};
    S.Pending=Input;
    if (!S.Clock.Stage(std::move(Run),S.Next,Version,S.Ticket)) return {};
    S.Staged=Result;
    return Result;
}

bool FDuneRuntime::Confirm(const FSnapshot& Candidate)
{
    auto& S=*Impl;
    if (!Candidate || S.Staged!=Candidate || !S.Clock.Confirm(S.Ticket,Candidate->Step)) return false;
    auto& Window=S.Window;
    S.Ring[Candidate->Step%S.Ring.size()]=Candidate;
    if (Window.Inputs.size()==DustLifetime)
    {
        Window.Base=*S.Ring[(Candidate->Step-DustLifetime)%S.Ring.size()];
        Window.Inputs.erase(Window.Inputs.begin());
    }
    Window.Inputs.push_back(std::move(S.Pending));
    S.Staged.reset();
    return true;
}

bool FDuneRuntime::Cancel(const FSnapshot& Candidate) noexcept
{
    if (!Candidate || Impl->Staged!=Candidate || !Impl->Clock.Cancel(Impl->Ticket)) return false;
    Impl->Staged.reset();
    Impl->Pending={};
    return true;
}

bool FDuneRuntime::Query(std::span<const FPoint> Points,std::span<FCell> Out) const noexcept
{
    const auto State=Current();
    if (!State || Points.empty() || Points.size()>MaxProbes || Out.size()!=Points.size()) return false;
    std::array<FCell,MaxProbes> Results;
    for (std::size_t I=0; I<Points.size(); ++I)
        if (!SampleAt(*State,Points[I].X,Points[I].Y,Results[I])) return false;
    std::copy_n(Results.begin(),Points.size(),Out.begin());
    return true;
}

bool FDuneRuntime::Save(std::vector<std::byte>& Bytes) const
{
    if (!Current() || Impl->Staged) return false;
    const auto& W=History();
    std::vector<std::byte> Payload;
    Payload.reserve(MaxCheckpointBytes);
    FAssetBinaryWriter Writer(Payload);
    Writer.WriteU32(Magic);
    Writer.WriteU32(Format);
    Writer.WriteU64(Impl->RecipeId);
    Writer.WriteU32(Side);
    Writer.WriteU32(DustLifetime);
    Writer.WriteU64(W.Base.Step);
    Writer.WriteU64(Current()->Step);
    Writer.WriteU32(static_cast<std::uint32_t>(W.Inputs.size()));
    for (const auto& C:W.Base.Cells)
    {
        Writer.WriteF32(C.Height);
        Writer.WriteF32(C.Wetness);
    }
    for (const auto& F:W.Inputs)
    {
        Writer.WriteF32(F.Wind);
        Writer.WriteF32(F.Rain);
        Writer.WriteU32(static_cast<std::uint32_t>(F.Prints.size()));
        for (const auto& P:F.Prints)
        {
            Writer.WriteU32(P.X);
            Writer.WriteU32(P.Y);
            Writer.WriteF32(P.Depth);
        }
    }
    Writer.WriteU64(ComputeAssetHash64(Payload.data(),Payload.size()));
    Bytes=std::move(Payload);
    return true;
}

bool FDuneRuntime::Restore(FRecipe Expected,std::span<const std::byte> Bytes)
{
    if (Bytes.size()<HeaderBytes+Side*Side*8+8 || Bytes.size()>MaxCheckpointBytes) return false;
    const auto Payload=Bytes.first(Bytes.size()-8);
    FAssetBinaryReader Trailer(Bytes.last(8)),Reader(Payload);
    std::uint64_t Digest{},Id{},Step{};
    std::uint32_t Tag{},Revision{},Width{},Lifetime{},Count{};
    FReplayWindow W;
    if (!Trailer.ReadU64(Digest) || Digest!=ComputeAssetHash64(Payload.data(),Payload.size()) ||
        !Reader.ReadU32(Tag) || Tag!=Magic || !Reader.ReadU32(Revision) || Revision!=Format ||
        !Reader.ReadU64(Id) || !Id || Id!=Identify(Expected) || !Reader.ReadU32(Width) || Width!=Side ||
        !Reader.ReadU32(Lifetime) || Lifetime!=DustLifetime || !Reader.ReadU64(W.Base.Step) ||
        !Reader.ReadU64(Step) || !Reader.ReadU32(Count) ||
        Count!=std::min<std::uint64_t>(Step,DustLifetime) || W.Base.Step!=Step-Count) return false;
    for (auto& C:W.Base.Cells)
        if (!Reader.ReadF32(C.Height) || !Reader.ReadF32(C.Wetness)) return false;
    if (!Valid(W.Base) || (!W.Base.Step && W.Base!=Generate(Expected))) return false;
    W.Inputs.resize(Count);
    for (auto& F:W.Inputs)
    {
        std::uint32_t N{};
        if (!Reader.ReadF32(F.Wind) || !Reader.ReadF32(F.Rain) || !Reader.ReadU32(N) || N>MaxPrints)
            return false;
        F.Prints.resize(N);
        for (auto& P:F.Prints)
            if (!Reader.ReadU32(P.X) || !Reader.ReadU32(P.Y) || !Reader.ReadF32(P.Depth)) return false;
        if (!Valid(F)) return false;
    }
    return !Reader.Remaining() && Impl->Install(Id,std::move(W));
}

FForcing WalkStep(std::uint64_t Step)
{
    if (!Step) return {};
    const auto I=static_cast<std::uint32_t>((Step-1)%256);
    FForcing F;
    if (I>=128)
    {
        F.Wind=I%32<16 ? .7f:-.65f;
        F.Rain=I%37==0 ? .75f:0.f;
    }
    const unsigned Count=I<128 ? 1u:MaxPrints;
    for (unsigned J=0; J<Count; ++J)
        F.Prints.push_back({1+(I*7+J*3)%15,1+(I/5+J*7)%15,I<128 ? .0125f:.00625f});
    return F;
}
} // namespace Maho::ComputeDunes
