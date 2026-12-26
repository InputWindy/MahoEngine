// Copyright (c) 2026 Maho Engine contributors.
// Comprehensive `TRenderFramework<Profile, TTraits>` integration test suite:
//   1. Built-in presets (`Canvas2D`, `MobileForward3D`, `GPUDriven`) + project-defined custom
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
//        - Frame abort requested by a feature cleanly aborts the graph without GPU errors.
//   4. Full `RHI + ShaderCompiler + RDG + Material` integration:
//        - Feature registers an `IMaterialShadingModel` / `FRenderBlackboard` handle on `OnAttach`
//          and unregisters it cleanly on `OnDetach` (before `Material->Shutdown()`).
//   5. Gameplay finishes a packet before RenderFrame. Recording owns an immutable snapshot
//      and the driver immediately reuses the original packet.
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <RenderFramework/RenderFramework.h>
#include <Runtime/EngineBase.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <span>
#include <stdexcept>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace
{
bool WaitForTestDevice()
{
    const auto Device = Maho::GetRHI();
    return Device && Device->WaitIdle();
}
}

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
    std::uint64_t Frame = 0;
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
        LastFrame = Ctx.FrameNumber;
        LastSlot = Ctx.Builder.GetSlot();
        if (bForceAbort)
        {
            Ctx.RequestAbort();
            return;
        }
        const auto* Input = static_cast<const FProjectRenderPacket*>(Ctx.UserFrameData);
        const auto Packet = std::make_shared<const FProjectRenderPacket>(Input ? *Input : FProjectRenderPacket{});
        LastPacket = Packet;

        const FRDGTextureHandle OutRT = Ctx.Builder.ImportRenderTarget("ToonOutRT", ERHITextureState::Undefined);
        Ctx.Blackboard->SetTexture("ToonOutRT", OutRT);

        const FRHIExtent2D RenderArea = Ctx.TargetExtent;
        (void)Ctx.Builder.AddPass("ToonClearPass",
            [OutRT, Packet, RenderArea, AppFrame = Ctx.FrameNumber, Fail = bFailRecording,
             Stale = &StalePackets, Count = &Consumed](IRDGPassBuilder& PB) -> FRDGExecuteFn
            {
                (void)PB.WriteTexture(OutRT, ERHITextureState::ColorAttachment);
                return [=](const FRDGPassContext& Exec)
                {
                    if (Fail) throw std::runtime_error("intentional recording failure");
                    if (Packet->Frame && Packet->Frame != AppFrame) Stale->fetch_add(1);
                    Count->fetch_add(1);
                    const FRHIClearColor Clear{ Packet->ClearR, Packet->ClearG, Packet->ClearB, 1.0f };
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
        bReleasedBeforeDetach = LastPacket.expired();
        bMaterialAliveOnDetach = (Ctx.Material != nullptr && Ctx.Material->IsInitialized());
        Log.push_back("Detach:PacketClear");
    }

    bool          bMaterialWasAlive      = false;
    bool          bMaterialAliveOnDetach = false;
    bool          bForceAbort            = false;
    bool          bFailRecording         = false;
    bool          bReleasedBeforeDetach  = false;
    std::weak_ptr<const FProjectRenderPacket> LastPacket;
    std::atomic<unsigned> StalePackets{0};
    std::atomic<unsigned> Consumed{0};
    std::uint32_t ResizeCount            = 0;
    std::uint32_t RecordCount            = 0;
    std::uint64_t LastFrame              = 0;
    std::size_t   LastSlot               = 0;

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
        Producer = {};
        if (!Ctx.Tasks) return;
        auto* OutPkt = static_cast<FProjectRenderPacket*>(Ctx.UserFrameData);
        if (OutPkt == nullptr) { return; }
        Ctx.Registry->Query().ForEach([&](const FColorStateComp& C)
        {
            // Only the driver touches the ECS. Workers receive immutable copies.
            const FProjectRenderPacket Snapshot{ C.R, C.G, C.B, Ctx.Tasks->Frame() };
            Producer = Ctx.Tasks->AddTask("Gameplay.Extract",
                [OutPkt, Snapshot](FTaskBuilder& B)
                {
                    const auto Out = B.Write(*OutPkt);
                    return [Out, Snapshot]() { *Out = Snapshot; };
                });
        });
    }

    FTaskHandle Producer{};
};

// Test the consumer-defined profile without depending on a particular application template.
struct FHeadlessDrivenTraits : TExtendRenderPolicy<TRenderTraits<ERenderProfile::GPUDriven>,
    RenderPolicyMixins::THeadlessSurface>
{
    static constexpr bool bRequireBindless = true;
    static constexpr bool bRequireMultiDrawIndirect = true;
};

bool TestHeadlessGPUDrivenProfile()
{
    using Traits = TRenderFramework<ERenderProfile::GPUDriven, FHeadlessDrivenTraits>::FTraits;
    static_assert(!Traits::bUseWindowSurface && Traits::bUseMaterial && Traits::bUseShaderCompiler);
    for (unsigned Mask = 0; Mask < 8; ++Mask)
    {
        FRHICapabilities Caps{};
        Caps.bBindless = (Mask & 1) != 0;
        Caps.bMultiDrawIndirect = (Mask & 2) != 0;
        Caps.bSupportsAsyncComputeBatches = (Mask & 4) != 0;
        const auto Resolved = ResolveRenderCaps<Traits>(Caps, false);
        const bool Supported = Caps.bBindless && Caps.bMultiDrawIndirect;
        CHECK(Resolved.bHardwareSatisfiesRequirements == Supported);
        CHECK(Resolved.bBindlessActive == Caps.bBindless);
        CHECK(Resolved.bMultiDrawIndirectActive == Caps.bMultiDrawIndirect);
        CHECK(Resolved.bAsyncComputeActive == Caps.bSupportsAsyncComputeBatches);
        CHECK(!Resolved.bDirectSwapchainActive && Resolved.FailureReason.empty() == Supported);
    }
    return true;
}

bool TestPureCapabilityNegotiation()
{
    // 1. Minimal simulated GPU (no Bindless, no AsyncCompute, no RayTracing, only 1x/2x MSAA).
    FRHICapabilities LowEnd{};
    LowEnd.SupportedSampleCountsMask      = 1u | 2u;
    LowEnd.bSupportsDirectSwapchainRender = true;
    LowEnd.bSupportsLazilyAllocatedMemory = true;

    // The shared profile records preferences. Projects choose their hard requirements.
    const FResolvedRenderCaps DrivenOnLow = ResolveRenderCaps<TRenderTraits<ERenderProfile::GPUDriven>>(LowEnd, true);
    CHECK(DrivenOnLow.bHardwareSatisfiesRequirements);
    CHECK(!DrivenOnLow.bBindlessActive);
    CHECK(!DrivenOnLow.bAsyncComputeActive);
    CHECK(!DrivenOnLow.Raw.bSupportsAsyncComputeBatches && DrivenOnLow.FailureReason.empty());
    CHECK(!DrivenOnLow.bMultiDrawIndirectActive);
    CHECK(DrivenOnLow.ColorFormat == ERHIFormat::R16G16B16A16_SFloat);
    CHECK(DrivenOnLow.bReverseZ);

    // MobileForward3D on TBDR GPU -> activates TileTransient & DirectSwapchain!
    const FResolvedRenderCaps MobileOnTbdr = ResolveRenderCaps<TRenderTraits<ERenderProfile::MobileForward3D>>(LowEnd, true);
    CHECK(MobileOnTbdr.bHardwareSatisfiesRequirements);
    CHECK(MobileOnTbdr.bTileTransientActive);
    CHECK(MobileOnTbdr.bDirectSwapchainActive);

    // StylizedToon requests 4x MSAA on GPU supporting only 1x|2x -> clamps down to 2x!
    const FResolvedRenderCaps ToonOnLow = ResolveRenderCaps<TRenderTraits<EMyRenderProfile::StylizedToon>>(LowEnd, false);
    CHECK(ToonOnLow.bHardwareSatisfiesRequirements);
    CHECK(ToonOnLow.EffectiveSampleCount == ERHISampleCount::Count2);

    // A hard requirement alone must fail on a graphics-only device, even with preference disabled.
    using FDriven = TRenderTraits<ERenderProfile::GPUDriven>;
    auto Strict = FRenderDeviceProfile::FromTraits<FDriven>();
    Strict.bRequireAsyncCompute = true;
    Strict.bPreferAsyncCompute = false;
    const auto Unsupported = ResolveRenderCaps<FDriven>(LowEnd, false, Strict);
    CHECK(!Unsupported.bHardwareSatisfiesRequirements && !Unsupported.bAsyncComputeActive);
    CHECK(Unsupported.FailureReason.find("AsyncComputeBatches") != std::string::npos);
    auto Capable = LowEnd;
    Capable.bSupportsAsyncComputeBatches = true;
    const auto Supported = ResolveRenderCaps<FDriven>(Capable, false, Strict);
    CHECK(Supported.bHardwareSatisfiesRequirements && Supported.bAsyncComputeActive);
    CHECK(Supported.FailureReason.empty());

    // Multiple missing requirements must each have a diagnostic.
    const FResolvedRenderCaps Failed = ResolveRenderCaps<TRenderTraits<EMyRenderProfile::ImpossibleHardReq>>(LowEnd, false);
    CHECK(!Failed.bHardwareSatisfiesRequirements);
    CHECK(!Failed.FailureReason.empty());
    CHECK(Failed.FailureReason.find("RayTracing") != std::string::npos);
    CHECK(Failed.FailureReason.find("Bindless") != std::string::npos);
    CHECK(Failed.FailureReason.find("AsyncComputeBatches") != std::string::npos);
    return true;
}

bool TestRequiredFeatureRollbackAndRecovery(const FWorkerPool& Pool)
{
    {
        TRenderFramework<EMyRenderProfile::StylizedToon> Renderer;
        FRenderFrameworkDesc ZeroDepth{};
        ZeroDepth.DeviceProfile.FramesInFlight = 0;
        CHECK(!Renderer.Initialize(Pool, std::move(ZeroDepth)));
        CHECK(Renderer.GetLastError().find("FramesInFlight") != std::string_view::npos);
        CHECK(!Renderer.GetRHI() && !Renderer.GetRDG());
    }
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
    TGameplayFramework<ESpaceDimType::Space2D> Gameplay;
    CHECK(Gameplay.AddFeature<FGameplayExtractFeature>() != nullptr);
    CHECK(Gameplay.Initialize({ "SymmetricWorld" }));
    const FEntity Palette = Gameplay.GetRegistry().CreateEntity(FColorStateComp{ 0.125f, 0.75f, 0.50f });
    CHECK(Palette.IsValid());

    // 2. Bring up custom profile TRenderFramework<EMyRenderProfile::StylizedToon>
    //    with an optional incompatible feature (skipped) + external FPacketClearFeature.
    std::vector<std::string> RenderLog;
    FPacketClearFeature ClearFeat(RenderLog);
    FOptionalIncompatibleFeature Optional;
    auto* OptSkip = &Optional;
    TRenderFramework<EMyRenderProfile::StylizedToon> Renderer;
    CHECK(Renderer.AttachExternalFeature(OptSkip));
    CHECK(Renderer.AttachExternalFeature(&ClearFeat));

    FRenderFrameworkDesc RenderDesc{};
    RenderDesc.DebugName     = "StylizedToonRenderer";
    RenderDesc.InitialExtent = { 64u, 64u };
    // Force a task slot and render slot mismatch on frame one.
    RenderDesc.FramesInFlight = 1;
    CHECK(Renderer.Initialize(Pool, std::move(RenderDesc)));
    CHECK(Renderer.IsInitialized());
    CHECK(Renderer.GetRHI() != nullptr);
    CHECK(Renderer.GetRDG() && Renderer.GetRDG()->GetSlotCount() == 1);
    {
        FRDGBuilder Draft(*Renderer.GetRDG());
        const auto Original = Renderer.GetMaterial()->GetParameterSnapshot(0).Buffer;
        TRenderFramework<EMyRenderProfile::StylizedToon> Second;
        FRenderFrameworkDesc Borrow{};
        Borrow.bBorrowInitializedRHI = true;
        CHECK(!Second.Initialize(Pool, std::move(Borrow)));
        CHECK(Draft && Renderer.GetRDG()->IsInitialized() && Renderer.GetRHI()->IsInitialized());
        CHECK(Original.IsValid() && Original == Renderer.GetMaterial()->GetParameterSnapshot(0).Buffer);
    }
    CHECK(Renderer.GetMaterial() && Renderer.GetMaterial()->GetParameterSnapshot(0).Buffer.IsValid());
    CHECK(!Renderer.GetMaterial()->GetParameterSnapshot(1).Buffer.IsValid());
    CHECK(Renderer.GetMaterial() != nullptr && Renderer.GetMaterial()->IsInitialized());
    CHECK(Renderer.GetShaderCompiler() != nullptr);
    CHECK(Renderer.GetFeatureCount() == 2u);
    CHECK(Renderer.GetActiveFeatureCount() == 1u); // OptionalIncompatible was skipped cleanly!
    CHECK(!OptSkip->bAttachCalled);
    CHECK(ClearFeat.bMaterialWasAlive);

    // 3. Frame 1: Gameplay extracts FProjectRenderPacket -> RenderFramework executes RDG clear -> GPU readback!
    {
        Tasks.Advance(1);
        CHECK(Tasks.Slot() != 0);

        FProjectRenderPacket FramePacket{};
        FGameplayFrameParams GpParams{};
        GpParams.FrameNumber   = Tasks.Frame();
        GpParams.DeltaTime     = 1.0 / 60.0;
        GpParams.Tasks         = &Tasks;
        GpParams.UserFrameData = &FramePacket;
        CHECK(Gameplay.Tick(GpParams) == EGameplayTickResult::Success);
        CHECK(FramePacket.Frame == Tasks.Frame()); // Default Tick joins its producers.

        FRenderFrameParams RfParams{};
        RfParams.UserFrameData = &FramePacket;
        CHECK(Renderer.RenderFrame(Tasks, RfParams));
        FramePacket = { 1.f, 0.f, 1.f, UINT64_MAX };
        CHECK(Renderer.WaitForSubmissions());
        CHECK(ClearFeat.StalePackets == 0 && ClearFeat.LastPacket.expired());

        CHECK(!OptSkip->bRecordCalled);
        CHECK(ClearFeat.RecordCount == 1u);
        CHECK(ClearFeat.LastFrame == Tasks.Frame() && ClearFeat.LastSlot == 0);
        CHECK(Renderer.GetLastCompileStats().ExecutedPassCount == 1u);

        std::uint32_t W = 0, H = 0;
        std::vector<std::byte> Pixels;
        CHECK(Renderer.GetRDG()->ReadbackRenderTarget("ToonOutRT", ClearFeat.LastSlot, W, H, Pixels));
        CHECK(W == 64u && H == 64u);
        const int R = static_cast<int>(std::to_integer<std::uint8_t>(Pixels[0]));
        const int G = static_cast<int>(std::to_integer<std::uint8_t>(Pixels[1]));
        const int B = static_cast<int>(std::to_integer<std::uint8_t>(Pixels[2]));
        CHECK(std::abs(R - 32) <= 2);
        CHECK(std::abs(G - 191) <= 2);
        CHECK(std::abs(B - 128) <= 2);
    }

    // 4. Frame 2: Feature-requested abort must cleanly abort the graph without corrupting RHI/RDG!
    {
        Tasks.Advance(2);
        ClearFeat.bForceAbort = true;
        CHECK(!Renderer.RenderFrame(Tasks));
        CHECK(!Renderer.GetLastError().empty());
        ClearFeat.bForceAbort = false;
    }

    // 5. Frame 3: Explicit NotifyResize + recovery frame succeeds cleanly!
    {
        CHECK(Renderer.NotifyResize({ 96u, 48u }));
        CHECK(ClearFeat.ResizeCount == 1u);
        Tasks.Advance(3);
        FProjectRenderPacket FramePacket{ 0.50f, 0.25f, 0.75f };
        FRenderFrameParams RfParams{};
        RfParams.UserFrameData = &FramePacket;
        CHECK(Renderer.RenderFrame(Tasks, RfParams));
        Tasks.Wait();
        CHECK(Renderer.WaitForSubmissions() && WaitForTestDevice());
        CHECK(ClearFeat.LastFrame == Tasks.Frame() && ClearFeat.LastSlot == 0);
    }

    CHECK(Renderer.GetRHI()->GetCounters().ValidationErrors == 0u);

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
    // Verify built-in Canvas2D & GPUDriven presets compile and run cleanly off-screen (empty Surface).
    {
        TRenderFramework<ERenderProfile::Canvas2D> Canvas;
        FRenderFrameworkDesc Desc{};
        Desc.DebugName     = "Canvas2DOffscreen";
        Desc.InitialExtent = { 32u, 32u };
        CHECK(Canvas.Initialize(Pool, std::move(Desc)));
        CHECK(Canvas.GetMaterial() != nullptr);
        CHECK(Canvas.GetShaderCompiler() != nullptr);
        CHECK(Canvas.GetResolvedCaps().DepthFormat == ERHIFormat::Unknown);
        Tasks.Advance(10);
        CHECK(Canvas.RenderFrame(Tasks));
        Tasks.Wait();
        Canvas.Shutdown();
    }
    {
        TRenderFramework<ERenderProfile::GPUDriven> Driven;
        FRenderFrameworkDesc Desc{};
        Desc.DebugName     = "GPUDrivenOffscreen";
        Desc.InitialExtent = { 32u, 32u };
        CHECK(Driven.Initialize(Pool, std::move(Desc)));
        CHECK(Driven.GetResolvedCaps().ColorFormat == ERHIFormat::R16G16B16A16_SFloat);
        CHECK(Driven.GetResolvedCaps().bReverseZ);
        Tasks.Advance(11);
        CHECK(Driven.RenderFrame(Tasks));
        Tasks.Wait();
        Driven.Shutdown();
    }
    return true;
}

struct FInlineHookCounters
{
    std::uint32_t BeforeRecordCalls = 0;
    std::uint32_t AfterRecordCalls  = 0;
    std::uint32_t AfterScheduleCalls  = 0;
    std::uint32_t ObservedPasses    = 0;
};

template <typename TBase>
struct TInlineCountingHookMixin : TBase
{
    static constexpr bool bHasInlineFrameHooks = true;

    static void OnBeforeRecordInline(FRenderFrameContext& Ctx)
    {
        auto* C = Ctx.Blackboard->Find<FInlineHookCounters>();
        if (!C) C = &Ctx.Blackboard->Emplace<FInlineHookCounters>();
        ++C->BeforeRecordCalls;
        Ctx.Blackboard->Emplace<std::uint64_t>(Ctx.FrameNumber);
    }

    static void OnAfterRecordInline(FRenderFrameContext& Ctx)
    {
        if (auto* C = Ctx.Blackboard->Find<FInlineHookCounters>())
        {
            ++C->AfterRecordCalls;
        }
    }

    static void OnAfterScheduleInline(const FRenderFrameContext& Ctx, const FRDGCompileStats& Stats) noexcept
    {
        if (auto* C = Ctx.Blackboard->Find<FInlineHookCounters>())
        {
            ++C->AfterScheduleCalls;
            C->ObservedPasses = Stats.ExecutedPassCount;
        }
    }
};

bool TestMacroAssembledPolicyAndRuntimeDeviceTiers(FTaskSystem& Tasks, const FWorkerPool& Pool)
{
    // 1. Assemble a platform-specific policy via TComposeRenderPolicy (no preset TRenderTraits needed!).
    //    Compile-time branch macro picks Mobile TBDR vs GPU-driven arch, then shadows surface/material pruning.
#if MAHO_RENDER_TARGET_MOBILE
    MAHO_COMPOSE_RENDER_POLICY(FProjectTargetPolicy,
        RenderPolicyMixins::TMobileTBDRArch,
        RenderPolicyMixins::THeadlessSurface,
        RenderPolicyMixins::TPruneMaterial,
        RenderPolicyMixins::TPruneShaderCompiler,
        TInlineCountingHookMixin);
#else
    MAHO_COMPOSE_RENDER_POLICY(FProjectTargetPolicy,
        RenderPolicyMixins::TGPUDrivenArch,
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
    SimulatedGpu.bSupportsAsyncComputeBatches = true;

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
    CHECK(LowCaps.Raw.bSupportsAsyncComputeBatches && !LowCaps.bAsyncComputeActive);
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

    FOptionalPostFxFeature Optional;
    auto* PostFx = &Optional;
    TRenderFrameworkWithPolicy<FProjectTargetPolicy> PolicyRenderer;
    CHECK(PolicyRenderer.AttachExternalFeature(PostFx));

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

    const auto HooksRanOnce = [&]
    {
        const auto* C = PolicyRenderer.GetBlackboard().Find<FInlineHookCounters>();
        return C && C->BeforeRecordCalls == 1 && C->AfterRecordCalls == 1 && C->AfterScheduleCalls == 1
            && C->ObservedPasses == PolicyRenderer.GetLastCompileStats().ExecutedPassCount;
    };
    {
        Tasks.Advance(20);
        CHECK(PolicyRenderer.RenderFrame(Tasks));
        Tasks.Wait();
        CHECK(HooksRanOnce());
        CHECK(PostFx->RecordCount == 0u);
    }

    // Dynamically enable OptionalPostFX at runtime (OCF lazy attach + record)!
    CHECK(PolicyRenderer.SetFeatureEnabled("OptionalPostFX", true));
    CHECK(PostFx->AttachCount == 1u);
    CHECK(PolicyRenderer.GetActiveFeatureCount() == 1u);
    CHECK(PolicyRenderer.IsFeatureEnabled("OptionalPostFX"));

    {
        Tasks.Advance(21);
        CHECK(PolicyRenderer.RenderFrame(Tasks));
        Tasks.Wait();
        CHECK(HooksRanOnce());
        CHECK(PostFx->RecordCount == 1u);
        CHECK(PostFx->bSawInlineBlackboard);
    }

    // Dynamically disable OptionalPostFX -> stops recording cleanly, still detaches once on Shutdown!
    CHECK(PolicyRenderer.SetFeatureEnabled("OptionalPostFX", false));
    CHECK(PolicyRenderer.GetActiveFeatureCount() == 0u);
    {
        Tasks.Advance(22);
        CHECK(PolicyRenderer.RenderFrame(Tasks));
        Tasks.Wait();
        CHECK(HooksRanOnce());
        CHECK(PostFx->RecordCount == 1u);
    }

    PolicyRenderer.Shutdown();
    CHECK(PostFx->DetachCount == 1u);
    return true;
}

bool TestAsyncPackets(FTaskSystem& Tasks, const FWorkerPool& Pool)
{
    constexpr unsigned Count = 96;
    const auto Slots = Tasks.FramesInFlight();
    CHECK(Slots >= 2);
    FProjectRenderPacket Packet{};
    std::vector<std::string> Log;
    FPacketClearFeature Clear(Log);
    TGameplayFramework<ESpaceDimType::Space2D> Gameplay;
    auto* Extract = Gameplay.AddFeature<FGameplayExtractFeature>();
    CHECK(Extract && Gameplay.Initialize({ "AsyncPackets" }));
    const auto Palette = Gameplay.GetRegistry().CreateEntity(FColorStateComp{ 0, .75f, .50f });
    CHECK(Palette.IsValid());
    struct FDrainOnExit
    {
        FTaskSystem& Tasks;
        ~FDrainOnExit() { Tasks.Wait(); } // Includes producers orphaned by a failed setup.
    } Drain{ Tasks };
    TRenderFramework<EMyRenderProfile::StylizedToon> Renderer;
    CHECK(Renderer.AttachExternalFeature(&Clear));
    FRenderFrameworkDesc Desc{};
    Desc.InitialExtent = { 32u, 32u };
    Desc.FramesInFlight = Slots;
    CHECK(Renderer.Initialize(Pool, std::move(Desc)));
    CHECK(Renderer.GetRDG() && Renderer.GetRDG()->GetSlotCount() == Slots);

    // Finish the initial material uploads in every render slot.
    const auto Warmup = Tasks.Frame() + 1;
    CHECK(Tasks.Advance(Warmup).Frame == Warmup);
    auto* Material = Renderer.GetMaterial();
    CHECK(Material && Material->IsGpuReady());
    for (std::size_t I = 0; I < Slots; ++I)
    {
        CHECK(Renderer.RenderFrame(Tasks));
        CHECK(!Material->HasDirtyParameters(Clear.LastSlot));
    }
    CHECK(Renderer.WaitForSubmissions() && Clear.Consumed == Slots);

    // One scratch packet serves all frames while earlier render slots can still be recording.
    std::vector<std::uint64_t> OutputFrames(Renderer.GetRDG()->GetSlotCount());
    std::uint64_t Frame = Warmup;
    static_assert(!std::is_move_constructible_v<std::remove_reference_t<decltype(FRenderFrameContext::Builder)>>);
    static_assert(!std::is_convertible_v<decltype(FRenderFrameContext::Pipelines), IRDGService&>);
    FRDGExecution Latest;
    auto Schedule = [&]() -> bool
    {
        Tasks.Advance(++Frame);
        Packet.Frame = UINT64_MAX;
        auto* Color = Gameplay.GetRegistry().GetComponent<FColorStateComp>(Palette);
        CHECK(Color);
        const float ExpectedRed = static_cast<float>(Frame % 256) / 255.f;
        Color->R = ExpectedRed;
        FGameplayFrameParams Gp{};
        Gp.FrameNumber = Frame;
        Gp.DeltaTime = 1.0 / 60.0;
        Gp.Tasks = &Tasks;
        Gp.UserFrameData = &Packet;
        Gp.bWaitTasksAtFrameEnd = false;
        CHECK(Gameplay.Tick(Gp) == EGameplayTickResult::Success);
        CHECK(Extract->Producer.IsValid());
        Tasks.Wait(Extract->Producer);
        CHECK(Packet.Frame == Frame && Packet.ClearR == ExpectedRed);
        FRenderFrameParams Rp{};
        Rp.UserFrameData = &Packet;
        Latest = Renderer.RenderFrame(Tasks, Rp);
        CHECK(Latest);
        Packet = { 1.f, 0.f, 1.f, UINT64_MAX };
        CHECK(Clear.LastFrame == Frame && Clear.LastSlot < OutputFrames.size());
        OutputFrames[Clear.LastSlot] = Frame;
        return true;
    };

    const auto Start = std::chrono::steady_clock::now();
    for (unsigned I = 0; I < Count; ++I) CHECK(Schedule());
    CHECK(Renderer.WaitForSubmissions());
    CHECK(Latest.GetStatus() == ERDGSubmitStatus::Accepted);
    CHECK(Clear.Consumed == Slots + Count && Clear.StalePackets == 0 && Clear.LastPacket.expired());
    CHECK(WaitForTestDevice());
    const auto Ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - Start);
    std::printf("Frozen packets, %u frames, %zu slots, %.3f ms including final GPU drain\n",
                Count, Slots, Ms.count());
    for (std::size_t Slot = 0; Slot < OutputFrames.size(); ++Slot)
    {
        std::uint32_t W = 0, H = 0;
        std::vector<std::byte> Pixels;
        CHECK(Renderer.GetRDG()->ReadbackRenderTarget("ToonOutRT", Slot, W, H, Pixels));
        CHECK(W == 32 && H == 32 && Pixels.size() >= 4);
        CHECK(OutputFrames[Slot] && std::abs(std::to_integer<int>(Pixels[0]) - static_cast<int>(OutputFrames[Slot] % 256)) <= 1);
    }

    // Report an old failure once even after enough successful frames to reuse its slot.
    Clear.bFailRecording = true;
    CHECK(Schedule());
    const auto Failure = Latest;
    const auto FailedPacket = Clear.LastPacket;
    Clear.bFailRecording = false;
    for (std::size_t I = 0; I < Slots; ++I) CHECK(Schedule());
    CHECK(!Renderer.WaitForSubmissions());
    CHECK(FailedPacket.expired() && Failure.GetStatus() == ERDGSubmitStatus::Failed);
    CHECK(!Renderer.GetLastError().empty());
    CHECK(Latest.GetStatus() == ERDGSubmitStatus::Accepted);
    CHECK(Renderer.WaitForSubmissions());

    // No explicit join here. The framework must retire recordings before releasing feature storage.
    CHECK(Schedule());
    CHECK(Renderer.DetachExternalFeature(&Clear));
    CHECK(Clear.bReleasedBeforeDetach);
    CHECK(Clear.StalePackets == 0);
    CHECK(Renderer.GetRHI()->GetCounters().ValidationErrors == 0);
    CHECK(Renderer.AttachExternalFeature(&Clear));
    Clear.bReleasedBeforeDetach = false;
    CHECK(Schedule());
    Renderer.Shutdown();
    CHECK(Clear.bReleasedBeforeDetach && Renderer.GetLastError().empty());
    return true;
}

// Deliberately request async compute without consulting Frame.Caps. The frame policy must
// constrain flags supplied in AddPass and flags added by the pass setup callback alike.
class FQueuePolicyFeature final : public IRenderFeature
{
public:
    std::string_view GetName() const noexcept override { return "QueuePolicy"; }

    bool OnAttach(const FRenderContext& Ctx) override
    {
        Desc.SizeBytes = 3 * sizeof(std::uint32_t);
        Desc.Usage = ERHIBufferUsage::TransferSrc | ERHIBufferUsage::TransferDst;
        Output = Ctx.RHI->CreateBuffer(Desc);
        return Output.IsValid();
    }

    void OnDetach(const FRenderContext& Ctx) noexcept override { Ctx.RHI->DestroyBuffer(Output); }

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        if (!Record(Ctx.Builder)) { Ctx.RequestAbort(); }
    }

    bool Record(FRDGGraphView& Builder) const
    {
        const auto Buffer = Builder.ImportExternalBuffer("PolicyOutput", Output, Desc, ERHIBufferState::Undefined);
        CHECK(Buffer.IsValid());
        constexpr const char* Names[] = {"InitialFlags", "SetupFlags", "Graphics"};
        for (std::uint32_t I = 0; I < 3; ++I)
        {
            const auto Flags = I == 0 ? ERDGPassFlags::AsyncCompute : ERDGPassFlags::None;
            CHECK(Builder.AddPass(Names[I], [Buffer, I](IRDGPassBuilder& Pass) -> FRDGExecuteFn
            {
                if (I == 1) { Pass.SetFlags(ERDGPassFlags::AsyncCompute); }
                if (!Pass.WriteBuffer(Buffer, ERHIBufferState::TransferDst)) { return {}; }
                return [Buffer, I](const FRDGPassContext& Exec)
                {
                    Exec.CommandList.FillBuffer(Exec.GetRHIBuffer(Buffer), I * sizeof(std::uint32_t),
                        sizeof(std::uint32_t), static_cast<std::uint32_t>(Exec.GraphId) + I);
                };
            }, Flags | ERDGPassFlags::NeverCull));
        }
        return true;
    }

    FRHIBufferDesc Desc{};
    FRHIBufferHandle Output{};
};

bool TestFrameQueuePolicy(FTaskSystem& Tasks, const FWorkerPool& Pool)
{
    for (bool PreferAsync : {false, true})
    for (bool Timed : {false, true})
    {
        TRenderFramework<ERenderProfile::HeadlessCompute> Renderer;
        auto* Feature = Renderer.AddFeature<FQueuePolicyFeature>();
        CHECK(Feature);
        FRenderFrameworkDesc Desc{};
        Desc.FramesInFlight = 1;
        Desc.DeviceProfile.bPreferAsyncCompute = PreferAsync;
        Desc.DeviceProfile.bUseGpuTimings = Timed;
        CHECK(Renderer.Initialize(Pool, std::move(Desc)));
        auto Device = GetRHI();
        auto* Rdg = Renderer.GetRDG();
        CHECK(Device && Rdg && Rdg->GetSlotCount() == 1);
        const bool Supported = Device->GetCapabilities().bSupportsAsyncComputeBatches;
        CHECK(Renderer.GetResolvedCaps().bAsyncComputeActive == (PreferAsync && Supported));

        // Keep a declaration alive while the framework reuses its only physical slot twice.
        // Graph IDs reflect declaration order, GPU timing sources reflect execution order.
        FRDGBuilder Deferred(*Rdg, { ERDGQueuePolicy::GraphicsOnly, true });
        CHECK(Deferred && Deferred.GetSlot() == 0 && Feature->Record(Deferred.View()));
        const auto DeferredId = Deferred.GetGraphId();
        const auto AppFrame = Tasks.Frame() + 1;
        CHECK(Tasks.Advance(AppFrame).Frame == AppFrame);
        enum class EPath { Framework, GraphicsOnly, Default };
        const auto Capacity = Device->GetMaxGpuIntervalsPerSlot();
        std::uint64_t PreviousGraphId = 0;
        std::uint32_t PreviousCount = 0;
        bool PreviousAsync = false;
        for (auto Path : {EPath::Framework, EPath::Framework, EPath::GraphicsOnly, EPath::Default,
                EPath::Framework, EPath::Default})
        {
            if (Path == EPath::Framework)
            {
                CHECK(Renderer.RenderFrame(Tasks));
            }
            else
            {
                auto Graph = Path == EPath::Default ? FRDGBuilder(*Rdg) : std::move(Deferred);
                CHECK(Graph && (Path != EPath::Default || Feature->Record(Graph.View())));
                const auto Id = Graph.GetGraphId();
                const auto Execution = Graph.Execute(Tasks);
                CHECK(Execution && Execution.Task.IsValid() && Execution.GraphId == Id && Execution.Slot == 0);
            }
            CHECK(Renderer.WaitForSubmissions() && WaitForTestDevice());
            FRDGGraphInspectSnapshot Snapshot;
            CHECK(Rdg->GetLastCompiledGraphSnapshot(Snapshot));
            CHECK(Tasks.Frame() == AppFrame && Snapshot.Slot == 0);
            if (Path == EPath::GraphicsOnly)
            {
                CHECK(Snapshot.GraphId == DeferredId && DeferredId < PreviousGraphId);
            }
            else
            {
                CHECK(Snapshot.GraphId > PreviousGraphId && Snapshot.GraphId > DeferredId);
            }
            CHECK(Snapshot.Passes.size() == 3 && Snapshot.Stats.ExecutedPassCount == 3);
            const bool Async = Supported && (Path == EPath::Default || (Path == EPath::Framework && PreferAsync));
            CHECK(Snapshot.Stats.AsyncComputePassCount == (Async ? 2u : 0u));
            CHECK(Snapshot.Stats.SubmitBatchCount == (Async ? 2u : 1u));
            const bool Collect = Path != EPath::Framework || Timed;
            const auto Count = Collect ? (std::min)(Capacity, Async ? 1u : 3u) : 0u;
            CHECK(Snapshot.Stats.TimedPassCount == Count);
            std::vector<FRDGPassGpuTiming> Results;
            const auto Expected = Collect ? PreviousCount : 0u;
            CHECK(Rdg->GetLastGraphGpuTimings(Results) == (Expected != 0));
            CHECK(Results.size() == Expected);
            if (Expected)
            {
                CHECK(Results.front().GraphId == PreviousGraphId);
                CHECK(Results.front().PassName == (PreviousAsync ? "Graphics" : "InitialFlags"));
                CHECK(Results.front().DurationMs >= 0.0);
            }
            if (!Collect) CHECK(Renderer.GetLastGpuTimings().empty());
            PreviousGraphId = Snapshot.GraphId;
            PreviousCount = Count;
            PreviousAsync = Async;
            std::array<std::uint32_t, 3> Values{};
            CHECK(Device->ReadbackBuffer(Feature->Output, std::as_writable_bytes(std::span(Values))));
            for (std::size_t I = 0; I < Values.size(); ++I)
            {
                const auto& Pass = Snapshot.Passes[I];
                CHECK(HasFlag(Pass.Flags, ERDGPassFlags::AsyncCompute) == (I < 2));
                CHECK(Pass.Queue == (I < 2 && Async ? ERHIQueueType::AsyncCompute : ERHIQueueType::Graphics));
                CHECK(Values[I] == static_cast<std::uint32_t>(Snapshot.GraphId + I));
            }
            CHECK(Device->GetCounters().ValidationErrors == 0);
        }
        std::printf("Frame policy supported=%d preferred=%d timed=%d capacity=%u\n",
            int(Supported), int(PreferAsync), int(Timed), Capacity);
    }
    return true;
}

class FRenderFrameworkTestApp final : public Maho::FEngineBase
{
protected:
    int OnRun() override
    {
        if (!TestPureCapabilityNegotiation()) { return 1; }
        if (!TestHeadlessGPUDrivenProfile()) { return 1; }
        if (!TestRequiredFeatureRollbackAndRecovery(WorkerPool())) { return 1; }
        if (!TestSymmetricGameplayAndRenderFrameworks(TaskSystem(), WorkerPool())) { return 1; }
        if (!TestBuiltinPresetsHeadlessBringup(TaskSystem(), WorkerPool())) { return 1; }
        if (!TestMacroAssembledPolicyAndRuntimeDeviceTiers(TaskSystem(), WorkerPool())) { return 1; }
        if (!TestAsyncPackets(TaskSystem(), WorkerPool())) { return 1; }
        if (!TestFrameQueuePolicy(TaskSystem(), WorkerPool())) { return 1; }
        std::printf("MahoRenderFrameworkTests: ALL PASSED\n");
        return 0;
    }
};

} // namespace

MAHO_IMPLEMENT_ENGINE(FRenderFrameworkTestApp)
