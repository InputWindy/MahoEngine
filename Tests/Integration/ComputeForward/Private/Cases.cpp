// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeSnow/SnowGraph.h>
#include <EntryPoint.h>
#include <ForwardRenderFeature/ForwardRenderFeature.h>
#include <RenderFramework/RenderFramework.h>
#include <Runtime/EngineBase.h>
#include "Observation.h"

#include <memory>
#include <type_traits>
#include <utility>

namespace ComputeForwardCases
{
namespace Snow = Maho::ComputeSnow;

struct FSnapshot
{
    std::shared_ptr<const Snow::FSurface> Geometry;
    std::shared_ptr<const Snow::FMaterial> Material;
};

// Directly consume the independent snow sample. One accepted step feeds
// both forward paths. No camera or graphics service participates in updates.
std::array<FSnapshot,2> ComputeFrames()
{
    Snow::FSnowGraph G;
    std::string Error;
    if (!G.Plan.Compile(Error)) throw std::runtime_error(Error);
    Compute::FInstance World;
    auto Previous = std::make_shared<const Snow::FField>(Snow::MakeField(5,3,.125f,{.125f,0}));
    std::array<FSnapshot,2> Frames;
    for (std::uint64_t Step=1; Step<=2; ++Step)
    {
        Snow::FTracks Tracks{Step,Step==1 ? .125f : 0.f,{}};
        Snow::FParticles Particles{Step,{}};
        if (Step==2)
        {
            Tracks.Feet.push_back({1,.125f,.125f,.125f,.125f,1.f});
            Particles.Flakes.push_back({1,.375f,.125f,.5f,.25f,.125f,.6f});
        }
        Compute::FRun Run(G.Plan,World);
        Check(Run.BindShared(G.Previous,Previous->Step,Previous) && Run.Bind(G.Tracks,Step,Tracks)
              && Run.Bind(G.Particles,Step,Particles) && Run.Require(G.Next)
              && Run.Require(G.Surface) && Run.Require(G.Material),"snow bindings");
        if (!Run.Execute()) throw std::runtime_error(Run.Error());
        Check(Run.Stats().Executed==4 && !Run.Get<Snow::FProjection>(G.Projection)
              && !Run.Get<Snow::FCell>(G.Sample),"unexpected display or probe work");
        auto Next = Run.Get<Snow::FField>(G.Next);
        auto Geometry = Run.Get<Snow::FSurface>(G.Surface);
        auto Material = Run.Get<Snow::FMaterial>(G.Material);
        Check(Next && Next->Step==Step && Geometry && Material && Run.Commit(),"snow publication");
        Previous = std::move(Next);
        Frames[Step-1] = {std::move(Geometry),std::move(Material)};
    }

    Compute::FRun Gameplay(G.Plan,World);
    Check(Gameplay.BindShared(G.Next,Previous->Step,Previous) && Gameplay.Bind(G.Point,1,Snow::FProbe{1,1})
          && Gameplay.Require(G.Sample) && Gameplay.Execute(),"probe without drawing");
    auto Sample = Gameplay.Get<Snow::FCell>(G.Sample);
    Check(Gameplay.Stats().Executed==1 && Sample && Sample->Depth==.125f
          && !Gameplay.Get<Snow::FSurface>(G.Surface) && !Gameplay.Get<Snow::FMaterial>(G.Material),
          "hidden view executed geometry or shading");
    Compute::FRun Empty(G.Plan,World);
    Check(Empty.Execute() && !Empty.Stats().Executed && !Empty.Stats().TemporaryBytes,"empty demand");
    return Frames;
}

Forward::FMeshes Marker()
{
    Forward::FMeshes Bank;
    Bank.Vertices = {{{-1,-1,0}},{{1,-1,0}},{{1,1,0}},{{-1,1,0}}};
    Bank.Indices = {0,1,2,0,2,3};
    Bank.Sections = {{0,6}};
    return Bank;
}

// A permanent receiver remains even when the snow adapter is removed.
struct FBase final : IRenderFeature
{
    Forward::FObject Floor;
    FBase()
    {
        Floor.PositionScale = {.25f,.125f,.03125f,.5f};
        Floor.Emission = {.125f,.25f,.375f};
    }
    std::string_view GetName() const noexcept override { return "Test.Receiver"; }
    std::int32_t GetOrder() const noexcept override { return -100; }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        auto& View = Ctx.Blackboard->Emplace<Forward::FView>();
        // Orthographic projection with a shear. A change in Z shifts X
        // on screen, independently testing position and reverse depth.
        View.ViewProjection = {3.2f,0,0,0, 0,16.f/3.f,0,0, .4f,0,2,0, -.8f,-2.f/3.f,0,1};
        View.Eye = {.25f,.125f,2};
        View.Objects = std::span(&Floor,1);
    }
};

// This adapter knows only the shared scene contract. It does not know
// whether the visibility backend packs direct or indirect commands.
struct FSnowRows final : IRenderFeature
{
    std::string_view GetName() const noexcept override { return "Test.SnowRows"; }
    std::int32_t GetOrder() const noexcept override { return -50; }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        if (!Ctx.UserFrameData) return;
        const auto& Data = *static_cast<const FSnapshot*>(Ctx.UserFrameData);
        auto* View = Ctx.Blackboard->Find<Forward::FView>();
        if (!View || !Data.Geometry || !Data.Material || Data.Geometry->size()!=Data.Material->size()
            || Data.Geometry->size()>Snow::MaxCells) return Ctx.RequestAbort();
        std::vector<Forward::FObject> Rows(View->Objects.begin(),View->Objects.end());
        Rows.reserve(Rows.size()+Data.Geometry->size());
        for (std::size_t I=0; I<Data.Geometry->size(); ++I)
        {
            const auto& P = (*Data.Geometry)[I];
            const auto& M = (*Data.Material)[I];
            auto& Object = Rows.emplace_back();
            Object.PositionScale = {P.X,P.Y,P.Z,.03125f};
            // Emission isolates material channels from light transport.
            Object.Emission = {M.Coverage,M.Compaction,M.Roughness};
            Object.Roughness = M.Roughness;
        }
        auto* Frozen = Ctx.Builder.AllocObject<std::vector<Forward::FObject>>(std::move(Rows));
        if (!Frozen) return Ctx.RequestAbort();
        View->Objects = *Frozen;
    }
};

using namespace Maho::RenderPolicyMixins;
template<bool Desktop>
struct THeadless : TComposeRenderPolicy<THeadlessSurface,TPruneMaterial,TEnableShaderCompiler>
{
    static constexpr bool bRequireMultiDrawIndirect = Desktop;
    static constexpr bool bPreferTileTransient = !Desktop;
    static constexpr auto ColorFormat = Desktop ? ERHIFormat::R16G16B16A16_SFloat : ERHIFormat::R8G8B8A8_UNorm;
};

template<bool Desktop>
void Draw(const FWorkerPool& Pool, FTaskSystem& Tasks, const std::array<FSnapshot,2>& Frames)
{
    using FProfile = std::conditional_t<Desktop,Forward::TForwardPlusTraits<>,Forward::TMobileTraits<>>;
    using FPath = Forward::TForwardPipeline<FProfile>;
    const auto* Label = Desktop ? "ForwardPlus" : "Mobile";
    typename FPath::FVisibility Visibility(Marker());
    typename FPath::FLightCulling Lights;
    typename FPath::FLighting Lighting;
    FObservation Inspect;
    FBase Base;
    FSnowRows SnowRows;
    TRenderFramework<THeadless<Desktop>> Renderer;
    Check(Renderer.AttachExternalFeature(&Base) && Renderer.AttachExternalFeature(&Visibility)
          && Renderer.AttachExternalFeature(&Lights) && Renderer.AttachExternalFeature(&Lighting)
          && Renderer.AttachExternalFeature(&Inspect),"forward registration");
    if (!Renderer.Initialize(Pool,{.InitialExtent=Size}))
        throw std::runtime_error(std::string(Renderer.GetLastError())+" / "+std::string(Visibility.GetAttachError())
            +" / "+std::string(Lights.GetAttachError())+" / "+std::string(Lighting.GetAttachError()));
    auto Device = GetRHI();
    Check(Device && !Renderer.GetResolvedCaps().bUseWindowSurface
          && Renderer.GetResolvedCaps().bMultiDrawIndirectActive==Desktop,"forward profile");
    const auto OriginalCount = Renderer.GetActiveFeatureCount();
    const auto CheckFrame = [&](const FSnapshot* Snapshot, EFrame Expected)
    {
        const auto Number = Tasks.Frame()+1;
        Check(Tasks.Advance(Number).Frame==Number,"frame clock");
        const auto Submitted = Renderer.RenderFrame(Tasks,{.UserFrameData=Snapshot});
        if (!Submitted) throw std::runtime_error(std::string(Renderer.GetLastError()));
        Check(Renderer.WaitForSubmissions() && Submitted.GetStatus()==ERDGSubmitStatus::Accepted
              && Submitted.GetSubmitResult().Presentation==ERHIPresentationResult::NotRequested,
              "offscreen submission");
        Check(Device->WaitIdle(),"test readback synchronization");
        Inspect.Verify(*Device,Expected,Label);
    };
    CheckFrame(&Frames[1],EFrame::Background);
    Check(Renderer.AttachExternalFeature(&SnowRows) && Renderer.GetActiveFeatureCount()==OriginalCount+1,
          "attach snow adapter");
    CheckFrame(&Frames[0],EFrame::Loose);
    CheckFrame(&Frames[1],EFrame::Pressed);
    CheckFrame(nullptr,EFrame::Background);
    CheckFrame(&Frames[1],EFrame::Pressed);
    Check(Renderer.DetachExternalFeature(&SnowRows) && Renderer.GetActiveFeatureCount()==OriginalCount,
          "detach snow adapter");
    CheckFrame(&Frames[1],EFrame::Background);
    const auto Counters = Device->GetCounters();
    Check(!Counters.ValidationErrors && !Counters.ValidationWarnings,"validation diagnostics");
    Device = {};
    Renderer.Shutdown();
    std::printf("PASS ComputeForward %s frames=6 pixels=%u colour=1 depth=1 displacement=1 detached=1 validation=0\n",
                Label,6u*Size.Width*Size.Height);
}

class FTest final : public FEngineBase
{
    int OnRun() override try
    {
        const auto Frames = ComputeFrames();
        Draw<false>(WorkerPool(),TaskSystem(),Frames);
#if !MAHO_PLATFORM_ANDROID
        Draw<true>(WorkerPool(),TaskSystem(),Frames);
#endif
        return 0;
    }
    catch (const std::exception& Error)
    {
        std::fprintf(stderr,"ComputeForward failed: %s\n",Error.what());
        return 1;
    }
};
}

MAHO_IMPLEMENT_ENGINE(::ComputeForwardCases::FTest)
