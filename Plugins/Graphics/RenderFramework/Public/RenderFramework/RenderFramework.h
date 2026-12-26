// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Pure-mechanism, stage-free Graphics Render Framework scaffold (`TRenderFramework<Profile, TTraits>`).
///
/// Architectural Model (symmetric to `TGameplayFramework<Dim, GameType, TTraits>`):
///   - Zero built-in shaders, zero fixed `ERenderStage` enum, zero hard-coded scene/mesh/camera models.
///   - Compile-time pruning via `TRenderTraits<Profile>` aligns 1:1 with `maho_link_plugins(...)` (R1-12):
///     Unselected mechanisms (`WindowSurface`, `Material`, `ShaderCompiler`) are never acquired or linked.
///   - Runtime hardware capability negotiation (`ResolveRenderCaps<TTraits>`):
///     `bRequire*` gates fail fast in `Initialize()` with complete lease rollback; `bPrefer*` preferences
///     automatically intersect with `IRHI::GetCapabilities()` into read-only `FResolvedRenderCaps`.
///   - Sole pluggable extension point: `IRenderFeature` (`AddFeature<T>` / `AttachExternalFeature`),
///     exchanging RDG handles and typed per-frame data via `FRenderBlackboard`, while `FRDGBuilder`
///     handles all DAG compilation, barriers, VMA transient aliasing, and dead-pass culling.
///   - Strict reverse-order teardown (R0-3 / R1-9 / R1-10):
///     `Shutdown()` drains CPU submissions and waits GPU idle (if initialized) -> detaches features in reverse attach order
///     -> `Material->Shutdown()` & lease reset -> `RDG->Shutdown()` & lease reset
///     -> `RHI->ShutdownDevice()` & lease reset -> `ShaderCompiler` lease reset.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Material/IMaterial.h>
#include <RDG/IRDG.h>
#include <RHI/IRHI.h>
#include <RenderFramework/IRenderFeature.h>
#include <RenderFramework/RenderBlackboard.h>
#include <RenderFramework/RenderTraits.h>
#include <Runtime/Async/TaskSystem.h>
#include <Runtime/Async/WorkerPool.h>
#include <ShaderCompiler/IShaderCompiler.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief Runtime creation parameters passed to `TRenderFramework::Initialize`.
struct FRenderFrameworkDesc
{
    std::string            DebugName        = "Renderer";
    /// @brief Frame ring depth (`0` = use `DeviceProfile.FramesInFlight` or `TTraits::DefaultFramesInFlight`).
    std::size_t            FramesInFlight   = 0;
    /// @brief Initial target extent for off-screen / headless rendering (overridden by swapchain when windowed).
    FRHIExtent2D           InitialExtent    = { 1280u, 720u };
    /// @brief Optional window presentation surface lease (used ONLY when `TTraits::bUseWindowSurface == true`).
    HAL::FWindowSurface    Surface{};
    /// @brief Material uses the RDG slot ring. A nonzero explicit depth must match the device.
    FMaterialServiceConfig MaterialConfig{};
    /// @brief Optional runtime device-tier / quality profile (VCLib Vertical / OCF analogue).
    ///        Unset fields automatically inherit from the compile-time `TPolicy` (zero-config R1-3).
    FRenderDeviceProfile   DeviceProfile{};
    /// @brief If true, skips `IRHI::Initialize` / `IRHI::ShutdownDevice` when caller already manages a shared device.
    bool                   bBorrowInitializedRHI = false;
};

/// @brief Per-frame inputs passed to `TRenderFramework::RenderFrame`.
struct FRenderFrameParams
{
    /// @brief Target extent for this frame (`{0, 0}` = use live swapchain extent or current extent).
    FRHIExtent2D TargetExtent{};
    /// @brief Borrowed project packet. A stable packet per Tasks.Slot() may be shared by
    ///        multiple graphs. Each graph chooses its own render slot independent of Tasks.Slot().
    ///        If a task produces it, declare PB.ReadCpu(*Packet) during pass setup and
    ///        dereference the read handle only in the recording callback. Recycle after
    ///        that slot retires or all producers and recording tasks have completed.
    const void*  UserFrameData          = nullptr;
    /// @brief Pump material compilation before recording and upload dirty parameters when the slot is ready.
    bool         bPumpMaterial          = true;
};

/// @brief Composable, stage-free Graphics Render Framework template specialized by `<Profile, TTraits>`.
template <auto Profile, typename TTraits = TRenderTraits<Profile>>
class TRenderFramework
{
public:
    using FTraits = TTraits;

    TRenderFramework() = default;
    ~TRenderFramework() { Shutdown(); }

    TRenderFramework(const TRenderFramework&) = delete;
    TRenderFramework& operator=(const TRenderFramework&) = delete;

    /// @brief Registers an owned `IRenderFeature` constructed in-place.
    ///        Can be called before `Initialize()` (attached during `Initialize()`) or after `Initialize()`
    ///        (checked for compatibility & attached immediately; returns `nullptr` if required & incompatible
    ///        or if `OnAttach()` fails).
    template <typename TFeature, typename... TArgs>
        requires std::derived_from<TFeature, IRenderFeature>
    TFeature* AddFeature(TArgs&&... Args)
    {
        auto Owned = std::make_unique<TFeature>(std::forward<TArgs>(Args)...);
        TFeature* Raw = Owned.get();
        if (!AttachFeatureInternal(Raw, std::move(Owned)))
        {
            return nullptr;
        }
        return Raw;
    }

    /// @brief Attaches a non-owning external `IRenderFeature*`. Caller retains ownership and must keep
    ///        the object alive until `DetachExternalFeature()` or `Shutdown()`.
    bool AttachExternalFeature(IRenderFeature* Feature)
    {
        if (Feature == nullptr) { return false; }
        for (const FFeatureEntry& Entry : Features)
        {
            if (Entry.Feature == Feature) { return false; }
        }
        return AttachFeatureInternal(Feature, nullptr);
    }

    /// @brief Detaches a previously attached external feature immediately (invokes `OnDetach()` if attached).
    bool DetachExternalFeature(IRenderFeature* Feature) noexcept
    {
        if (Feature == nullptr) { return false; }
        for (auto It = Features.begin(); It != Features.end(); ++It)
        {
            if (It->Feature == Feature && !It->Owned)
            {
                if (It->bAttached)
                {
                    if (RhiLease && RhiLease->IsInitialized())
                    {
                        if (RdgLease && !RdgLease->WaitForSubmissions()) { bAsyncFailure = true; }
                        if (!RhiLease->WaitIdle()) { bAsyncFailure = true; return false; }
                    }
                    const FRenderContext Ctx = BuildContext();
                    It->Feature->OnDetach(Ctx);
                }
                Features.erase(It);
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::size_t GetFeatureCount() const noexcept { return Features.size(); }

    [[nodiscard]] std::size_t GetActiveFeatureCount() const noexcept
    {
        std::size_t Count = 0;
        for (const FFeatureEntry& Entry : Features)
        {
            if (Entry.bAttached && Entry.bEnabled) { ++Count; }
        }
        return Count;
    }

    /// @brief Runtime OCF-style toggle for an optional `IRenderFeature` by name.
    ///        Required features (`IsRequired() == true`) cannot be disabled.
    ///        Disabling an attached optional feature suppresses `OnRecord()` with zero pass cost;
    ///        re-enabling restores recording immediately (attaching lazily if it was deferred by
    ///        `DeviceProfile.DisabledOptionalFeatures` and is hardware-compatible).
    bool SetFeatureEnabled(std::string_view FeatureName, bool bEnabled)
    {
        for (FFeatureEntry& Entry : Features)
        {
            if (Entry.Feature == nullptr || Entry.Feature->GetName() != FeatureName) { continue; }
            if (!bEnabled && Entry.Feature->IsRequired())
            {
                LastError = "Cannot disable required IRenderFeature: ";
                LastError += FeatureName;
                return false;
            }
            if (Entry.bEnabled == bEnabled) { return true; }

            Entry.bEnabled = bEnabled;
            if (bInitialized && bEnabled && !Entry.bAttached)
            {
                if (!Entry.Feature->IsCompatible(ResolvedCaps))
                {
                    Entry.bCompatible = false;
                    Entry.bEnabled    = false;
                    return false;
                }
                Entry.bCompatible = true;
                const FRenderContext Ctx = BuildContext();
                if (!Entry.Feature->OnAttach(Ctx))
                {
                    Entry.bEnabled = false;
                    LastError = "IRenderFeature::OnAttach failed during lazy enable: ";
                    LastError += FeatureName;
                    return false;
                }
                Entry.bAttached = true;
            }
            return true;
        }
        return false;
    }

    [[nodiscard]] bool IsFeatureEnabled(std::string_view FeatureName) const noexcept
    {
        for (const FFeatureEntry& Entry : Features)
        {
            if (Entry.Feature != nullptr && Entry.Feature->GetName() == FeatureName)
            {
                return Entry.bEnabled && Entry.bCompatible;
            }
        }
        return false;
    }

    /// @brief Acquires ONLY services enabled by `TTraits`, negotiates `FResolvedRenderCaps`, initializes
    ///        `RHI -> RDG -> Material`, and attaches compatible `IRenderFeature`s in `GetOrder()` sequence.
    ///        On any failure, cleanly rolls back all partial state and leases, leaving `GetLastError()` set.
    bool Initialize(const FWorkerPool& Pool, FRenderFrameworkDesc&& InDesc = {},
        const FServiceRegistry& Services = GetServiceRegistry())
    {
        if (bInitialized)
        {
            LastError = "TRenderFramework is already initialized";
            return false;
        }
        LastError.clear();
        bAsyncFailure = false;
        LastCompileStats = {};
        LastGpuTimings.clear();
        DebugName              = std::move(InDesc.DebugName);
        ActiveDeviceProfile    = std::move(InDesc.DeviceProfile);
        bOwnsRHIDeviceLifetime = false;
        bOwnsRDGLifetime       = false;
        bOwnsMaterialLifetime  = false;

        // 1. Optional runtime ShaderCompiler lease (compile-time pruned when bUseShaderCompiler == false).
        if constexpr (FTraits::bUseShaderCompiler)
        {
            ShaderCompilerLease = Services.Acquire<IShaderCompiler>();
            if (!ShaderCompilerLease)
            {
                LastError = "Failed to acquire required IShaderCompiler service";
                RollbackInitialize();
                return false;
            }
        }

        // 2. Acquire and initialize IRHI.
        RdgLease = Services.Acquire<IRDGService>();
        if (!RdgLease)
        {
            LastError = "Failed to acquire IRDGService";
            RollbackInitialize();
            return false;
        }

        // A second host must not reinitialize services behind live builders.
        // Parallel pipelines share one initialized service and use separate graphs.
        if (RdgLease->IsInitialized())
        {
            LastError = "RDG already has an owner";
            TeardownServices();
            return false;
        }
        if constexpr (FTraits::bUseMaterial)
        {
            MaterialLease = Services.Acquire<IMaterialService>();
            if (!MaterialLease)
            {
                LastError = "Failed to acquire IMaterialService";
                RollbackInitialize();
                return false;
            }
            if (MaterialLease->IsInitialized())
            {
                LastError = "Material already has an owner";
                TeardownServices();
                return false;
            }
        }

        RhiLease = Services.Acquire<IRHI>();
        if (!RhiLease)
        {
            LastError = "Failed to acquire IRHI service";
            RollbackInitialize();
            return false;
        }

        if (RhiLease->IsInitialized() && !InDesc.bBorrowInitializedRHI)
        {
            LastError = "An initialized RHI must be borrowed explicitly";
            TeardownServices();
            return false;
        }
        if (!RhiLease->IsInitialized())
        {
            FRHIInitDesc RhiDesc{};
            RhiDesc.FramesInFlight = InDesc.FramesInFlight != 0 ? InDesc.FramesInFlight
                : ActiveDeviceProfile.FramesInFlight.value_or(FTraits::DefaultFramesInFlight);
            if (RhiDesc.FramesInFlight == 0)
            {
                LastError = "FramesInFlight must be nonzero";
                RollbackInitialize();
                return false;
            }
            RhiDesc.ParallelWorkerSlots = Pool.GetParallelSlotCount();
            if constexpr (FTraits::bUseWindowSurface)
            {
                RhiDesc.Surface = std::move(InDesc.Surface);
            }
            if (!RhiLease->Initialize(std::move(RhiDesc)))
            {
                LastError = "IRHI::Initialize failed";
                RollbackInitialize();
                return false;
            }
            bOwnsRHIDeviceLifetime = true;
        }

        // 3. Intersect compile-time TTraits x runtime FRenderDeviceProfile x live FRHICapabilities.
        ResolvedCaps = ResolveRenderCaps<FTraits>(
            RhiLease->GetCapabilities(), RhiLease->HasPresentationSurface(), ActiveDeviceProfile);
        if (!ResolvedCaps.bHardwareSatisfiesRequirements)
        {
            LastError = ResolvedCaps.FailureReason;
            RollbackInitialize();
            return false;
        }

        // Determine initial active extent.
        if constexpr (FTraits::bUseWindowSurface)
        {
            if (RhiLease->HasPresentationSurface())
            {
                const FRHIExtent2D SwapExtent = RhiLease->GetSwapchainExtent();
                CurrentExtent = (SwapExtent.Width > 0u && SwapExtent.Height > 0u)
                    ? SwapExtent
                    : InDesc.InitialExtent;
            }
            else
            {
                CurrentExtent = InDesc.InitialExtent;
            }
        }
        else
        {
            CurrentExtent = InDesc.InitialExtent;
        }

        // 4. Acquire and initialize IRDGService.
        if (!RdgLease->Initialize(Pool))
        {
            LastError = "IRDGService::Initialize failed";
            RollbackInitialize();
            return false;
        }
        bOwnsRDGLifetime = true;
        const std::size_t RenderSlots = RdgLease->GetSlotCount();
        if (RenderSlots == 0 || RenderSlots != RhiLease->GetFramesInFlight())
        {
            LastError = "RDG and RHI require matching nonzero slot counts";
            RollbackInitialize();
            return false;
        }

        // 5. Optional IMaterialService (compile-time pruned when bUseMaterial == false).
        if constexpr (FTraits::bUseMaterial)
        {
            if (!MaterialLease->Initialize(InDesc.MaterialConfig))
            {
                LastError = "IMaterialService::Initialize failed";
                RollbackInitialize();
                return false;
            }
            bOwnsMaterialLifetime = true;
        }

        // 6. Filter compatibility, apply OCF DeviceProfile optional-feature toggles, and attach in GetOrder() order.
        SortFeatures();
        const FRenderContext Ctx = BuildContext();
        for (FFeatureEntry& Entry : Features)
        {
            if (Entry.Feature == nullptr) { continue; }
            if (!Entry.Feature->IsCompatible(ResolvedCaps))
            {
                if (Entry.Feature->IsRequired())
                {
                    LastError = "Required IRenderFeature incompatible with resolved GPU capabilities: ";
                    LastError += Entry.Feature->GetName();
                    RollbackInitialize();
                    return false;
                }
                Entry.bCompatible = false;
                Entry.bEnabled    = false;
                Entry.bAttached   = false;
                continue;
            }
            Entry.bCompatible = true;
            if (!Entry.Feature->IsRequired() && ActiveDeviceProfile.IsFeatureDisabledByProfile(Entry.Feature->GetName()))
            {
                Entry.bEnabled  = false;
                Entry.bAttached = false;
                continue;
            }
            if (!Entry.bEnabled)
            {
                Entry.bAttached = false;
                continue;
            }
            if (!Entry.Feature->OnAttach(Ctx))
            {
                LastError = "IRenderFeature::OnAttach failed: ";
                LastError += Entry.Feature->GetName();
                RollbackInitialize();
                return false;
            }
            Entry.bAttached = true;
        }

        bInitialized = true;
        return true;
    }

    /// @brief Driver-thread checkpoint for all CPU recording and submission jobs since
    ///        the last checkpoint, including retired slots. Does not wait for GPU idle
    ///        or unrelated gameplay work. RenderFrame() reports scheduling only.
    [[nodiscard]] bool WaitForSubmissions() noexcept
    {
        if (!bInitialized || !RdgLease) { return false; }
        bAsyncFailure = !RdgLease->WaitForSubmissions();
        return !bAsyncFailure;
    }

    /// @brief Strict reverse-order teardown: drain CPU submissions -> wait GPU idle -> reverse `OnDetach()` -> shutdown Material
    ///        -> shutdown RDG -> shutdown RHI -> release all `TServiceLease`s.
    void Shutdown() noexcept
    {
        if (RdgLease && !RdgLease->WaitForSubmissions()) { bAsyncFailure = true; }
        if (RhiLease && RhiLease->IsInitialized())
        {
            if (!RhiLease->WaitIdle()) { bAsyncFailure = true; }
        }

        // 1. Detach all attached features in exact reverse order while Material / RDG / RHI are still live.
        const FRenderContext Ctx = BuildContext();
        for (auto It = Features.rbegin(); It != Features.rend(); ++It)
        {
            if (It->bAttached && It->Feature != nullptr)
            {
                It->Feature->OnDetach(Ctx);
                It->bAttached = false;
            }
        }
        Features.clear();
        Blackboard.Clear();

        // 2. Tear down graphics services in exact reverse dependency order.
        TeardownServices();
        bInitialized = false;
    }

    [[nodiscard]] bool IsInitialized() const noexcept { return bInitialized; }

    /// @brief Explicitly notifies resize (updates swapchain if windowed and triggers `OnResize` on active features).
    bool NotifyResize(FRHIExtent2D NewExtent)
    {
        if (!bInitialized) { return false; }
        if (NewExtent == CurrentExtent) { return true; }
        if (!WaitForSubmissions() || !RhiLease->WaitIdle()) { bAsyncFailure = true; return false; }

        if constexpr (FTraits::bUseWindowSurface)
        {
            if (RhiLease && RhiLease->HasPresentationSurface())
            {
                if (!RhiLease->Resize(NewExtent.Width, NewExtent.Height))
                {
                    LastError = "IRHI::Resize failed";
                    return false;
                }
            }
        }

        CurrentExtent = NewExtent;
        DispatchResize(NewExtent);
        return true;
    }

    /// @brief Record one graph on the application's already advanced task system.
    ///        Repeated calls in one task frame open independent graphs and rotate render slots.
    ///        1. Detects target/swapchain extent change and dispatches `OnResize`.
    ///        2. Opens a graph and optionally pumps material compilations.
    ///        3. Clears `FRenderBlackboard`, invokes active `IRenderFeature::OnRecord`
    ///           in deterministic `GetOrder()` sequence.
    ///        4. Schedules dirty material writes and executes the graph on Tasks unless recording failed.
    ///        5. Caches `FRDGCompileStats` and (if `bUseGpuTimings`) GPU pass timings.
    bool RenderFrame(FTaskSystem& Tasks, const FRenderFrameParams& Params = {})
    {
        if (!bInitialized || !RdgLease || !RhiLease)
        {
            LastError = "TRenderFramework::RenderFrame called while uninitialized";
            return false;
        }
        if (Tasks.Frame() == 0)
        {
            LastError = "RenderFrame requires an advanced task frame";
            return false;
        }

        // 1. Resolve active frame extent & dispatch resize callbacks when changed.
        FRHIExtent2D EffectiveExtent = Params.TargetExtent;
        if (EffectiveExtent.Width == 0u || EffectiveExtent.Height == 0u)
        {
            if constexpr (FTraits::bUseWindowSurface)
            {
                if (RhiLease->HasPresentationSurface())
                {
                    EffectiveExtent = RhiLease->GetSwapchainExtent();
                }
            }
            if (EffectiveExtent.Width == 0u || EffectiveExtent.Height == 0u)
            {
                EffectiveExtent = CurrentExtent;
            }
        }

        if (EffectiveExtent != CurrentExtent && EffectiveExtent.Width > 0u && EffectiveExtent.Height > 0u)
        {
            if (!WaitForSubmissions() || !RhiLease->WaitIdle()) { bAsyncFailure = true; return false; }
            CurrentExtent = EffectiveExtent;
            DispatchResize(EffectiveExtent);
        }

        // 2. Declaration selects a logical slot. Earlier recordings may still be using its resources.
        const auto QueuePolicy = ResolvedCaps.bAsyncComputeActive
            ? ERDGQueuePolicy::AllowAsyncCompute : ERDGQueuePolicy::GraphicsOnly;
        FRDGBuilder Graph(*RdgLease, { QueuePolicy, ResolvedCaps.bUseGpuTimingsActive });
        if (!Graph)
        {
            LastError = "Failed to open render graph";
            return false;
        }
        if constexpr (FTraits::bUseMaterial)
        {
            if (MaterialLease && Params.bPumpMaterial) MaterialLease->PumpAsyncCompilations();
        }

        // 3. Record all active features into the unified DAG.
        //    Compile-time policy inline hooks (`bHasInlineFrameHooks == true`) compile directly into
        //    the hot frame orchestration loop with zero virtual dispatch.
        Blackboard.Clear();
        bool bAbortRequested = false;

        FRenderFrameContext FrameCtx{ Graph };
        FrameCtx.RHI            = LeasePtr(RhiLease);
        FrameCtx.RDG            = LeasePtr(RdgLease);
        FrameCtx.Material       = GetMaterial();
        FrameCtx.ShaderCompiler = GetShaderCompiler();
        FrameCtx.Blackboard    = &Blackboard;
        FrameCtx.Caps          = &ResolvedCaps;
        FrameCtx.TargetExtent  = CurrentExtent;
        FrameCtx.FrameNumber   = Tasks.Frame();
        FrameCtx.UserFrameData = Params.UserFrameData;
        FrameCtx.bRequestAbort = &bAbortRequested;

        if constexpr (Detail::THasPolicyInlineHooks<FTraits>::value)
        {
            if constexpr (requires { FTraits::OnBeforeRecordInline(FrameCtx); })
            {
                FTraits::OnBeforeRecordInline(FrameCtx);
                if (bAbortRequested || Graph.HasBuildError())
                {
                    Graph.Abort();
                    LastError = bAbortRequested
                        ? "Frame aborted by inline render policy hook"
                        : "FRDGBuilder reported a build error during inline policy pre-record";
                    return false;
                }
            }
        }

        for (const FFeatureEntry& Entry : Features)
        {
            if (!Entry.bAttached || !Entry.bEnabled || Entry.Feature == nullptr) { continue; }
            Entry.Feature->OnRecord(FrameCtx);
            if (bAbortRequested || Graph.HasBuildError())
            {
                Graph.Abort();
                LastError = bAbortRequested
                    ? "Frame aborted by IRenderFeature"
                    : "FRDGBuilder reported a build error during feature recording";
                return false;
            }
        }

        if constexpr (Detail::THasPolicyInlineHooks<FTraits>::value)
        {
            if constexpr (requires { FTraits::OnAfterRecordInline(FrameCtx); })
            {
                FTraits::OnAfterRecordInline(FrameCtx);
                if (bAbortRequested || Graph.HasBuildError())
                {
                    Graph.Abort();
                    LastError = bAbortRequested
                        ? "Frame aborted by inline render policy post-record hook"
                        : "FRDGBuilder reported a build error during inline policy post-record";
                    return false;
                }
            }
        }

        // 4. Include parameter edits made by features. Never write a persistent buffer
        // while an earlier graph is still recording commands against its slot.
        if constexpr (FTraits::bUseMaterial)
        {
            const auto Slot = Graph.GetSlot();
            if (auto* Material = GetMaterial(); Params.bPumpMaterial && Material && Material->HasDirtyParameters(Slot))
            {
                if (!Graph.OnSlotReady([Material, Slot]
                    {
                        return Material->TryFlushDirtyParameters(Slot) == EMaterialFlushResult::Ready;
                    }))
                {
                    LastError = "Failed to schedule material uploads";
                    return false;
                }
            }
        }
        if (!Graph.Execute(Tasks))
        {
            LastError = "FRDGBuilder::Execute failed";
            return false;
        }

        LastCompileStats = RdgLease->GetLastCompileStats();
        if (ResolvedCaps.bUseGpuTimingsActive)
        {
            (void)RdgLease->GetLastGraphGpuTimings(LastGpuTimings);
        }

        if constexpr (Detail::THasPolicyInlineHooks<FTraits>::value)
        {
            if constexpr (requires { FTraits::OnAfterSubmitInline(FrameCtx, LastCompileStats); })
            {
                FTraits::OnAfterSubmitInline(FrameCtx, LastCompileStats);
            }
        }
        return true;
    }

    // ── Direct Typed Accessors ────────────────────────────────────────────────────────────────────

    [[nodiscard]] IRHI* GetRHI() noexcept { return LeasePtr(RhiLease); }
    [[nodiscard]] const IRHI* GetRHI() const noexcept { return LeasePtr(RhiLease); }

    [[nodiscard]] IRDGService* GetRDG() noexcept { return LeasePtr(RdgLease); }
    [[nodiscard]] const IRDGService* GetRDG() const noexcept { return LeasePtr(RdgLease); }

    [[nodiscard]] IMaterialService* GetMaterial() noexcept
    {
        if constexpr (FTraits::bUseMaterial) { return LeasePtr(MaterialLease); }
        else { return nullptr; }
    }
    [[nodiscard]] const IMaterialService* GetMaterial() const noexcept
    {
        if constexpr (FTraits::bUseMaterial) { return LeasePtr(MaterialLease); }
        else { return nullptr; }
    }

    [[nodiscard]] IShaderCompiler* GetShaderCompiler() noexcept
    {
        if constexpr (FTraits::bUseShaderCompiler) { return LeasePtr(ShaderCompilerLease); }
        else { return nullptr; }
    }
    [[nodiscard]] const IShaderCompiler* GetShaderCompiler() const noexcept
    {
        if constexpr (FTraits::bUseShaderCompiler) { return LeasePtr(ShaderCompilerLease); }
        else { return nullptr; }
    }

    [[nodiscard]] const FResolvedRenderCaps&            GetResolvedCaps() const noexcept { return ResolvedCaps; }
    [[nodiscard]] const FRenderDeviceProfile&           GetDeviceProfile() const noexcept { return ActiveDeviceProfile; }
    [[nodiscard]] FRHIExtent2D                          GetCurrentExtent() const noexcept { return CurrentExtent; }
    [[nodiscard]] const FRDGCompileStats&               GetLastCompileStats() const noexcept { return LastCompileStats; }
    [[nodiscard]] const std::vector<FRDGPassGpuTiming>& GetLastGpuTimings() const noexcept { return LastGpuTimings; }
    [[nodiscard]] const FRenderBlackboard&              GetBlackboard() const noexcept { return Blackboard; }
    [[nodiscard]] std::string_view GetLastError() const noexcept
    {
        if (bAsyncFailure) { return "RDG submission or GPU synchronization failed"; }
        return LastError;
    }
    [[nodiscard]] std::string_view                      GetDebugName() const noexcept { return DebugName; }

private:
    template <typename T>
    [[nodiscard]] static T* LeasePtr(const TServiceLease<T>& Lease) noexcept
    {
        return Lease ? Lease.operator->() : nullptr;
    }

    struct FFeatureEntry
    {
        IRenderFeature*                 Feature         = nullptr;
        std::unique_ptr<IRenderFeature> Owned;
        std::uint64_t                   RegistrationSeq = 0;
        bool                            bCompatible     = true;
        bool                            bEnabled        = true;
        bool                            bAttached       = false;
    };

    bool AttachFeatureInternal(IRenderFeature* Raw, std::unique_ptr<IRenderFeature> Owned)
    {
        FFeatureEntry Entry{};
        Entry.Feature         = Raw;
        Entry.Owned           = std::move(Owned);
        Entry.RegistrationSeq = NextFeatureSeq++;
        Entry.bCompatible     = true;
        Entry.bEnabled        = true;
        Entry.bAttached       = false;

        if (bInitialized)
        {
            if (!Entry.Feature->IsCompatible(ResolvedCaps))
            {
                Entry.bCompatible = false;
                Entry.bEnabled    = false;
                if (Entry.Feature->IsRequired())
                {
                    LastError = "Required IRenderFeature incompatible with resolved GPU capabilities: ";
                    LastError += Entry.Feature->GetName();
                    return false;
                }
                Features.push_back(std::move(Entry));
                SortFeatures();
                return true;
            }

            if (!Entry.Feature->IsRequired() && ActiveDeviceProfile.IsFeatureDisabledByProfile(Entry.Feature->GetName()))
            {
                Entry.bEnabled  = false;
                Entry.bAttached = false;
                Features.push_back(std::move(Entry));
                SortFeatures();
                return true;
            }

            const FRenderContext Ctx = BuildContext();
            if (!Entry.Feature->OnAttach(Ctx))
            {
                LastError = "IRenderFeature::OnAttach failed: ";
                LastError += Entry.Feature->GetName();
                return false;
            }
            Entry.bAttached = true;
        }

        Features.push_back(std::move(Entry));
        SortFeatures();
        return true;
    }

    void SortFeatures() noexcept
    {
        std::stable_sort(Features.begin(), Features.end(),
            [](const FFeatureEntry& A, const FFeatureEntry& B) noexcept
            {
                const std::int32_t OrderA = (A.Feature != nullptr) ? A.Feature->GetOrder() : 0;
                const std::int32_t OrderB = (B.Feature != nullptr) ? B.Feature->GetOrder() : 0;
                if (OrderA != OrderB) { return OrderA < OrderB; }
                return A.RegistrationSeq < B.RegistrationSeq;
            });
    }

    void DispatchResize(FRHIExtent2D NewExtent)
    {
        const FRenderContext Ctx = BuildContext();
        for (const FFeatureEntry& Entry : Features)
        {
            if (Entry.bAttached && Entry.Feature != nullptr)
            {
                Entry.Feature->OnResize(Ctx, NewExtent);
            }
        }
    }

    /// @brief Rolls back partial `Initialize()` state while preserving `LastError` for diagnostics.
    void RollbackInitialize() noexcept
    {
        if (RhiLease && RhiLease->IsInitialized())
        {
            if (!RhiLease->WaitIdle()) { bAsyncFailure = true; }
        }
        const FRenderContext Ctx = BuildContext();
        for (auto It = Features.rbegin(); It != Features.rend(); ++It)
        {
            if (It->bAttached && It->Feature != nullptr)
            {
                It->Feature->OnDetach(Ctx);
                It->bAttached = false;
            }
        }
        Blackboard.Clear();
        TeardownServices();
        bInitialized = false;
    }

    void TeardownServices() noexcept
    {
        if constexpr (FTraits::bUseMaterial)
        {
            if (bOwnsMaterialLifetime && MaterialLease && MaterialLease->IsInitialized())
            {
                MaterialLease->Shutdown();
            }
            bOwnsMaterialLifetime = false;
            MaterialLease.Reset();
        }

        if (bOwnsRDGLifetime && RdgLease && RdgLease->IsInitialized())
        {
            RdgLease->Shutdown();
        }
        bOwnsRDGLifetime = false;
        RdgLease.Reset();

        if (bOwnsRHIDeviceLifetime && RhiLease && RhiLease->IsInitialized())
        {
            RhiLease->ShutdownDevice();
        }
        bOwnsRHIDeviceLifetime = false;
        RhiLease.Reset();

        if constexpr (FTraits::bUseShaderCompiler)
        {
            ShaderCompilerLease.Reset();
        }
    }

    [[nodiscard]] FRenderContext BuildContext() const noexcept
    {
        FRenderContext Ctx{};
        Ctx.RHI            = LeasePtr(RhiLease);
        Ctx.RDG            = LeasePtr(RdgLease);
        Ctx.Material       = const_cast<IMaterialService*>(GetMaterial());
        Ctx.ShaderCompiler = const_cast<IShaderCompiler*>(GetShaderCompiler());
        Ctx.Caps           = &ResolvedCaps;
        Ctx.CurrentExtent  = CurrentExtent;
        return Ctx;
    }

    std::string                  DebugName              = "Renderer";
    FRenderDeviceProfile         ActiveDeviceProfile{};
    bool                         bInitialized           = false;
    bool                         bOwnsRHIDeviceLifetime = false;
    bool                         bOwnsRDGLifetime       = false;
    bool                         bOwnsMaterialLifetime  = false;
    FRHIExtent2D                 CurrentExtent{};
    FResolvedRenderCaps          ResolvedCaps{};
    FRDGCompileStats             LastCompileStats{};
    std::vector<FRDGPassGpuTiming> LastGpuTimings;
    FRenderBlackboard            Blackboard;
    std::string                  LastError;
    bool                         bAsyncFailure = false;

    // Leases held in strict dependency order; released in reverse order inside TeardownServices().
    TServiceLease<IShaderCompiler>  ShaderCompilerLease;
    TServiceLease<IRHI>             RhiLease;
    TServiceLease<IRDGService>      RdgLease;
    TServiceLease<IMaterialService> MaterialLease;

    std::vector<FFeatureEntry> Features;
    std::uint64_t              NextFeatureSeq = 0;
};

/// @brief Direct policy-driven alias for projects assembling platform/target render policies via
///        `TComposeRenderPolicy<...>` / `MAHO_COMPOSE_RENDER_POLICY(...)` under `#if` build macros.
template <typename TPolicy>
using TRenderFrameworkWithPolicy = TRenderFramework<ERenderProfile::CustomPolicy, TPolicy>;

} // namespace Maho
