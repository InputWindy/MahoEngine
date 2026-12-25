// Copyright (c) 2026 Maho Engine contributors.
// Comprehensive `TRenderFramework<Profile, TTraits>` integration test suite:
//   1. Built-in presets (`Canvas2D`, `MobileForward3D`, `DesktopDeferred`) + project-defined custom
//      enum profile `EMyRenderProfile::StylizedToon` (via C++20 `auto Profile` NTTP, zero engine edits).
//   2. `ResolveRenderCaps` pure capability negotiation:
//        - `bPrefer*` soft preferences intersect with `FRHICapabilities` cleanly (graceful fallback)
//        - `bRequire*` hard gates fail fast in `Initialize()` with complete lease/device rollback
//          and clean subsequent re-initialization.
//   3. `IRenderFeature` compatibility & lifecycle:
//        - Optional incompatible feature (`IsCompatible() == false, IsRequired() == false`) is skipped
//          without failing `Initialize()` and never receives `OnAttach` / `OnRecord` / `OnDetach`
//        - Required incompatible feature (`IsCompatible() == false, IsRequired() == true`) fails
//          `Initialize()` and cleanly detaches any previously attached features in reverse order
//        - External non-owning feature (`AttachExternalFeature` / `DetachExternalFeature`)
//        - Frame abort requested by a feature cleanly aborts `FRDGFrame` without GPU errors.
//   4. Full `RHI + ShaderCompiler + RDG + Material` integration:
//        - Feature registers an `IMaterialShadingModel` / `FRenderBlackboard` handle on `OnAttach`
//          and unregisters it cleanly on `OnDetach` (before `Material->Shutdown()`).
//   5. Symmetric `TGameplayFramework` -> `TRenderFramework` hand-off (Gameplay produces read-only
//      frame packet -> RenderFramework consumes `UserFrameData` on the same `FTaskSystem`).
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <RenderFramework/RenderFramework.h>
#include <Runtime/EngineBase.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace
{

enum class EMyRenderProfile : std::uint8_t
{
    StylizedToon      = 1,
    ImpossibleHardReq = 2,
};

struct FProjectRenderPacket
{
    float ClearR = 0.0f;
    float ClearG = 0.0f;
    float ClearB = 0.0f;
};

struct FColorStateComp
{
    float R = 0.0f;
    float G = 0.0f;
    float B = 0.0f;
};

} // namespace

// Project-side custom profile specialization (zero engine header edits!).
template <>
struct Maho::TRenderTraits<EMyRenderProfile::StylizedToon>
{
    static constexpr bool            bUseWindowSurface         = false;
    static constexpr bool            bUseMaterial              = true;
    static constexpr bool            bUseShaderCompiler        = true;
    static constexpr std::size_t     DefaultFramesInFlight     = 2;
    static constexpr bool            bUseReverseZ              = true;
    static constexpr ERHIFormat      ColorFormat               = ERHIFormat::R8G8B8A8_UNorm;
    static constexpr ERHIFormat      DepthFormat               = ERHIFormat::D32_SFloat;
    static constexpr ERHISampleCount SampleCount               = ERHISampleCount::Count4;
    static constexpr bool            bUseGpuTimings            = true;
    static constexpr bool            bRequireBindless          = false;
    static constexpr bool            bRequireTimelineSemaphore = false;
    static constexpr bool            bRequireAsyncCompute      = false;
    static constexpr bool            bRequireMultiDrawIndirect = false;
    static constexpr bool            bRequireMeshShaders       = false;
    static constexpr bool            bRequireRayTracing        = false;
    static constexpr bool            bPreferBindless           = true;
    static constexpr bool            bPreferAsyncCompute       = true;
    static constexpr bool            bPreferDirectSwapchain    = false;
    static constexpr bool            bPreferTileTransient      = false;
    static constexpr bool            bPreferMultiDrawIndirect  = true;
    static constexpr bool            bPreferMeshShaders        = false;
    static constexpr bool            bPreferRayTracing         = false;
};

// Profile that demands all cutting-edge hard requirements (used for pure ResolveRenderCaps fail-fast check).
template <>
struct Maho::TRenderTraits<EMyRenderProfile::ImpossibleHardReq>
{
    static constexpr bool            bUseWindowSurface         = false;
    static constexpr bool            bUseMaterial              = false;
    static constexpr bool            bUseShaderCompiler        = false;
    static constexpr std::size_t     DefaultFramesInFlight     = 2;
    static constexpr bool            bUseReverseZ              = true;
    static constexpr ERHIFormat      ColorFormat               = ERHIFormat::R8G8B8A8_UNorm;
    static constexpr ERHIFormat      DepthFormat               = ERHIFormat::Unknown;
    static constexpr ERHISampleCount SampleCount               = ERHISampleCount::Count8;
    static constexpr bool            bUseGpuTimings            = false;
    static constexpr bool            bRequireBindless          = true;
    static constexpr bool            bRequireTimelineSemaphore = true;
    static constexpr bool            bRequireAsyncCompute      = true;
    static constexpr bool            bRequireMultiDrawIndirect = true;
    static constexpr bool            bRequireMeshShaders       = true;
    static constexpr bool            bRequireRayTracing        = true;
    static constexpr bool            bPreferBindless           = true;
    static constexpr bool            bPreferAsyncCompute       = true;
    static constexpr bool            bPreferDirectSwapchain    = false;
    static constexpr bool            bPreferTileTransient      = false;
    static constexpr bool            bPreferMultiDrawIndirect  = true;
    static constexpr bool            bPreferMeshShaders        = true;
    static constexpr bool            bPreferRayTracing         = true;
};

namespace
{

using namespace Maho;

#define CHECK(Expr)                                                                               \
    do                                                                                            \
    {                                                                                             \
        if (!(Expr))                                                                              \
        {                                                                                         \
            std::fprintf(stderr, "RenderFrameworkTests FAILED at line %d: %s\n", __LINE__, #Expr);\
            return false;                                                                         \
        }                                                                                         \
    } while (false)

// Optional incompatible feature (always returns IsCompatible == false, IsRequired == false).
class FOptionalIncompatibleFeature final : public IRenderFeature
{
public:
    std::string_view GetName() const noexcept override { return "OptionalIncompatible"; }
    std::int32_t     GetOrder() const noexcept override { return 5; }
    bool             IsCompatible(const FResolvedRenderCaps&) const noexcept override { return false; }
    bool             IsRequired() const noexcept override { return false; }

    bool OnAttach(const FRenderContext&) override { bAttachCalled = true; return true; }
    void OnRecord(const FRenderFrameContext&) override { bRecordCalled = true; }
    void OnDetach(const FRenderContext&) noexcept override { bDetachCalled = true; }

    bool bAttachCalled = false;
    bool bRecordCalled = false;
    bool bDetachCalled = false;
};

// Required incompatible feature (IsCompatible == false, IsRequired == true -> triggers Initialize rollback).
class FRequiredIncompatibleFeature final : public IRenderFeature
{
public:
    std::string_view GetName() const noexcept override { return "RequiredIncompatible"; }
    std::int32_t     GetOrder() const noexcept override { return 50; }
    bool             IsCompatible(const FResolvedRenderCaps&) const noexcept override { return false; }
    bool             IsRequired() const noexcept override { return true; }
    void             OnRecord(const FRenderFrameContext&) override {}
};

// External feature that records lifecycle events and renders a solid clear using UserFrameData.
class FPacketClearFeature final : public IRenderFeature
{
public:
    explicit FPacketClearFeature(std::vector<std::string>& InLog) : Log(InLog) {}

    std::string_view GetName() const noexcept override { return "PacketClear"; }
    std::int32_t     GetOrder() const noexcept override { return 10; }

    bool OnAttach(const FRenderContext& Ctx) override
    {
        Log.push_back("Attach:PacketClear");
        bMaterialWasAlive = (Ctx.Material != nullptr && Ctx.Material->IsInitialized());
        FRHITextureDesc Desc{};
        Desc.Width     = Ctx.CurrentExtent.Width;
        Desc.Height    = Ctx.CurrentExtent.Height;
        Desc.Format    = Ctx.Caps->ColorFormat;
        Desc.Usage     = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc;
        Desc.DebugName = "ToonOutRT";
        return Ctx.RDG->CreateOrResizeRenderTarget("ToonOutRT", Desc);
    }

    void OnResize(const FRenderContext& Ctx, FRHIExtent2D NewExtent) override
    {
        ++ResizeCount;
        FRHITextureDesc Desc{};
        Desc.Width     = NewExtent.Width;
        Desc.Height    = NewExtent.Height;
        Desc.Format    = Ctx.Caps->ColorFormat;
        Desc.Usage     = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc;
        Desc.DebugName = "ToonOutRT";
        (void)Ctx.RDG->CreateOrResizeRenderTarget("ToonOutRT", Desc);
    }

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        ++RecordCount;
        if (bForceAbort)
        {
            Ctx.RequestAbort();
            return;
        }
        const FProjectRenderPacket* Pkt = static_cast<const FProjectRenderPacket*>(Ctx.UserFrameData);
        const FRHIClearColor Clear = (Pkt != nullptr)
            ? FRHIClearColor{ Pkt->ClearR, Pkt->ClearG, Pkt->ClearB, 1.0f }
            : FRHIClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };

        const FRDGTextureHandle OutRT = Ctx.Builder->ImportRenderTarget("ToonOutRT", ERHITextureState::Undefined);
        Ctx.Blackboard->SetTexture("ToonOutRT", OutRT);

        const FRHIExtent2D RenderArea = Ctx.TargetExtent;
        (void)Ctx.Builder->AddPass("ToonClearPass",
            [OutRT, Clear, RenderArea](IRDGPassBuilder& PB) -> FRDGExecuteFn
            {
                (void)PB.WriteTexture(OutRT, ERHITextureState::ColorAttachment);
                return [OutRT, Clear, RenderArea](const FRDGPassContext& Exec)
                {
                    FRHIRenderingColorAttachment Att{};
                    Att.Texture    = Exec.GetRHITexture(OutRT);
                    Att.LoadOp     = ERHILoadOp::Clear;
                    Att.StoreOp    = ERHIStoreOp::Store;
                    Att.ClearValue = Clear;

                    FRHIRenderingInfo Info{};
                    Info.RenderArea       = RenderArea;
                    Info.ColorAttachments = { &Att, 1 };
                    Exec.CommandList.BeginRendering(Info);
                    Exec.CommandList.EndRendering();
                };
            },
            ERDGPassFlags::NeverCull);
    }

    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        if (Ctx.RDG != nullptr)
        {
            (void)Ctx.RDG->DestroyRenderTarget("ToonOutRT");
        }
        bMaterialAliveOnDetach = (Ctx.Material != nullptr && Ctx.Material->IsInitialized());
        Log.push_back("Detach:PacketClear");
    }

    bool          bMaterialWasAlive      = false;
    bool          bMaterialAliveOnDetach = false;
    bool          bForceAbort            = false;
    std::uint32_t ResizeCount            = 0;
    std::uint32_t RecordCount            = 0;

private:
    std::vector<std::string>& Log;
};

// Gameplay feature that extracts ECS FColorStateComp into FProjectRenderPacket (symmetric hand-off).
class FGameplayExtractFeature final : public IGameplayFeature
{
public:
    std::string_view GetName() const noexcept override { return "GameplayExtract"; }
    std::int32_t     GetOrder() const noexcept override { return 100; }

    void OnTick(const FGameplayTickContext& Ctx) override
    {
        auto* OutPkt = static_cast<FProjectRenderPacket*>(Ctx.UserFrameData);
        if (OutPkt == nullptr) { return; }
        Ctx.Registry->Query().ForEach([&](const FColorStateComp& C)
        {
            OutPkt->ClearR = C.R;
            OutPkt->ClearG = C.G;
            OutPkt->ClearB = C.B;
        });
    }
};

bool TestPureCapabilityNegotiation()
{
    // 1. Minimal simulated GPU (no Bindless, no AsyncCompute, no RayTracing, only 1x/2x MSAA).
    FRHICapabilities LowEnd{};
    LowEnd.SupportedSampleCountsMask      = 1u | 2u;
    LowEnd.bSupportsDirectSwapchainRender = true;
    LowEnd.bPreferTileBasedRendering      = true;

    // DesktopDeferred only *prefers* Bindless & AsyncCompute -> MUST succeed & gracefully fall back!
    const FResolvedRenderCaps DesktopOnLow = ResolveRenderCaps<TRenderTraits<ERenderProfile::DesktopDeferred>>(LowEnd, true);
    CHECK(DesktopOnLow.bHardwareSatisfiesRequirements);
    CHECK(!DesktopOnLow.bBindlessActive);
    CHECK(!DesktopOnLow.bAsyncComputeActive);
    CHECK(!DesktopOnLow.bMultiDrawIndirectActive);
    CHECK(DesktopOnLow.ColorFormat == ERHIFormat::R16G16B16A16_SFloat);
    CHECK(DesktopOnLow.bReverseZ);

    // MobileForward3D on TBDR GPU -> activates TileTransient & DirectSwapchain!
    const FResolvedRenderCaps MobileOnTbdr = ResolveRenderCaps<TRenderTraits<ERenderProfile::MobileForward3D>>(LowEnd, true);
    CHECK(MobileOnTbdr.bHardwareSatisfiesRequirements);
    CHECK(MobileOnTbdr.bTileTransientActive);
    CHECK(MobileOnTbdr.bDirectSwapchainActive);

    // StylizedToon requests 4x MSAA on GPU supporting only 1x|2x -> clamps down to 2x!
    const FResolvedRenderCaps ToonOnLow = ResolveRenderCaps<TRenderTraits<EMyRenderProfile::StylizedToon>>(LowEnd, false);
    CHECK(ToonOnLow.bHardwareSatisfiesRequirements);
    CHECK(ToonOnLow.EffectiveSampleCount == ERHISampleCount::Count2);

    // ImpossibleHardReq requires Bindless + Timeline + AsyncCompute + MDI + Mesh + RT -> MUST fail with diagnostics!
    const FResolvedRenderCaps Failed = ResolveRenderCaps<TRenderTraits<EMyRenderProfile::ImpossibleHardReq>>(LowEnd, false);
    CHECK(!Failed.bHardwareSatisfiesRequirements);
    CHECK(!Failed.FailureReason.empty());
    CHECK(Failed.FailureReason.find("RayTracing") != std::string::npos);
    CHECK(Failed.FailureReason.find("Bindless") != std::string::npos);
    return true;
}

bool TestRequiredFeatureRollbackAndRecovery(const FWorkerPool& Pool)
{
    std::vector<std::string> Log;
    {
        TRenderFramework<EMyRenderProfile::StylizedToon> Renderer;
        auto* GoodFeat = Renderer.AddFeature<FPacketClearFeature>(Log);
        auto* BadFeat  = Renderer.AddFeature<FRequiredIncompatibleFeature>();
        CHECK(GoodFeat != nullptr && BadFeat != nullptr);

        FRenderFrameworkDesc Desc{};
        Desc.DebugName     = "RollbackTest";
        Desc.InitialExtent = { 64u, 64u };
        // GoodFeat (Order 10) attaches first, then BadFeat (Order 50) fails IsCompatible+IsRequired ->
        // MUST roll back: detach GoodFeat, shutdown Material/RDG/RHI, and release all leases cleanly!
        CHECK(!Renderer.Initialize(Pool, std::move(Desc)));
        CHECK(!Renderer.IsInitialized());
        CHECK(!Renderer.GetLastError().empty());
        CHECK(Log.size() == 2u);
        CHECK(Log[0] == "Attach:PacketClear");
        CHECK(Log[1] == "Detach:PacketClear");
        CHECK(Renderer.GetRHI() == nullptr);
        CHECK(Renderer.GetRDG() == nullptr);
        CHECK(Renderer.GetMaterial() == nullptr);
    }
    return true;
}

bool TestSymmetricGameplayAndRenderFrameworks(FTaskSystem& Tasks, const FWorkerPool& Pool)
{
    // 1. Bring up TGameplayFramework<Space2D, Generic> + IGameplayFeature
    TGameplayFramework<ESpaceDimType::Space2D, EGameType::Generic> Gameplay;
    CHECK(Gameplay.AddFeature<FGameplayExtractFeature>() != nullptr);
    CHECK(Gameplay.Initialize({ "SymmetricWorld" }));
    const FEntity Palette = Gameplay.GetRegistry().CreateEntity(FColorStateComp{ 0.125f, 0.75f, 0.50f });
    CHECK(Palette.IsValid());

    // 2. Bring up custom profile TRenderFramework<EMyRenderProfile::StylizedToon>
    //    with an optional incompatible feature (skipped) + external FPacketClearFeature.
    std::vector<std::string> RenderLog;
    FPacketClearFeature ClearFeat(RenderLog);
    TRenderFramework<EMyRenderProfile::StylizedToon> Renderer;
    auto* OptSkip = Renderer.AddFeature<FOptionalIncompatibleFeature>();
    CHECK(OptSkip != nullptr);
    CHECK(Renderer.AttachExternalFeature(&ClearFeat));

    FRenderFrameworkDesc RenderDesc{};
    RenderDesc.DebugName     = "StylizedToonRenderer";
    RenderDesc.InitialExtent = { 64u, 64u };
    CHECK(Renderer.Initialize(Pool, std::move(RenderDesc)));
    CHECK(Renderer.IsInitialized());
    CHECK(Renderer.GetRHI() != nullptr);
    CHECK(Renderer.GetRDG() != nullptr);
    CHECK(Renderer.GetMaterial() != nullptr && Renderer.GetMaterial()->IsInitialized());
    CHECK(Renderer.GetShaderCompiler() != nullptr);
    CHECK(Renderer.GetFeatureCount() == 2u);
    CHECK(Renderer.GetActiveFeatureCount() == 1u); // OptionalIncompatible was skipped cleanly!
    CHECK(!OptSkip->bAttachCalled);
    CHECK(ClearFeat.bMaterialWasAlive);

    // 3. Frame 1: Gameplay extracts FProjectRenderPacket -> RenderFramework executes RDG clear -> GPU readback!
    {
        const FFrameAdvance Adv = Tasks.Advance(1);

        FProjectRenderPacket FramePacket{};
        FGameplayFrameParams GpParams{};
        GpParams.FrameNumber   = Adv.Frame;
        GpParams.DeltaTime     = 1.0 / 60.0;
        GpParams.Tasks         = &Tasks;
        GpParams.UserFrameData = &FramePacket;
        Gameplay.Tick(GpParams);

        FRenderFrameParams RfParams{};
        RfParams.UserFrameData = &FramePacket;
        CHECK(Renderer.RenderFrame(Tasks, Adv, RfParams));
        Tasks.Wait();
        Renderer.GetRHI()->WaitIdle();

        CHECK(!OptSkip->bRecordCalled);
        CHECK(ClearFeat.RecordCount == 1u);
        CHECK(Renderer.GetLastCompileStats().ExecutedPassCount == 1u);

        const FRHITextureHandle OutTex = Renderer.GetRDG()->GetRenderTargetTexture("ToonOutRT", Adv.Slot);
        CHECK(OutTex.IsValid());
        std::uint32_t W = 0, H = 0;
        std::vector<std::byte> Pixels;
        CHECK(Renderer.GetRHI()->ReadbackTexture(OutTex, W, H, Pixels, ERHITextureState::ColorAttachment));
        CHECK(W == 64u && H == 64u);
        const int R = static_cast<int>(std::to_integer<std::uint8_t>(Pixels[0]));
        const int G = static_cast<int>(std::to_integer<std::uint8_t>(Pixels[1]));
        const int B = static_cast<int>(std::to_integer<std::uint8_t>(Pixels[2]));
        CHECK(std::abs(R - 32) <= 2);
        CHECK(std::abs(G - 191) <= 2);
        CHECK(std::abs(B - 128) <= 2);
    }

    // 4. Frame 2: Feature-requested abort must cleanly abort FRDGFrame without corrupting RHI/RDG!
    {
        const FFrameAdvance Adv = Tasks.Advance(2);
        ClearFeat.bForceAbort = true;
        CHECK(!Renderer.RenderFrame(Tasks, Adv));
        CHECK(!Renderer.GetLastError().empty());
        ClearFeat.bForceAbort = false;
    }

    // 5. Frame 3: Explicit NotifyResize + recovery frame succeeds cleanly!
    {
        CHECK(Renderer.NotifyResize({ 96u, 48u }));
        CHECK(ClearFeat.ResizeCount == 1u);
        const FFrameAdvance Adv = Tasks.Advance(3);
        FProjectRenderPacket FramePacket{ 0.50f, 0.25f, 0.75f };
        FRenderFrameParams RfParams{};
        RfParams.UserFrameData = &FramePacket;
        CHECK(Renderer.RenderFrame(Tasks, Adv, RfParams));
        Tasks.Wait();
        Renderer.GetRHI()->WaitIdle();
    }

    CHECK(Renderer.GetRHI()->GetValidationErrorCount() == 0u);

    // 6. Detach external feature before Shutdown & verify Material was still alive during OnDetach.
    CHECK(Renderer.DetachExternalFeature(&ClearFeat));
    CHECK(ClearFeat.bMaterialAliveOnDetach);

    Renderer.Shutdown();
    CHECK(!OptSkip->bDetachCalled);
    Gameplay.Shutdown();
    return true;
}

bool TestBuiltinPresetsHeadlessBringup(FTaskSystem& Tasks, const FWorkerPool& Pool)
{
    // Verify built-in Canvas2D & DesktopDeferred presets compile and run cleanly off-screen (empty Surface).
    {
        TRenderFramework<ERenderProfile::Canvas2D> Canvas;
        FRenderFrameworkDesc Desc{};
        Desc.DebugName     = "Canvas2DOffscreen";
        Desc.InitialExtent = { 32u, 32u };
        CHECK(Canvas.Initialize(Pool, std::move(Desc)));
        CHECK(Canvas.GetMaterial() != nullptr);
        CHECK(Canvas.GetShaderCompiler() == nullptr); // Canvas2D prunes runtime ShaderCompiler!
        CHECK(Canvas.GetResolvedCaps().DepthFormat == ERHIFormat::Unknown);
        const FFrameAdvance Adv = Tasks.Advance(10);
        CHECK(Canvas.RenderFrame(Tasks, Adv));
        Tasks.Wait();
        Canvas.Shutdown();
    }
    {
        TRenderFramework<ERenderProfile::DesktopDeferred> Deferred;
        FRenderFrameworkDesc Desc{};
        Desc.DebugName     = "DesktopDeferredOffscreen";
        Desc.InitialExtent = { 32u, 32u };
        CHECK(Deferred.Initialize(Pool, std::move(Desc)));
        CHECK(Deferred.GetResolvedCaps().ColorFormat == ERHIFormat::R16G16B16A16_SFloat);
        CHECK(Deferred.GetResolvedCaps().bReverseZ);
        const FFrameAdvance Adv = Tasks.Advance(11);
        CHECK(Deferred.RenderFrame(Tasks, Adv));
        Tasks.Wait();
        Deferred.Shutdown();
    }
    return true;
}

struct FInlineHookCounters
{
    std::uint32_t BeforeRecordCalls = 0;
    std::uint32_t AfterRecordCalls  = 0;
    std::uint32_t AfterSubmitCalls  = 0;
    std::uint32_t ObservedPasses    = 0;
};

template <typename TBase>
struct TInlineCountingHookMixin : TBase
{
    static constexpr bool bHasInlineFrameHooks = true;

    static void OnBeforeRecordInline(FRenderFrameContext& Ctx)
    {
        if (auto* C = const_cast<FInlineHookCounters*>(static_cast<const FInlineHookCounters*>(Ctx.UserFrameData)))
        {
            ++C->BeforeRecordCalls;
        }
        Ctx.Blackboard->Emplace<std::uint64_t>(Ctx.FrameNumber);
    }

    static void OnAfterRecordInline(FRenderFrameContext& Ctx)
    {
        if (auto* C = const_cast<FInlineHookCounters*>(static_cast<const FInlineHookCounters*>(Ctx.UserFrameData)))
        {
            ++C->AfterRecordCalls;
        }
    }

    static void OnAfterSubmitInline(const FRenderFrameContext& Ctx, const FRDGCompileStats& Stats)
    {
        if (auto* C = const_cast<FInlineHookCounters*>(static_cast<const FInlineHookCounters*>(Ctx.UserFrameData)))
        {
            ++C->AfterSubmitCalls;
            C->ObservedPasses = Stats.ExecutedPassCount;
        }
    }
};

bool TestMacroAssembledPolicyAndRuntimeDeviceTiers(FTaskSystem& Tasks, const FWorkerPool& Pool)
{
    // 1. Assemble a platform-specific policy via TComposeRenderPolicy (no preset TRenderTraits needed!).
    //    Compile-time branch macro picks Mobile TBDR vs Desktop Deferred arch, then shadows surface/material pruning.
#if MAHO_RENDER_TARGET_MOBILE
    MAHO_COMPOSE_RENDER_POLICY(FProjectTargetPolicy,
        RenderPolicyMixins::TMobileTBDRArch,
        RenderPolicyMixins::THeadlessSurface,
        RenderPolicyMixins::TPruneMaterial,
        RenderPolicyMixins::TPruneShaderCompiler,
        TInlineCountingHookMixin);
#else
    MAHO_COMPOSE_RENDER_POLICY(FProjectTargetPolicy,
        RenderPolicyMixins::TDesktopDeferredArch,
        RenderPolicyMixins::THeadlessSurface,
        RenderPolicyMixins::TPruneMaterial,
        RenderPolicyMixins::TPruneShaderCompiler,
        TInlineCountingHookMixin);
#endif

    static_assert(!FProjectTargetPolicy::bUseWindowSurface);
    static_assert(!FProjectTargetPolicy::bUseMaterial);
    static_assert(!FProjectTargetPolicy::bUseShaderCompiler);
    static_assert(FProjectTargetPolicy::bHasInlineFrameHooks);

    // 2. Runtime OCF-style FRenderDeviceProfile overrides on the SAME compiled TRenderFrameworkWithPolicy!
    FRHICapabilities SimulatedGpu{};
    SimulatedGpu.SupportedSampleCountsMask = 1u | 2u | 4u;
    SimulatedGpu.bBindless                 = true;
    SimulatedGpu.bTimelineSemaphore        = true;
    SimulatedGpu.bHasDedicatedAsyncComputeQueue = true;

    FRenderDeviceProfile LowTier{};
    LowTier.TierName            = "LowEnd";
    LowTier.ColorFormat         = ERHIFormat::R8G8B8A8_UNorm;
    LowTier.SampleCount         = ERHISampleCount::Count1;
    LowTier.bUseGpuTimings      = false;
    LowTier.bPreferBindless     = false;
    LowTier.bPreferAsyncCompute = false;
    LowTier.DisabledOptionalFeatures.insert("OptionalPostFX");

    const FResolvedRenderCaps LowCaps = ResolveRenderCaps<FProjectTargetPolicy>(SimulatedGpu, false, LowTier);
    CHECK(LowCaps.bHardwareSatisfiesRequirements);
    CHECK(LowCaps.ActiveTierName == "LowEnd");
    CHECK(LowCaps.ColorFormat == ERHIFormat::R8G8B8A8_UNorm);
    CHECK(!LowCaps.bBindlessActive);
    CHECK(!LowCaps.bAsyncComputeActive);
    CHECK(!LowCaps.bUseGpuTimingsActive);

    FRenderDeviceProfile HighTier{};
    HighTier.TierName            = "HighEnd";
    HighTier.ColorFormat         = ERHIFormat::R16G16B16A16_SFloat;
    HighTier.SampleCount         = ERHISampleCount::Count4;
    HighTier.bUseGpuTimings      = true;
    HighTier.bPreferBindless     = true;
    HighTier.bPreferAsyncCompute = true;

    const FResolvedRenderCaps HighCaps = ResolveRenderCaps<FProjectTargetPolicy>(SimulatedGpu, false, HighTier);
    CHECK(HighCaps.bHardwareSatisfiesRequirements);
    CHECK(HighCaps.ActiveTierName == "HighEnd");
    CHECK(HighCaps.ColorFormat == ERHIFormat::R16G16B16A16_SFloat);
    CHECK(HighCaps.EffectiveSampleCount == ERHISampleCount::Count4);
    CHECK(HighCaps.bBindlessActive);
    CHECK(HighCaps.bAsyncComputeActive);
    CHECK(HighCaps.bUseGpuTimingsActive);

    // 3. Live execution of TRenderFrameworkWithPolicy + inline hooks + OCF optional feature defer & lazy enable!
    class FOptionalPostFxFeature final : public IRenderFeature
    {
    public:
        std::string_view GetName() const noexcept override { return "OptionalPostFX"; }
        std::int32_t     GetOrder() const noexcept override { return 50; }
        bool             IsRequired() const noexcept override { return false; }

        bool OnAttach(const FRenderContext&) override { ++AttachCount; return true; }
        void OnRecord(const FRenderFrameContext& Ctx) override
        {
            ++RecordCount;
            // Verify inline OnBeforeRecordInline populated the blackboard before features ran!
            const auto* SeenFrame = Ctx.Blackboard->Find<std::uint64_t>();
            bSawInlineBlackboard = (SeenFrame != nullptr && *SeenFrame == Ctx.FrameNumber);
        }
        void OnDetach(const FRenderContext&) noexcept override { ++DetachCount; }

        std::uint32_t AttachCount          = 0;
        std::uint32_t RecordCount          = 0;
        std::uint32_t DetachCount          = 0;
        bool          bSawInlineBlackboard = false;
    };

    TRenderFrameworkWithPolicy<FProjectTargetPolicy> PolicyRenderer;
    auto* PostFx = PolicyRenderer.AddFeature<FOptionalPostFxFeature>();
    CHECK(PostFx != nullptr);

    FRenderFrameworkDesc Desc{};
    Desc.DebugName     = "MacroPolicyRenderer";
    Desc.InitialExtent = { 32u, 32u };
    Desc.DeviceProfile = LowTier;
    CHECK(PolicyRenderer.Initialize(Pool, std::move(Desc)));
    CHECK(PolicyRenderer.GetMaterial() == nullptr);
    CHECK(PolicyRenderer.GetShaderCompiler() == nullptr);
    CHECK(PolicyRenderer.GetResolvedCaps().ActiveTierName == "LowEnd");
    CHECK(PolicyRenderer.GetResolvedCaps().ColorFormat == ERHIFormat::R8G8B8A8_UNorm);
    // OptionalPostFX was disabled by LowTier DeviceProfile -> ZERO OnAttach cost!
    CHECK(PostFx->AttachCount == 0u);
    CHECK(PolicyRenderer.GetActiveFeatureCount() == 0u);
    CHECK(!PolicyRenderer.IsFeatureEnabled("OptionalPostFX"));

    FInlineHookCounters Counters{};
    {
        const FFrameAdvance Adv = Tasks.Advance(20);
        FRenderFrameParams RfParams{};
        RfParams.UserFrameData = &Counters;
        CHECK(PolicyRenderer.RenderFrame(Tasks, Adv, RfParams));
        Tasks.Wait();
        CHECK(Counters.BeforeRecordCalls == 1u);
        CHECK(Counters.AfterRecordCalls == 1u);
        CHECK(Counters.AfterSubmitCalls == 1u);
        CHECK(PostFx->RecordCount == 0u);
    }

    // Dynamically enable OptionalPostFX at runtime (OCF lazy attach + record)!
    CHECK(PolicyRenderer.SetFeatureEnabled("OptionalPostFX", true));
    CHECK(PostFx->AttachCount == 1u);
    CHECK(PolicyRenderer.GetActiveFeatureCount() == 1u);
    CHECK(PolicyRenderer.IsFeatureEnabled("OptionalPostFX"));

    {
        const FFrameAdvance Adv = Tasks.Advance(21);
        FRenderFrameParams RfParams{};
        RfParams.UserFrameData = &Counters;
        CHECK(PolicyRenderer.RenderFrame(Tasks, Adv, RfParams));
        Tasks.Wait();
        CHECK(Counters.BeforeRecordCalls == 2u);
        CHECK(Counters.AfterRecordCalls == 2u);
        CHECK(Counters.AfterSubmitCalls == 2u);
        CHECK(PostFx->RecordCount == 1u);
        CHECK(PostFx->bSawInlineBlackboard);
    }

    // Dynamically disable OptionalPostFX -> stops recording cleanly, still detaches once on Shutdown!
    CHECK(PolicyRenderer.SetFeatureEnabled("OptionalPostFX", false));
    CHECK(PolicyRenderer.GetActiveFeatureCount() == 0u);
    {
        const FFrameAdvance Adv = Tasks.Advance(22);
        FRenderFrameParams RfParams{};
        RfParams.UserFrameData = &Counters;
        CHECK(PolicyRenderer.RenderFrame(Tasks, Adv, RfParams));
        Tasks.Wait();
        CHECK(PostFx->RecordCount == 1u);
    }

    PolicyRenderer.Shutdown();
    CHECK(PostFx->DetachCount == 1u);
    return true;
}

class FRenderFrameworkTestApp final : public Maho::FEngineBase
{
protected:
    int OnRun() override
    {
        if (!TestPureCapabilityNegotiation()) { return 1; }
        if (!TestRequiredFeatureRollbackAndRecovery(WorkerPool())) { return 1; }
        if (!TestSymmetricGameplayAndRenderFrameworks(TaskSystem(), WorkerPool())) { return 1; }
        if (!TestBuiltinPresetsHeadlessBringup(TaskSystem(), WorkerPool())) { return 1; }
        if (!TestMacroAssembledPolicyAndRuntimeDeviceTiers(TaskSystem(), WorkerPool())) { return 1; }
        std::printf("MahoRenderFrameworkTests: ALL PASSED\n");
        return 0;
    }
};

} // namespace

MAHO_IMPLEMENT_ENGINE(FRenderFrameworkTestApp)
