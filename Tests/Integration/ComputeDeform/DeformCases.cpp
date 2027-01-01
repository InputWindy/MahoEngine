// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <ComputeGraph/Expression.h>
#include "Fixture.h"

namespace DeformCases
{
using Maho::Geometry::CompileDeformedSurface;
using Maho::Geometry::FDeformation;

void CheckAuthoring()
{
    FMaterialSource Base{.Name="Plane"};
    FMaterialSourceError Why;
    const auto Plain=CompileDeformedSurface(Base,{},Why);
    Require(Plain && Plain->Silhouette.WorldPositionOffset.empty() && Plain->Silhouette.MaxDisplacement==0,
        "empty composition changed the base program");
    const auto Reject=[&](FDeformation Step)
    {
        if (CompileDeformedSurface(Base,{&Step,1},Why) || Why.Reason.empty())
            throw std::runtime_error("accepted invalid deformation: "+Step.Body);
    };
    Reject({"offset.x=1.;",0});
    Reject({"offset.x=1.;",-1});
    Reject({"offset.x=1.;",NAN});
    Reject({"offset.x=1.;",INFINITY});
    Reject({"/* offset */",1});
    Reject({"offset.x=GetValue(Missing);",1});
    Reject({"offset.x=float(GetInstanceWord());",1});
    Reject({"offset.x=gl_Position.x;",1});
    Reject({"offset.x=geomTotal.x;",1});
    Reject({"offset.x=0.; break;",1});
    Reject({"offset.x=0.; } {",1});
    Reject({"offset.x=0.; /*",1});
    const std::array<FDeformation,2> Overflow{{{"offset.x=0.;",std::numeric_limits<float>::max()},
                                               {"offset.x=0.;",1.f}}};
    Require(!CompileDeformedSurface(Base,Overflow,Why) && Why.Field=="MaxDisplacement","overflow");
    const std::array<FDeformation,2> Rounded{{{"offset.x=0.;",1.f},{"offset.x=0.;",1.e-10f}}};
    const auto Safe=CompileDeformedSurface(Base,Rounded,Why);
    Require(Safe && Safe->Silhouette.MaxDisplacement>1,"rounded bounds lost a small term");

    // Selecting a pass precedes binding. A caster has no colour input,
    // and a surface-only request must not even parse an absent operation.
    using Maho::Geometry::CompileDeformedSurfaceOutputs;
    Base.Inputs={{"Flow",EMaterialInput::Float},{"Tint",EMaterialInput::Float3}};
    Base.Surface="surf.BaseColor=GetValue(Tint);";
    const FDeformation Live{"offset.x=GetValue(Flow);",.125f};
    const auto Position=CompileDeformedSurfaceOutputs(Base,{&Live,1},ESurfaceOutput::Silhouette,Why);
    Require(Position && Position->Find("Flow") && !Position->Find("Tint")
        && Position->Silhouette.MaxDisplacement==.125f,"unexpected caster dependencies");
    const FDeformation Dead{Live.Body,NAN};
    const auto Pixel=CompileDeformedSurfaceOutputs(Base,{&Dead,1},ESurfaceOutput::Surface,Why);
    Require(Pixel && !Pixel->Find("Flow") && Pixel->Find("Tint")
        && Pixel->Silhouette.MaxDisplacement==0,"unused displacement retained");
    Require(!CompileDeformedSurfaceOutputs(Base,{&Live,1},{},Why) && Why.Field=="Outputs","empty output");
}

// Deliberately noncommuting. The second operation reads the already
// translated position. The base WPO runs once after both operations.
FSurface Surface(bool Masked)
{
    Compute::Expr::FBuilder Builder;
    const auto X=Builder.Argument("X");
    const auto T=Builder.Capture("T");
    Builder.Output("Rise",X*.25f+T*.0625f);
    Compute::Expr::FProgram Program;
    std::string Error,Body;
    Require(Builder.Compile({"Rise"},Program,Error),Error);
    Require(Program.EmitGLSL({{"X",1,"world.x"},{"T",1,"time"}},{"offset.z"},Body,Error),Error);
    const std::array<FDeformation,2> Steps{{
        {"float amount=GetValue(Wind)*time; offset.x=amount; // local to this step",.125f},
        {Body,.375f}}};
    FMaterialSource Base{.Name="Plane"};
    Base.Inputs={{"Wind",EMaterialInput::Float}};
    Base.WorldPositionOffset="float amount=.03125; offset.z=amount;";
    Base.MaxDisplacement=.03125f;
    if (Masked) Base.Coverage="alpha*=step(.5,uv0.x);";
    // u*u at the four corners interpolates to u. Evaluating it at the
    // reconstructed pixel instead would disagree on every interior sample.
    Base.Varyings={{"Squared",EMaterialInput::Float,"uv0.x*uv0.x"}};
    Base.Surface="surf.BaseColor=vec3(GetVarying(Squared),mp.WorldPos.z,.25);";
    FMaterialSourceError Why;
    auto Result=CompileDeformedSurface(Base,Steps,Why);
    if (!Result) throw std::runtime_error(Why.Message());
    Require(Result->IsValid() && Result->Silhouette.MaxDisplacement==.53125f
        && Result->Find("Wind") && Result->Find("Wind")->Position && !Result->Find("Wind")->IsEditable(),
        "bounds or immutable reflection");
    FSurface Row{};
    Row.Model=ESurfaceModel::Unlit;
    Row.Blend=Masked ? ESurfaceBlend::Masked : ESurfaceBlend::Opaque;
    Row.Program=std::move(*Result);
    Require(Row.Bind("Wind",FShaderFloat4{.125f,0,0,0}),"bind Wind");
    return Row;
}

void Verify(const std::vector<FPixel>& Pixels,bool Masked,unsigned Frame,int Shift)
{
    const int Wind=Frame ? 4 : 0; // the second tick must stay clamped
    for (unsigned K=0; K<Pixels.size(); ++K)
    {
        const auto& P=Pixels[K];
        const int X=int(K%Side), Y=int(K/Side);
        const auto Covered=[&](int Column)
        {
            return Y>=16 && Y<48 && Column>=(Masked ? 32 : 16)+Wind && Column<48+Wind;
        };
        const auto Z=[&](int Column)
        {
            return .53125f+(float(Column)-31.5f)/128.f+float(Frame)*.0625f;
        };
        const bool Main=Covered(X-Shift);
        const float Depth=Main ? Z(X-Shift) : 0;
        const float Shadow=Covered(X) ? Z(X) : 1;
        const float U=(float(X-Shift-Wind)-15.5f)/32.f;
        const auto Color=[&](unsigned I,float Value)
        {
            return std::abs(float((P.Color>>(I*8))&255u)-Value*255.f)<1.1f;
        };
        bool OK=std::abs(Depth-P.Depth)<.00001f && std::abs(Shadow-P.Shadow)<.00001f;
        OK &= Main ? Color(0,U) && Color(1,Depth) && Color(2,.25f) && Color(3,1.f) : P.Color==0;
        if (Main && Frame && !Shift)
        {
            const float Delta=Frame==1 ? -.125f : 0.f;
            const auto& M=P.Velocity;
            OK &= std::abs(M[0]-Delta*.5f)<.0001f && std::abs(M[1])<.0001f
                && std::abs(M[2]-(Depth-.0625f+Delta*.25f))<.0005f && M[3]==1.f;
        }
        if (!OK)
        {
            std::fprintf(stderr,"masked=%d tick=%u shift=%d pixel=%d,%d rgba=%08x u=%g depth=%g/%g shadow=%g/%g "
                "motion=%g,%g,%g,%g\n",int(Masked),Frame,Shift,X,Y,P.Color,U,P.Depth,Depth,P.Shadow,Shadow,
                P.Velocity[0],P.Velocity[1],P.Velocity[2],P.Velocity[3]);
            throw std::runtime_error("deformed plane mismatch");
        }
    }
}

struct FTest final : FEngineBase
{
    int OnRun() override try
    {
        CheckAuthoring();
        FFixture Fixture;
        Fixture.Initialize(WorkerPool(),TaskSystem());
        for (const bool Masked : {false,true})
        {
            Fixture.SetSurface(Surface(Masked));
            Verify(Fixture.Draw(0),Masked,0,0);
            Verify(Fixture.Draw(1,true,FVertexObjectData::Identity,true),Masked,1,0);
            Verify(Fixture.Draw(2,false,FVertexObjectData::Identity,true),Masked,2,0);
            // Unmodified bounds are wholly outside at -50. The deformed
            // strip must survive. At -96 only the light can see the caster.
            for (const int Shift : {-50,-96})
            {
                auto Projection=FVertexObjectData::Identity;
                Projection[12]=float(Shift)/32;
                Verify(Fixture.Draw(1,true,Projection),Masked,1,Shift);
                Require(Fixture.DrawCount==(Shift==-50 ? 1u : 0u),"GPU culling");
            }
        }
        std::printf("PASS ComputeDeform frames=10 pixels=%u direct=1 visibility=1 masked=1 "
            "independentCSM=1 previous=1 generatedBytes=0 validation=0\n",10*Side*Side);
        return 0;
    }
    catch (const std::exception& Error)
    {
        std::fprintf(stderr,"ComputeDeform failed: %s\n",Error.what());
        return 1;
    }
};
} // namespace DeformCases

MAHO_IMPLEMENT_ENGINE(::DeformCases::FTest)
