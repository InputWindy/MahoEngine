// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <GPUDriven/CascadeCasters.h>
#include <GPUDriven/GeometryRenderFeature.h>
#include <Material/GeometryDeformation.h>
#include <MaterialResolveRenderFeature/MaterialResolveRenderFeature.h>
#include <RenderFramework/RenderFramework.h>
#include <RenderScene/IRenderScene.h>
#include <Runtime/EngineBase.h>
#include <TranslucencyRenderFeature/TranslucencyRenderFeature.h>
#include "../ComputeGeometry/Inspect.h"
#include "../RenderTestPolicies.h"

#include <chrono>
#include <cstring>
#include <optional>
#include <thread>

namespace DeformCases
{
using namespace Maho;
using namespace Maho::GPUDriven;
using namespace Maho::Gameplay;
using GeometryCases::Require;

inline constexpr unsigned Side=64;
inline constexpr FAssetGuid SurfaceId{41,1};
struct FPixel
{
    std::uint32_t Color;
    float Depth, Shadow;
    std::array<float,4> Velocity;
};
static_assert(sizeof(FPixel)==7*sizeof(std::uint32_t));

// The undisplaced square is [-.5,.5]^2 at world z=.5. No extra margin in
// the author bounds. The backend must apply the compiled material bound.
inline std::shared_ptr<const FScene> Publish(float Displacement)
{
    constexpr FAssetGuid Mesh{41,2};
    FStaticMeshLodPayload Data;
    for (unsigned I=0; I<4; ++I)
    {
        auto& V=Data.Vertices.emplace_back();
        for (unsigned K=0; K<2; ++K)
        {
            V.UV0[K]=float((I>>K)&1u);
            V.Position[K]=V.UV0[K]-.5f;
        }
        V.Normal[1]=0;
        V.Normal[2]=1;
    }
    Data.Indices={0,1,2,2,1,3};
    FMeshAssetMeta Meta;
    for (unsigned I=0; I<2; ++I)
    {
        Meta.BoundsMin[I]=-.5f;
        Meta.BoundsMax[I]=.5f;
    }
    Meta.BoundingRadius=.71f;
    Meta.MaterialSlots={{"Plane",SurfaceId}};
    Meta.Lods={{0,4,6,0,1.f,{{0,6,0}}}};
    const FMeshSource Source{Mesh,0,&Meta,{&Data,1},{}};
    FRenderProxy Proxy{};
    Proxy.Object=1;
    Proxy.VisibilityMask=1;
    Proxy.Payload=FStaticMeshProxy{Mesh};
    Proxy.RelativePosition.Z=.5f;
    Proxy.RelativeWorldAabb={{-.5f,-.5f,.5f},{.5f,.5f,.5f}};
    auto Service=GetService<IRenderSceneService>();
    Require(bool(Service),"missing scene service");
    auto Release=[&](IRenderScene* S){ Service->DestroyScene(S); };
    std::unique_ptr<IRenderScene,decltype(Release)> Scene(Service->CreateScene(ESpaceDimType::Space3D),Release);
    Require(Scene && Scene->Apply({{},{&Proxy,1},{}}),"publish plane");
    const auto Backend=CreateBackend();
    Require(bool(Backend),"missing geometry backend");
    std::string Error;
    auto Packet=Backend->Build({Scene->Snapshot(),{&Source,1},{},{},{},{&SurfaceId,1},{&Displacement,1}},Error);
    Require(Packet && Packet->Candidates.size()==1 && Packet->Batches.size()==1,"build plane: "+Error);
    return Packet;
}

struct FRequest
{
    FView Camera;
    FShaderMatrix4 Previous;
    std::uint64_t Prior{};
};

struct FPolicy : RenderTests::FOfflineDriven
{
    static constexpr bool bRequireBindless=true, bRequireMultiDrawIndirect=true, bHasInlineFrameHooks=true;
    static void OnBeforeRecordInline(FRenderFrameContext& Ctx)
    {
        if (!Ctx.Blackboard || !Ctx.UserFrameData) return Ctx.RequestAbort();
        const auto& R=*static_cast<const FRequest*>(Ctx.UserFrameData);
        Ctx.Blackboard->Emplace<FView>(R.Camera);
        auto& P=Ctx.Blackboard->Emplace<FTemporalViews>().Main;
        P.GraphId=Ctx.Builder.GetGraphId();
        P.PreviousGraphId=R.Prior;
        P.HasHistory=R.Prior!=0;
        P.RasterViewProjection=P.StableViewProjection=R.Camera.ViewProjection;
        P.PreviousViewProjection=R.Previous;
        Ctx.UserFrameData=nullptr;
    }
};

// Build an independent light-space caster packet. It cannot use the
// camera's depth, draw list, occlusion, visibility ids or interpolants.
struct FProbe final : IRenderFeature
{
    using FSampleCS=GeometryCases::FSampleCS;
    static constexpr unsigned Size=7*Side*Side+1;
    static constexpr FRHIBufferDesc Desc{Size*sizeof(std::uint32_t),ERHIBufferUsage::TransferDst,
        ERHIMemoryUsage::GpuToCpu,"Deform.Readback"};
    FRHIBufferHandle Host{};
    TCompiledShader<FSampleCS> Sample;
    std::array<FSurface,1> Rows;
    std::shared_ptr<const FScene> Scene;
    std::unique_ptr<Shadow::ICascadeCasters> Casters;
    std::unique_ptr<Shadow::FCascadeDepthPasses> Depth;
    bool ExpectResolve{};
    std::string Error;

    std::string_view GetName() const noexcept override { return "Deform.Measure"; }
    std::int32_t GetOrder() const noexcept override { return 500; }
    bool OnAttach(const FRenderContext& Ctx) override
    {
        Error.clear();
        if (!FitsDispatch2D<FSampleCS>(*Ctx.Caps,{Side,Side})) return false;
        Sample=Ctx.ShaderCompiler->Compile<FSampleCS>(Error);
        if (!Sample) return false;
        auto Passes=std::make_unique<Shadow::FCascadeDepthPasses>();
        if (!Passes->Initialize(Ctx,Error,CollectSilhouettes(Rows))) return false;
        auto Packet=CreateCascadeCasters(*Ctx.RHI,{*Scene,Rows},Error);
        if (!Packet) return false;
        Host=Ctx.RHI->CreateBuffer(Desc);
        if (!Host.IsValid()) return false;
        Depth=std::move(Passes);
        Casters=std::move(Packet);
        return true;
    }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        if (Host.IsValid()) Ctx.RHI->DestroyBuffer(Host);
        Host={};
        Depth.reset();
        Casters.reset();
    }
    void OnDeviceFault() noexcept override
    {
        if (Casters) Casters->OnDeviceFault();
        Casters.reset();
        Depth.reset();
        Host={};
    }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        const auto* Output=Ctx.Blackboard->Find<FOutput>();
        const auto* Views=Ctx.Blackboard->Find<FRenderViews>();
        const auto* Camera=Ctx.Blackboard->Find<FView>();
        if (!Output || !Views || !Camera || Output->Uploads.GeneratedBytes
            || Output->Visibility.Ids.IsValid()!=ExpectResolve) return Ctx.RequestAbort();

        auto& G=Ctx.Builder;
        const std::array<FShaderMatrix4,1> Light{FVertexObjectData::Identity};
        Shadow::FCascadeGeometry Geometry;
        FRDGTextureHandle Atlas;
        if (!Casters->Import(G,Light,Side,Geometry)
            || !Depth->Record(Ctx,Light,Side,Geometry,Atlas,Camera->MaterialTime)) return Ctx.RequestAbort();

        const auto Temporary=G.CreateTransientBuffer({Desc.SizeBytes,ERHIBufferUsage::Storage|ERHIBufferUsage::TransferSrc,
            ERHIMemoryUsage::GpuOnly,"Deform.Inspection"});
        const auto Target=G.ImportExternalBuffer(Desc.DebugName,Host,Desc,ERHIBufferState::TransferDst);
        const auto& Main=Views->Main;
        const FSampleCS::FParameters Params{Main.SceneColor.Texture,Main.SceneDepth.Texture,Atlas,
            Main.Velocity.Texture,Output->Counts,Temporary};
        if (!G.AddPass("Deform.Inspect",Ctx.Pipelines.GetOrCreateComputePipeline(Sample),
            Params,Dispatch2D({Side,Side}))) return Ctx.RequestAbort();
        if (!G.AddPass("Deform.Read",[=](IRDGPassBuilder& Pass)->FRDGExecuteFn
        {
            if (!Pass.ReadBuffer(Temporary,ERHIBufferState::TransferSrc)
                || !Pass.WriteBuffer(Target,ERHIBufferState::TransferDst)) return {};
            return [=](const FRDGPassContext& C)
            {
                C.CommandList.CopyBuffer(C.GetRHIBuffer(Temporary),C.GetRHIBuffer(Target),Desc.SizeBytes);
            };
        },ERDGPassFlags::NeverCull)) Ctx.RequestAbort();
    }
};

using FRenderer=TRenderFramework<FPolicy>;
using FBase=TGeometryRenderFeature<TGeometryTraits<Translucency::FAlphaTraits,true,true>>;
using FSelectionStage=TVisibilityRenderFeature<TVisibilityTraits<false,false,false>>;
using FRaster=TMaterialResolveRenderFeature<FBase,FSelectionStage>;
using FAlphaStage=Translucency::TRenderFeature<Translucency::FAlphaTraits>;
static_assert(FRenderer::SupportsPipeline<FBase,FSelectionStage,FRaster,FAlphaStage>());

class FFixture
{
    FTaskSystem* Tasks{};
    std::uint64_t LastGraph{};
    FShaderMatrix4 LastProjection{};
    std::optional<FBase> Stage;
    FSelectionStage Select;
    FRaster Raster;
    FAlphaStage Blend;
    FProbe Probe;
    FRenderer Renderer;
public:
    unsigned DrawCount{};
    void Initialize(const FWorkerPool& Workers,FTaskSystem& Clock)
    {
        Tasks=&Clock;
        FRenderFrameworkDesc Desc;
        Desc.InitialExtent={Side,Side};
        Desc.FramesInFlight=2;
        Desc.DebugName="Deform";
        if (!Renderer.Initialize(Workers,std::move(Desc))) throw std::runtime_error(std::string(Renderer.GetLastError()));
        auto Device=GetRHI();
        Require(Device && !Device->HasPresentationSurface(),"headless renderer required");
        Require(Renderer.AttachExternalFeature(&Select) && Renderer.AttachExternalFeature(&Raster)
            && Renderer.AttachExternalFeature(&Blend),"attach render stages");
    }

    // Position inputs are immutable for each attachment. Replace the two
    // producers together and discard history on every such change.
    void SetSurface(FSurface Row)
    {
        Require(Row.Blend!=ESurfaceBlend::Translucent,"expected opaque or masked caster");
        if (Stage)
            Require(Renderer.DetachExternalFeature(&Probe) && Renderer.DetachExternalFeature(&*Stage)
                && Stage->WasReleased(),"retire geometry and caster");
        LastGraph=0;
        Row.Material=SurfaceId;
        Probe.Scene=Publish(Row.Program.Silhouette.MaxDisplacement);
        Probe.Rows[0]=Row;
        Stage.emplace(std::vector<FSurface>{std::move(Row)});
        if (!Renderer.AttachExternalFeature(&*Stage)) throw std::runtime_error(std::string(Stage->GetAttachError()));
        const auto End=std::chrono::steady_clock::now()+std::chrono::seconds(35);
        FMaterialCompileDiagnostic Diag;
        while (Stage->GetProgramState(&Diag)==EMaterialPermutationState::Pending)
        {
            Require(std::chrono::steady_clock::now()<End,"shader timeout");
            Renderer.GetMaterial()->PumpAsyncCompilations();
            std::this_thread::yield();
        }
        Require(Stage->IsReady(),Diag.Message+"\n"+Diag.RawCompilerLog);
        if (!Renderer.AttachExternalFeature(&Probe))
            throw std::runtime_error("attach shadow: "+Probe.Error);
    }

    [[nodiscard]] std::vector<FPixel> Draw(float Time,bool Resolve=false,
        FShaderMatrix4 Projection=FVertexObjectData::Identity,bool History=false)
    {
        Require(Stage && Tasks,"set a surface before drawing");
        FRequest Request{};
        FVisibility Visibility;
        auto& V=Request.Camera;
        V.Scene=Probe.Scene;
        V.DirectCamera={0,0,2};
        V.ViewProjection=Projection;
        V.MaterialTime=Time;
        Visibility.Camera=V.DirectCamera;
        V.Visibility=Resolve ? &Visibility : nullptr;
        Probe.ExpectResolve=Resolve && Probe.Rows[0].Blend==ESurfaceBlend::Opaque;
        Request.Prior=History ? LastGraph : 0;
        Request.Previous=Request.Prior ? LastProjection : Projection;
        const auto Number=Tasks->Frame()+1;
        Require(Tasks->Advance(Number).Frame==Number,"frame clock");
        auto Device=GetRHI();
        const auto Submitted=Renderer.RenderFrame(*Tasks,{.UserFrameData=&Request});
        if (!Submitted) throw std::runtime_error("record: "+std::string(Renderer.GetLastError()));
        Require(Renderer.WaitForSubmissions() && Submitted.GetStatus()==ERDGSubmitStatus::Accepted
            && Submitted.GetSubmitResult().Presentation==ERHIPresentationResult::NotRequested,"GPU submission");
        LastGraph=Submitted.GraphId;
        LastProjection=Projection;
        Require(Device->WaitIdle(),"test synchronization");
        std::vector<std::uint32_t> Raw(FProbe::Size);
        Require(Device->ReadbackBuffer(Probe.Host,std::as_writable_bytes(std::span(Raw))),"readback");
        DrawCount=Raw.back();
        std::vector<FPixel> Pixels(Side*Side);
        std::memcpy(Pixels.data(),Raw.data(),Pixels.size()*sizeof(FPixel));
        Require(!Device->GetCounters().ValidationErrors,"graphics validation");
        return Pixels;
    }
};
} // namespace DeformCases
