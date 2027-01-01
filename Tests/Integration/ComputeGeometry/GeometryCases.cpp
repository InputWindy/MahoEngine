// Copyright (c) 2026 Maho Engine contributors.
#include <Core/Module/ServiceRegistry.h>
#include <EntryPoint.h>
#include <GPUDriven/GeometryRenderFeature.h>
#include <Material/SurfaceCompiler.h>
#include <MaterialResolveRenderFeature/MaterialResolveRenderFeature.h>
#include <RenderFramework/RenderFramework.h>
#include <RenderScene/IRenderScene.h>
#include <Runtime/EngineBase.h>
#include <TranslucencyRenderFeature/TranslucencyRenderFeature.h>
#include "../RenderTestPolicies.h"
#include "Facing.h"
#include "Device.h"

#include <chrono>
#include <optional>
#include <thread>

namespace GeometryCases
{
using namespace Maho::Gameplay;
constexpr FAssetGuid Surface{70,11};

std::shared_ptr<const FScene> Publish(bool Swap,bool Paired=false)
{
    constexpr FAssetGuid Plane{70,12}, StreamId{70,13};
    FStaticMeshLodPayload Data;
    for (unsigned I=0; I<4; ++I)
    {
        auto& V=Data.Vertices.emplace_back();
        for (unsigned K=0; K<2; ++K)
        {
            V.UV0[K]=float((I>>K)&1u);
            V.Position[K]=2*V.UV0[K]-1;
        }
        V.Normal[1]=0;
        V.Normal[2]=1;
    }
    Data.Indices={0,1,2,2,1,3};
    FMeshAssetMeta Meta;
    // The immutable culling envelope contains the sheet at either
    // orientation, including a 1/8 unit movement along X.
    for (unsigned I=0; I<3; ++I)
    {
        Meta.BoundsMin[I]=-1;
        Meta.BoundsMax[I]=1;
    }
    Meta.BoundingRadius=1.75f;
    Meta.MaterialSlots={{"Shared",Surface}};
    Meta.Lods={{0,4,6,0,1.f,{{0,6,0}}}};
    const FMeshSource Source{Plane,0,&Meta,{&Data,1},{}};
    std::array<FMeshInstance,2> Objects{};
    for (unsigned I=0; I<Objects.size(); ++I)
    {
        auto& O=Objects[Swap?1-I:I];
        O.Identity=Ids[I];
        O.LocalTransform.Position={I?.5:-.5,0,.75};
        O.LocalTransform.Scale={.5f,.5f,.5f};
    }
    const FMeshInstanceStreamView Stream{StreamId,Swap?2u:1u,Objects};
    FInstancedStaticMeshProxy Group{};
    Group.Mesh=Plane;
    Group.Instances={StreamId,0,2,Stream.Revision};
    // Cameras share the source stream. Independent facing transforms
    // need separate physical rows because an operation runs once per graph.
    const unsigned Layers=Paired ? 2u : 1u;
    std::array<FRenderProxy,2> Proxies{};
    for (unsigned I=0; I<Layers; ++I)
    {
        auto& Proxy=Proxies[I];
        Proxy.Object=12+I;
        Proxy.VisibilityMask=1u<<I;
        Proxy.Payload=Group;
        Proxy.RelativeWorldAabb={{-1,-.5f,.25f},{1,.5f,1.25f}};
    }
    auto Service=GetService<IRenderSceneService>();
    Require(bool(Service),"missing scene service");
    auto Release=[&](IRenderScene* S){ Service->DestroyScene(S); };
    std::unique_ptr<IRenderScene,decltype(Release)> Scene(Service->CreateScene(ESpaceDimType::Space3D),Release);
    Require(Scene && Scene->Apply({{},std::span(Proxies).first(Layers),{}}),"publish geometry");
    const auto Backend=CreateBackend();
    Require(bool(Backend),"missing geometry backend");
    std::string Error;
    auto Packet=Backend->Build({Scene->Snapshot(),{&Source,1},{&Stream,1},{},{},{&Surface,1}},Error);
    Require(Packet && Packet->Materials.size()==1 && Packet->Vertices.size()==4 && Packet->Indices.size()==6
        && Packet->Objects.size()==2*Layers && Packet->Identities.size()==2*Layers
        && Packet->Candidates.size()==2*Layers && Packet->Batches.size()==1
        && std::ranges::all_of(Packet->Candidates,[](const auto& C){return C.Draw.MaterialIndex==0;}),
        "both instances must share one mesh and one material row: "+Error);
    return Packet;
}

FSurface Program(EMode Mode)
{
    FMaterialSource Code{.Name="GeometryCases.Marker"};
    Code.Surface="surf.BaseColor=unpackUnorm4x8(GetInstanceWord()).rgb;";
    if (Mode!=EMode::Opaque)
        Code.Coverage="alpha *= step(unpackUnorm4x8(GetInstanceWord()).a,uv0.x);";
    FMaterialSourceError Why;
    auto Compiled=CompileMaterialSurface(Code,Why);
    Require(Compiled && Compiled->Inputs().InstanceWord,Why.Message());
    FSurface Row{Surface};
    Row.Model=ESurfaceModel::Unlit;
    Row.Blend=Mode;
    Row.Color.W=.5f;
    Row.Program=std::move(*Compiled);
    return Row;
}

struct FRequest
{
    FView Camera;
    std::optional<FView> Second;
    std::uint64_t Prior{};
};
struct FDepth
{
    static constexpr bool bDeclarationOnly=true;
    std::array<FDepthTarget,2> Attachments;
    std::array<FView,3> Views;
};

struct FPolicy : RenderTests::FOfflineDriven
{
    static constexpr bool bRequireBindless=true, bRequireMultiDrawIndirect=true, bHasInlineFrameHooks=true;
    static void OnBeforeRecordInline(FRenderFrameContext& Ctx)
    {
        if (!Ctx.Blackboard || !Ctx.UserFrameData) return Ctx.RequestAbort();
        const auto& R=*static_cast<const FRequest*>(Ctx.UserFrameData);
        auto& Board=*Ctx.Blackboard;
        Board.Emplace<FView>(R.Camera);
        auto& Temporal=Board.Emplace<FTemporalViews>();
        auto& D=Board.Emplace<FDepth>();
        // Optional colour capture, then one depth receiver per camera.
        const unsigned Cameras=R.Second ? 2u : 1u;
        if (R.Second) D.Views[0]=*R.Second;
        for (unsigned I=0; I<Cameras; ++I)
        {
            const auto& Camera=I ? *R.Second : R.Camera;
            auto& Projection=I ? Temporal.Captures.emplace_back() : Temporal.Main;
            Projection.GraphId=Ctx.Builder.GetGraphId();
            Projection.PreviousGraphId=I ? 0 : R.Prior;
            Projection.HasHistory=Projection.PreviousGraphId!=0;
            Projection.RasterViewProjection=Projection.StableViewProjection=Projection.PreviousViewProjection=Camera.ViewProjection;
            auto& Target=D.Attachments[I];
            Target.Texture=Ctx.Builder.CreateTransientTexture({Width,Height,1,ERHIFormat::D32_SFloat,
                ERHITextureUsage::DepthStencilAttachment|ERHITextureUsage::Sampled,"GeometryCases.Receiver"});
            Target.Shadow=false;
            auto& View=D.Views[Cameras-1+I];
            View=Camera;
            // The device producer publishes operations after this hook.
            // An inheriting capture must also omit the matching history key.
            if (View.Operations.empty()) View.GeometryHistoryKey=0;
            View.Visibility=nullptr;
            View.DepthOnly=&Target;
        }
        Board.Emplace<FCaptures>(FCaptures{std::span(D.Views).first(2*Cameras-1)});
        Ctx.UserFrameData=nullptr;
    }
};

using FRenderer=TRenderFramework<FPolicy>;
using FBase=TGeometryRenderFeature<TGeometryTraits<Translucency::FAlphaTraits,true,true>>;
using FSelectionStage=TVisibilityRenderFeature<TVisibilityTraits<false,false,false>>;
using FRaster=TMaterialResolveRenderFeature<FBase,FSelectionStage>;
using FAlphaStage=Translucency::TRenderFeature<Translucency::FAlphaTraits>;
static_assert(FRenderer::SupportsPipeline<FBase,FSelectionStage,FRaster,FAlphaStage>());

struct FDrawCase
{
    bool Side=false, Swap=false, Resolve=false, Cull=false, Paired=false;
    std::uint64_t Key=0, Prior=0;
    EDeviceCase Trial=EDeviceCase::Off;
};

struct FTest final : FEngineBase
{
    int OnRun() override try
    {
        FPlan Plan;
        Compute::FInstance Forward,Reverse;
        const auto Start=Plan.Evaluate(Forward,false,false);
        const auto Again=Plan.Evaluate(Forward,true,false,true);
        Require(Again==Start,"cache changed on demand reordering");
        const auto Backward=Plan.Evaluate(Reverse,true,false);
        const auto Edited=Plan.Evaluate(Reverse,true,false,false,true);
        const auto Moved=Plan.Evaluate(Forward,false,true);

        FFaceOperation Orient;
        const auto Normal=Publish(false), Reordered=Publish(true);
        const auto Both=Publish(false,true), BothReordered=Publish(true,true);
        // Identity rows are sorted by logical ID, the physical object
        // row changes when the producer compacts the stream in reverse.
        Require(Normal->Identities[0].Instance==Reordered->Identities[0].Instance
            && Normal->Identities[0].Object!=Reordered->Identities[0].Object,"missing slot swap");
        for (unsigned I=0; I<4; ++I)
            Require(Both->Identities[I].Instance==BothReordered->Identities[I].Instance
                && Both->Identities[I].Object!=BothReordered->Identities[I].Object,"missing paired slot swap");
        auto Retired=*Start[0];
        auto OldWorld=std::make_shared<FWorld>(*Retired.Source);
        ++OldWorld->front().Id.Generation;
        Retired.Source=OldWorld;
        Require(!Orient.Bind(*Normal,Retired),"retired identity matched by slot");

        std::optional<FBase> Geometry;
        FSelectionStage Select;
        FRaster Raster;
        FAlphaStage Blend;
        FSimulation Simulation;
        FObservation Probe;
        FRenderer Renderer;
        FRenderFrameworkDesc Desc;
        Desc.InitialExtent={Width,Height};
        Desc.FramesInFlight=2;
        Desc.DebugName="ComputeGeometry";
        if (!Renderer.Initialize(WorkerPool(),std::move(Desc))) throw std::runtime_error(std::string(Renderer.GetLastError()));
        auto Device=GetRHI();
        Require(Device && !Device->HasPresentationSurface(),"headless renderer required");
        Require(Renderer.AttachExternalFeature(&Simulation)
            && Renderer.AttachExternalFeature(&Select) && Renderer.AttachExternalFeature(&Raster)
            && Renderer.AttachExternalFeature(&Blend) && Renderer.AttachExternalFeature(&Probe),"attach render stages");
        std::string Error;
        Orient.Shader=Renderer.GetShaderCompiler()->Compile<FFaceCS>(Error);
        Require(bool(Orient.Shader),Error);
        const std::array<const IGeometryOperation*,1> Operations{&Orient};
        auto& Tasks=TaskSystem();
        auto& Materials=*Renderer.GetMaterial();
        const auto Initial=Materials.GetStats().InstanceCount;
        unsigned Frames=0, PairedFrames=0, DeviceFrames=0, Rejections=0, Cancelled=0;
        for (const auto Mode : {EMode::Opaque,EMode::Masked,EMode::Translucent})
        {
            Geometry.emplace(std::vector<FSurface>{Program(Mode)});
            if (!Renderer.AttachExternalFeature(&*Geometry)) throw std::runtime_error(std::string(Geometry->GetAttachError()));
            const auto End=std::chrono::steady_clock::now()+std::chrono::seconds(35);
            FMaterialCompileDiagnostic Diag;
            while (Geometry->GetProgramState(&Diag)==EMaterialPermutationState::Pending)
            {
                Require(std::chrono::steady_clock::now()<End,"shader timeout");
                Materials.PumpAsyncCompilations();
                std::this_thread::yield();
            }
            Require(Geometry->IsReady(),Diag.Message+"\n"+Diag.RawCompilerLog);
            Require(Materials.GetStats().InstanceCount==Initial+1,"extra material row");
            Probe.ExpectAlpha=Mode==EMode::Translucent;
            const auto Submit=[&](const FPair& Pair,FDrawCase Case)
            {
                FRequest Request;
                Simulation.Trial=Case.Trial;
                const bool OnDevice=Case.Trial!=EDeviceCase::Off;
                const bool Compact=Case.Trial==EDeviceCase::Compact;
                const bool Reject=OnDevice && !Compact && Case.Trial!=EDeviceCase::Run;
                const auto& Scene=Case.Paired || Compact ? (Case.Swap ? BothReordered : Both) : (Case.Swap ? Reordered : Normal);
                FVisibility MainVisibility, OtherVisibility;
                const auto Setup=[&](FView& V,FVisibility& Visibility,bool Side)
                {
                    V.Scene=Scene;
                    if (Side)
                    {
                        // Rotate the orthographic view by 90 degrees about X.
                        V.ViewProjection={1,0,0,0, 0,0,1,0, 0,-1,0,0, 0,.75f,.75f,1};
                        V.DirectCamera={0,2,.75f};
                    }
                    else V.DirectCamera={0,0,2};
                    if (Case.Paired) V.VisibilityMask=Side ? 2u : 1u;
                    if (Compact) V.VisibilityMask=2u;
                    if (Case.Paired ? Side : Case.Cull) V.ViewProjection[12]=1.125f;
                    Visibility.Camera=V.DirectCamera;
                    V.Visibility=Case.Resolve ? &Visibility : nullptr;
                    if (!OnDevice) V.Operations=Operations;
                    V.GeometryHistoryKey=Case.Key;
                };
                Setup(Request.Camera,MainVisibility,Case.Side);
                if (Case.Paired) Setup(Request.Second.emplace(),OtherVisibility,!Case.Side);
                Probe.Paired=Case.Paired;
                Probe.Cancel=Case.Trial==EDeviceCase::Cancel;
                Probe.ExpectResolve=Case.Resolve && Mode==EMode::Opaque;
                if (!OnDevice)
                {
                    Require(Case.Paired ? Orient.Bind(*Scene,*Pair[0],Pair[1].get())
                                        : Orient.Bind(*Scene,*Pair[Case.Side]),"instance lookup");
                    Orient.Delta=Case.Prior ? .125f : 0;
                }
                Request.Prior=Case.Prior;
                const auto Number=Tasks.Frame()+1;
                Require(Tasks.Advance(Number).Frame==Number,"frame clock");
                const auto Before=Device->GetCounters();
                const auto Submitted=Renderer.RenderFrame(Tasks,{.UserFrameData=&Request});
                if (Reject)
                {
                    const auto Name=Probe.Cancel ? Probe.GetName() : Geometry->GetName();
                    Require(!Submitted && Renderer.GetLastError().ends_with(Name)
                        && Simulation.State->Poll()==ComputeRDG::EPublication::Cancelled
                        && Simulation.State->Step()==DeviceFrames,"wrong cancellation stage or step");
                    if (Probe.Cancel) ++Cancelled;
                    else ++Rejections;
                    return std::uint64_t{};
                }
                if (!Submitted) throw std::runtime_error("record frame "+std::to_string(Frames)
                    +" device step "+std::to_string(DeviceFrames)+" trial "+std::to_string(unsigned(Case.Trial))
                    +": "+std::string(Renderer.GetLastError()));
                Require(Renderer.WaitForSubmissions() && Submitted.GetStatus()==ERDGSubmitStatus::Accepted
                    && Submitted.GetSubmitResult().Presentation==ERHIPresentationResult::NotRequested,"GPU submission");
                if (OnDevice)
                {
                    Require(Simulation.State->Step()==DeviceFrames
                        && Simulation.State->Poll()==ComputeRDG::EPublication::Accepted
                        && Simulation.State->Step()==DeviceFrames+1,"device publication");
                    CheckDeviceGraph(*Renderer.GetRDG(),Submitted.GraphId);
                    Require(Device->GetCounters().Readbacks==Before.Readbacks,"device consumer read back simulation");
                    ++DeviceFrames;
                }
                Require(Device->WaitIdle(),"test synchronization");
                Probe.Verify(*Device,Mode,Frames,Case.Paired ? Case.Side : Case.Cull,Case.Prior!=0,
                    OnDevice ? Case.Prior!=0 : Pair==Edited);
                if (Case.Paired)
                {
                    FRDGGraphInspectSnapshot Snapshot{};
                    Require(Renderer.GetRDG()->GetLastCompiledGraphSnapshot(Snapshot)
                        && Snapshot.GraphId==Submitted.GraphId
                        && std::ranges::count_if(Snapshot.Passes,[](const auto& P)
                            {return P.bAlive && P.Name=="GeometryCases.Orient";})==1,"expected one shared geometry pass");
                    Probe.Verify(*Device,Mode,Frames,!Case.Side,false,Pair==Edited,1);
                    ++PairedFrames;
                }
                ++Frames;
                return Submitted.GraphId;
            };
            // Independent graphs per camera, never a view-specific transform
            // published as world data. Each capture reuses its own camera.
            Submit(Start,{});
            Submit(Start,{.Side=true,.Resolve=true});
            Submit(Backward,{.Side=true,.Swap=true});
            Submit(Backward,{.Swap=true,.Resolve=true});
            Submit(Edited,{.Swap=true,.Resolve=true});
            Submit(Backward,{.Swap=true,.Cull=true});
            const auto Prior=Submit(Start,{.Key=17});
            Submit(Moved,{.Resolve=true,.Key=17,.Prior=Prior});
            // In one graph the front view sees two markers and the
            // lateral view one. Reverse both camera roles and slot order.
            Submit(Start,{.Resolve=true,.Paired=true});
            Submit(Backward,{.Side=true,.Swap=true,.Paired=true});
            // No CPU projection is available here. Retry the same integration
            // step after a consumer rejects it and after a late cancellation.
            if (!DeviceFrames) Submit({},{.Trial=EDeviceCase::Cancel});
            const auto Previous=Submit({},{.Key=91,.Trial=EDeviceCase::Run});
            if (DeviceFrames==1)
            {
                for (const auto Trial : {EDeviceCase::Stale,EDeviceCase::Unwritten,EDeviceCase::BadLayout,
                                         EDeviceCase::Short,EDeviceCase::Cancel})
                    Submit({},{.Resolve=true,.Key=91,.Prior=Previous,.Trial=Trial});
            }
            Submit({},{.Resolve=true,.Key=91,.Prior=Previous,.Trial=EDeviceCase::Run});
            if (Mode==EMode::Opaque)
            {
                const auto Compact=Submit({},{.Key=92,.Trial=EDeviceCase::Compact});
                Submit({},{.Resolve=true,.Key=92,.Prior=Compact,.Trial=EDeviceCase::Compact});
            }
            Require(Renderer.DetachExternalFeature(&*Geometry) && Geometry->WasReleased()
                && Materials.GetStats().InstanceCount==Initial,"geometry retirement");
        }
        Require(DeviceFrames==8 && Rejections==4 && Cancelled==2,"device test coverage");
        Require(!Device->GetCounters().ValidationErrors,"validation errors");
        Renderer.Shutdown();
        std::printf("PASS ComputeGeometry views=2 materialRows=1 modes=3 swapped=1 culled=1 frames=%u paired=%u "
            "samples=%u device=%u rejected=%u cancelled=%u simulationReadbacks=0 validation=0\n",
            Frames,PairedFrames,(Frames+PairedFrames)*Width*Height,DeviceFrames,Rejections,Cancelled);
        return 0;
    }
    catch (const std::exception& Error)
    {
        std::fprintf(stderr,"ComputeGeometry failed: %s\n",Error.what());
        return 1;
    }
};
} // namespace GeometryCases

MAHO_IMPLEMENT_ENGINE(::GeometryCases::FTest)
