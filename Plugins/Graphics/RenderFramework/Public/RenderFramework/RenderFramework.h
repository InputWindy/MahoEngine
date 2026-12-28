// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Stage-free graphics framework selected by profile or explicit policy.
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
#include <Config/IConfig.h>
#include <optional>
#include <RenderFramework/IRenderFeature.h>
#include <RenderFramework/RenderPipeline.h>
#include <RenderFramework/RenderBlackboard.h>
#include <RenderFramework/RenderResources.h>
#include <RenderFramework/RenderTraits.h>
#include <Runtime/Async/TaskSystem.h>
#include <Runtime/Async/WorkerPool.h>
#include <ShaderCompiler/IShaderCompiler.h>

#include <algorithm>
#include <chrono>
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
    /// For owned windowed devices. An explicit setting overrides Config.
    /// Otherwise follow r.VSync when Config is installed, defaulting to on.
    std::optional<bool>    VSync;
};

/// @brief Per-frame inputs passed to `TRenderFramework::RenderFrame`.
struct FRenderFrameParams
{
    /// @brief Logical view extent for this frame (`{0, 0}` = use live swapchain extent or current extent).
    FRHIExtent2D TargetExtent{};
    /// @brief Internal scene grid. {0,0} follows the display. Changing just
    ///        this value never drains the device or dispatches OnResize.
    FRHIExtent2D RenderExtent{};
    /// @brief Read-only project packet borrowed for this RenderFrame call. Finish the
    ///        producer before entry. Hooks and features copy recording inputs by value
    ///        or capture shared ownership of an immutable snapshot, including its storage.
    ///        The caller may reuse the packet on return, even while passes are recording.
    ///        Task and render slots advance independently.
    const void*  UserFrameData          = nullptr;
    /// @brief Pump material compilation before recording and upload dirty parameters when the slot is ready.
    bool         bPumpMaterial          = true;
    // Allocations and receipts are valid for this declaration only.
    FRenderBudgetPlan Budget{};
};

/// @brief Explicit policy entry point. A profile resolves to the same class below.
template <typename TTraits>
class TRenderFrameworkWithPolicy
{
public:
    using FTraits = TTraits;

    TRenderFrameworkWithPolicy() = default;
    ~TRenderFrameworkWithPolicy() { Shutdown(); }

    TRenderFrameworkWithPolicy(const TRenderFrameworkWithPolicy&) = delete;
    TRenderFrameworkWithPolicy& operator=(const TRenderFrameworkWithPolicy&) = delete;

    /// Compile-time service pruning only. Device and per-instance requirements
    /// are checked during preflight even for types that pass this query.
    template<class TFeature>
        requires std::derived_from<TFeature, IRenderFeature> && requires { typename TFeature::FFeatureTraits; }
    [[nodiscard]] static constexpr bool SupportsFeature() noexcept
    {
        using T = typename TFeature::FFeatureTraits;
        return T::Requirements.template FitsBuild<FTraits>();
    }

    // A pipeline is a closed set of statically wired Features. The framework
    // knows no stage names. Each private input needs exactly one mandatory
    // producer with a lower declaration order, independent of argument order.
    template<class... T>
    [[nodiscard]] static consteval bool SupportsPipeline() noexcept
    {
        return Detail::TRenderWiring<typename T::FFeatureTraits...>::Valid
            && (Detail::AcceptsPeers<T, T...>() && ...)
            && ((SupportsFeature<T>() || !T::FFeatureTraits::Required) && ...);
    }

    // Register atomically before initialization. Instances are borrowed until
    // Shutdown. Include probes and external providers here. The set is
    // closed after validation, including during initialization retries.
    template<class... T>
        requires (SupportsPipeline<T...>())
    [[nodiscard]] bool AssemblePipeline(T&... Stages)
    {
        if (bInitialized || !Features.empty())
        {
            LastError = "AssemblePipeline requires an empty uninitialized framework";
            return false;
        }
        if (((Stages.GetOrder() != T::FFeatureTraits::Order
              || Stages.IsRequired() != T::FFeatureTraits::Required) || ...))
        {
            LastError = "Pipeline stage overrides its static declaration order or requirement";
            return false;
        }
        const auto Seq = NextFeatureSeq;
        const auto Rollback = [&]() noexcept { Features.clear(); NextFeatureSeq = Seq; };
        try
        {
            Features.reserve(sizeof...(T));
            if (!(AttachExternalFeature(&Stages) && ...))
            {
                Rollback();
                if (LastError.empty()) LastError = "Duplicate render feature in pipeline";
                return false;
            }
            bPipelineAssembled = true;
            return true;
        }
        catch (...)
        {
            Rollback();
            throw;
        }
    }

    /// @brief Registers an owned `IRenderFeature` outside a typed pipeline.
    ///        Can be called before `Initialize()` (attached during `Initialize()`) or after `Initialize()`
    ///        (checked for compatibility & attached immediately; returns `nullptr` if required & incompatible
    ///        or if `OnAttach()` fails).
    template <typename TFeature, typename... TArgs>
        requires std::derived_from<TFeature, IRenderFeature>
    TFeature* AddFeature(TArgs&&... Args)
    {
        if (!CanRegisterFeature()) return nullptr;
        constexpr bool Pruned = []
        {
            if constexpr (requires { typename TFeature::FFeatureTraits; })
                return TFeature::FFeatureTraits::Required && !SupportsFeature<TFeature>();
            else
                return false;
        }();
        if constexpr (Pruned)
        {
            using T = typename TFeature::FFeatureTraits;
            ReportPruned(T::Name, T::Requirements);
            return nullptr;
        }
        else
        {
            auto Owned = std::make_unique<TFeature>(std::forward<TArgs>(Args)...);
            TFeature* Raw = Owned.get();
            return AttachFeatureInternal(Raw, std::move(Owned)) ? Raw : nullptr;
        }
    }

    /// @brief Attaches an external `IRenderFeature*` outside a typed pipeline. Caller must keep
    ///        the object alive until `DetachExternalFeature()` or `Shutdown()`.
    bool AttachExternalFeature(IRenderFeature* Feature)
    {
        if (!Feature || !CanRegisterFeature()) return false;
        for (const FFeatureEntry& Entry : Features)
        {
            if (Entry.Feature == Feature) { return false; }
        }
        return AttachFeatureInternal(Feature, nullptr);
    }

    /// @brief Detaches a previously attached external feature immediately (invokes `OnDetach()` if attached).
    bool DetachExternalFeature(IRenderFeature* Feature) noexcept
    {
        if (!Feature || bPipelineAssembled) return false;
        for (auto It = Features.begin(); It != Features.end(); ++It)
        {
            if (It->Feature == Feature && !It->Owned)
            {
                if (It->bAttached)
                {
                    if (!RhiLease || !RhiLease->IsInitialized() || HasDeviceFailure()) return false;
                    if (!WaitForSubmissions() || !DrainDevice()) return false;
                    const FRenderContext Ctx = BuildContext();
                    Blackboard.Clear();
                    std::erase(Attached, Feature);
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

    /// Name lookups require a unique registration. Use the instance overloads
    /// when several views install the same feature type. Diagnostics are only
    /// valid until the next framework mutation. Disabled by choice has no error.
    [[nodiscard]] std::string_view GetFeatureIncompatibility(std::string_view Name) const noexcept
    {
        const auto* Feature = FindUniqueFeature(Name);
        return Feature ? GetFeatureIncompatibility(*Feature) : std::string_view{};
    }

    [[nodiscard]] std::string_view GetFeatureIncompatibility(const IRenderFeature& Feature) const noexcept
    {
        for (const auto& Entry : Features)
            if (Entry.Feature == &Feature && Entry.Incompatibility) return *Entry.Incompatibility;
        return {};
    }

    /// @brief Runtime OCF-style toggle for an optional `IRenderFeature` by name.
    ///        Required features (`IsRequired() == true`) cannot be disabled.
    ///        Disabling an attached optional feature suppresses `OnRecord()` with zero pass cost;
    ///        re-enabling restores recording immediately (attaching lazily if it was deferred by
    ///        `DeviceProfile.DisabledOptionalFeatures` and is hardware-compatible).
    bool SetFeatureEnabled(std::string_view FeatureName, bool bEnabled)
    {
        const auto* Feature = FindUniqueFeature(FeatureName);
        if (Feature) return SetFeatureEnabled(*Feature, bEnabled);
        LastError = "Expected one registered IRenderFeature named ";
        LastError += FeatureName;
        return false;
    }

    bool SetFeatureEnabled(const IRenderFeature& Feature, bool bEnabled)
    {
        if (bInitialized && HasDeviceFailure()) return false;
        for (FFeatureEntry& Entry : Features)
        {
            if (Entry.Feature != &Feature) continue;
            const auto FeatureName = Feature.GetName();
            if (!bEnabled && Entry.Feature->IsRequired())
            {
                LastError = "Cannot disable required IRenderFeature: ";
                LastError += FeatureName;
                return false;
            }
            if (!bInitialized) Entry.bRequestedEnabled = bEnabled;
            if (Entry.bEnabled == bEnabled) { return true; }

            if (bInitialized && bEnabled)
            {
                LastError.clear();
                if (!CheckFeature(Entry, true)) return false;
                if (!Entry.bAttached && !Attach(Entry, BuildContext()))
                {
                    LastError = "IRenderFeature::OnAttach failed during lazy enable: ";
                    LastError += FeatureName;
                    return false;
                }
            }
            Entry.bEnabled = bEnabled;
            return true;
        }
        return false;
    }

    [[nodiscard]] bool IsFeatureEnabled(std::string_view FeatureName) const noexcept
    {
        const auto* Feature = FindUniqueFeature(FeatureName);
        return Feature && IsFeatureEnabled(*Feature);
    }

    [[nodiscard]] bool IsFeatureEnabled(const IRenderFeature& Feature) const noexcept
    {
        for (const auto& Entry : Features)
            if (Entry.Feature == &Feature) return Entry.bEnabled;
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
        bAsyncFailure = bDeviceFailure = bResizeIncomplete = false;
        for (auto& Entry : Features)
        {
            Entry.bEnabled = Entry.bRequestedEnabled;
            Entry.Incompatibility.reset();
        }
        LastCompileStats = {};
        LastGpuTimings.clear();
        DebugName              = std::move(InDesc.DebugName);
        ActiveDeviceProfile    = std::move(InDesc.DeviceProfile);
        bOwnsRHIDeviceLifetime = false;
        bOwnsRDGLifetime       = false;
        bOwnsMaterialLifetime  = false;

        try { return Startup(Pool, std::move(InDesc), Services); }
        catch (...)
        {
            RollbackInitialize();
            throw;
        }
    }

private:
    bool Startup(const FWorkerPool& Pool, FRenderFrameworkDesc&& InDesc, const FServiceRegistry& Services)
    {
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
        if (RhiLease->IsInitialized() && HasDeviceFailure())
        {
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
                if (!InDesc.VSync.has_value())
                {
                    VSyncConfig = GetCVarRegistry(Services);
                    if (VSyncConfig)
                    {
                        VSyncSetting = VSyncConfig->RegisterInt("r.VSync", 1,
                            "Synchronize presentation to display refresh", ECVarFlags::Shipping);
                        if (!VSyncSetting)
                        {
                            LastError = "Could not register r.VSync";
                            RollbackInitialize();
                            return false;
                        }
                    }
                }
                RhiDesc.bVSync = VSyncSetting ? VSyncSetting->GetInt() != 0 : InDesc.VSync.value_or(true);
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

        // Preflight the complete set before RDG, material initialization or
        // any feature callback. No earlier feature sees a partial assembly.
        SortFeatures();
        for (auto& Entry : Features)
        {
            if (!CheckFeature(Entry, false))
            {
                RollbackInitialize();
                return false;
            }
        }

        // Determine initial active extent.
        if constexpr (FTraits::bUseWindowSurface)
        {
            if (RhiLease->HasPresentationSurface())
            {
                const auto Surface = RhiLease->GetSwapchainInfo();
                const auto SwapExtent = LogicalViewExtent(Surface.Extent, Surface.Transform);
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

        // 6. Attach the preflighted features in declaration order.
        const FRenderContext Ctx = BuildContext();
        for (auto& Entry : Features)
        {
            if (!Entry.bEnabled) continue;
            if (!Attach(Entry, Ctx))
            {
                LastError = "IRenderFeature::OnAttach failed: ";
                LastError += Entry.Feature->GetName();
                RollbackInitialize();
                return false;
            }
        }

        bInitialized = true;
        return true;
    }

public:
    /// @brief Driver-thread checkpoint for all CPU recording and submission jobs since
    ///        the last checkpoint, including retired slots. Does not wait for GPU idle
    ///        or unrelated gameplay work. RenderFrame() reports scheduling only.
    [[nodiscard]] bool WaitForSubmissions() noexcept
    {
        if (!bInitialized || !RdgLease) { return false; }
        bAsyncFailure = !RdgLease->WaitForSubmissions();
        (void)HasDeviceFailure();
        return !bAsyncFailure;
    }

    /// @brief Strict reverse-order teardown: drain CPU submissions -> wait GPU idle -> reverse `OnDetach()` -> shutdown Material
    ///        -> shutdown RDG -> shutdown RHI -> release all `TServiceLease`s.
    void Shutdown() noexcept
    {
        ReleaseFeatures();
        Features.clear();
        bPipelineAssembled = false;

        // 2. Tear down graphics services in exact reverse dependency order.
        TeardownServices();
        bInitialized = false;
    }

    [[nodiscard]] bool IsInitialized() const noexcept { return bInitialized; }

    /// @brief Explicitly notifies resize (updates swapchain if windowed and triggers `OnResize` on active features).
    /// Once a resize has begun, a rejected device resize or throwing OnResize
    /// blocks RenderFrame until NotifyResize succeeds, even at the old extent.
    bool NotifyResize(FRHIExtent2D NewExtent)
    {
        if (!bInitialized || HasDeviceFailure()) return false;
        if (!bResizeIncomplete && NewExtent == CurrentExtent) return true;
        if (!WaitForSubmissions() || !DrainDevice()) return false;

        // The device or any earlier feature may already have changed size when
        // a later callback fails. Only a full replay can reopen recording.
        bResizeIncomplete = true;
        if constexpr (FTraits::bUseWindowSurface)
        {
            if (RhiLease && RhiLease->HasPresentationSurface())
            {
                const auto Physical = LogicalViewExtent(NewExtent, RhiLease->GetSwapchainInfo().Transform);
                if (!RhiLease->Resize(Physical.Width, Physical.Height))
                {
                    LastError = "IRHI::Resize failed";
                    return false;
                }
            }
        }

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
    [[nodiscard]] FRDGExecution RenderFrame(FTaskSystem& Tasks, const FRenderFrameParams& Params = {})
    {
        for (auto& A : Params.Budget.Allocations) A.Usage = {};
        if (!bInitialized || !RdgLease || !RhiLease)
        {
            LastError = "TRenderFramework::RenderFrame called while uninitialized";
            return {};
        }
        if (HasDeviceFailure() || bResizeIncomplete) return {};
        if (Tasks.Frame() == 0)
        {
            LastError = "RenderFrame requires an advanced task frame";
            return {};
        }

        // Validate before resize, material pumping or graph allocation.
        auto Unassigned = Params.Budget.Bytes;
        if (!CheckBudget(Params.Budget, Unassigned))
        {
            LastError = "Invalid render budget allocation or inactive feature";
            return {};
        }

        // 1. Resolve active frame extent & dispatch resize callbacks when changed.
        if (VSyncSetting) RhiLease->SetVSync(VSyncSetting->GetInt() != 0);
        FRHIExtent2D EffectiveExtent = Params.TargetExtent;
        if (EffectiveExtent.Width == 0u || EffectiveExtent.Height == 0u)
        {
            if constexpr (FTraits::bUseWindowSurface)
            {
                if (RhiLease->HasPresentationSurface())
                {
                    const auto Surface = RhiLease->GetSwapchainInfo();
                    EffectiveExtent = LogicalViewExtent(Surface.Extent, Surface.Transform);
                }
            }
            if (EffectiveExtent.Width == 0u || EffectiveExtent.Height == 0u)
            {
                EffectiveExtent = CurrentExtent;
            }
        }

        const auto SceneExtent = Params.RenderExtent == FRHIExtent2D{} ? EffectiveExtent : Params.RenderExtent;
        const auto MaxDimension = ResolvedCaps.Raw.MaxTextureDimension2D;
        if (!SceneExtent.Width || !SceneExtent.Height
            || (MaxDimension && std::max({SceneExtent.Width, SceneExtent.Height,
                                          EffectiveExtent.Width, EffectiveExtent.Height}) > MaxDimension))
        {
            LastError = "Invalid scene or display extent";
            return {};
        }

        if (EffectiveExtent != CurrentExtent && EffectiveExtent.Width > 0u && EffectiveExtent.Height > 0u)
        {
            if (!WaitForSubmissions() || !DrainDevice()) return {};
            DispatchResize(EffectiveExtent);
        }

        // 2. Declaration selects a logical slot. Earlier recordings may still be using its resources.
        const auto QueuePolicy = ResolvedCaps.bAsyncComputeActive
            ? ERDGQueuePolicy::AllowAsyncCompute : ERDGQueuePolicy::GraphicsOnly;
        FRDGBuilder Graph(*RdgLease, { QueuePolicy, ResolvedCaps.bUseGpuTimingsActive });
        if (!Graph)
        {
            LastError = "Failed to open render graph";
            return {};
        }
        if constexpr (FTraits::bUseMaterial)
        {
            if (MaterialLease && Params.bPumpMaterial) MaterialLease->PumpAsyncCompilations();
        }

        // 3. Record all active features into the unified DAG.
        //    Compile-time policy inline hooks (`bHasInlineFrameHooks == true`) compile directly into
        //    the hot frame orchestration loop with zero virtual dispatch.
        Blackboard.Clear();
        struct FRecordScope
        {
            FRenderBlackboard& Board;
            bool Submitted = false;
            ~FRecordScope()
            {
                if (Submitted) Board.EndDeclaration();
                else Board.Clear();
            }
        } Scope{Blackboard};
        bool bAbortRequested = false;

        FRenderFrameContext FrameCtx{ Graph.View(), RdgLease->Pipelines() };
        FrameCtx.Blackboard    = &Blackboard;
        FrameCtx.Caps          = &ResolvedCaps;
        FrameCtx.TargetExtent  = SceneExtent;
        FrameCtx.DisplayExtent = CurrentExtent;
        FrameCtx.FrameNumber   = Tasks.Frame();
        FrameCtx.UserFrameData = Params.UserFrameData;
        FrameCtx.bRequestAbort = &bAbortRequested;
        if constexpr (FTraits::bUseMaterial)
        {
            if (auto* Material = GetMaterial(); Material && Params.bPumpMaterial)
                FrameCtx.Parameters = Material->GetParameterSnapshot(Graph.GetSlot());
        }

        // The two inline declaration hooks and all features without an
        // explicit byte reservation draw from the same remaining allowance.
        const auto Declare = [&](FRenderAllocation* Allocation, auto&& Record)
        {
            const bool Shared = !Allocation || Allocation->Bytes == UINT64_MAX;
            FRenderBudgetUsage Unbilled{};
            auto& Usage = Allocation ? Allocation->Usage : Unbilled;
            if (Allocation)
            {
                FrameCtx.Budget = FRenderFeatureBudget::Resolve(*Allocation, FrameCtx.FrameNumber);
                if (Shared) FrameCtx.Budget.Bytes = Unassigned;
                Usage.GraphId = Graph.GetGraphId();
                // Keep the receipt even if OnRecord throws and the graph unwinds.
                struct FMeasure
                {
                    using Clock = std::chrono::steady_clock;
                    FRenderBudgetUsage& Stats;
                    Clock::time_point Begin = Clock::now();
                    ~FMeasure()
                    {
                        Stats.RecordNs = static_cast<std::uint64_t>(
                            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-Begin).count());
                    }
                } Measure{Usage};
                Record();
            }
            else
            {
                if (Unassigned != UINT64_MAX) FrameCtx.Budget = FRenderFeatureBudget(Unassigned, Usage);
                Record();
            }
            const bool Rejected = Usage.Rejected || Usage.Bytes > FrameCtx.Budget.Bytes;
            FrameCtx.Budget = {};
            if (Rejected) return false;
            if (Shared && Unassigned != UINT64_MAX) Unassigned -= Usage.Bytes;
            return true;
        };

        if constexpr (Detail::THasPolicyInlineHooks<FTraits>::value)
        {
            if constexpr (requires { FTraits::OnBeforeRecordInline(FrameCtx); })
            {
                if (!Declare(nullptr, [&] { FTraits::OnBeforeRecordInline(FrameCtx); }))
                {
                    Graph.Abort();
                    LastError = "Render byte budget exceeded in OnBeforeRecordInline";
                    return {};
                }
                if (bAbortRequested || Graph.HasBuildError())
                {
                    Graph.Abort();
                    LastError = bAbortRequested
                        ? "Frame aborted by inline render policy hook"
                        : "FRDGBuilder reported a build error during inline policy pre-record";
                    return {};
                }
            }
        }

        for (const FFeatureEntry& Entry : Features)
        {
            if (!Entry.bAttached || !Entry.bEnabled || Entry.Feature == nullptr) { continue; }
            auto* Allocation = FindAllocation(Params.Budget, Entry.Feature);
            if (!Declare(Allocation, [&] { Entry.Feature->OnRecord(FrameCtx); }))
            {
                Graph.Abort();
                LastError = "Render byte budget exceeded in ";
                LastError += Entry.Feature->GetName();
                return {};
            }
            if (bAbortRequested || Graph.HasBuildError())
            {
                Graph.Abort();
                LastError = bAbortRequested
                    ? "Frame aborted by IRenderFeature"
                    : "FRDGBuilder reported a build error during feature recording";
                LastError += " in ";
                LastError += Entry.Feature->GetName();
                return {};
            }
        }

        if constexpr (Detail::THasPolicyInlineHooks<FTraits>::value)
        {
            if constexpr (requires { FTraits::OnAfterRecordInline(FrameCtx); })
            {
                if (!Declare(nullptr, [&] { FTraits::OnAfterRecordInline(FrameCtx); }))
                {
                    Graph.Abort();
                    LastError = "Render byte budget exceeded in OnAfterRecordInline";
                    return {};
                }
                if (bAbortRequested || Graph.HasBuildError())
                {
                    Graph.Abort();
                    LastError = bAbortRequested
                        ? "Frame aborted by inline render policy post-record hook"
                        : "FRDGBuilder reported a build error during inline policy post-record";
                    return {};
                }
            }
        }

        if (!Blackboard.HasRequiredResults())
        {
            LastError = "Incomplete render pipeline, missing a required downstream result";
            Graph.Abort();
            return {};
        }

        // 4. Include parameter edits made by features. Never write a persistent buffer
        // while an earlier graph is still recording commands against its slot.
        if constexpr (FTraits::bUseMaterial)
        {
            const auto Slot = Graph.GetSlot();
            if (auto* Material = GetMaterial(); Params.bPumpMaterial && Material && Material->HasDirtyParameters(Slot))
            {
                const auto Revision = FrameCtx.Parameters.Revision;
                if (!Graph.OnSlotReady([Material, Slot, Revision]
                    {
                        return Material->TryFlushDirtyParameters(Slot, Revision) == EMaterialFlushResult::Ready;
                    }))
                {
                    LastError = "Failed to schedule material uploads";
                    return {};
                }
            }
        }
        // A worker may retire graph-owned snapshots as soon as Execute accepts the graph.
        Blackboard.EndDeclaration();
        const auto Execution = Graph.Execute(Tasks);
        if (!Execution)
        {
            LastError = "FRDGBuilder::Execute failed";
            return {};
        }

        Scope.Submitted = true;
        LastCompileStats = RdgLease->GetLastCompileStats();
        if (ResolvedCaps.bUseGpuTimingsActive)
        {
            // An optional diagnostic must never lose a scheduled submission
            // handle, including on allocation failure.
            try
            {
                if (!RdgLease->GetLastGraphGpuTimings(LastGpuTimings)) LastGpuTimings.clear();
            }
            catch (...) { LastGpuTimings.clear(); }
        }

        if constexpr (Detail::THasPolicyInlineHooks<FTraits>::value)
        {
            if constexpr (requires { FTraits::OnAfterScheduleInline(FrameCtx, LastCompileStats); })
            {
                static_assert(noexcept(FTraits::OnAfterScheduleInline(FrameCtx, LastCompileStats)),
                    "Post-schedule hooks must be noexcept: the graph is already scheduled");
                FTraits::OnAfterScheduleInline(FrameCtx, LastCompileStats);
            }
        }
        return Execution;
    }

    // ── Direct Typed Accessors ────────────────────────────────────────────────────────────────────

    [[nodiscard]] IRHIResources* GetRHI() noexcept
    {
        return RhiLease ? &RhiLease->ResourceAccess() : nullptr;
    }
    [[nodiscard]] const IRHIResources* GetRHI() const noexcept
    {
        return RhiLease ? &RhiLease->ResourceAccess() : nullptr;
    }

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
        if (bDeviceFailure) return "GPU device fault or idle wait failed";
        if (bResizeIncomplete) return "Incomplete resize. Call NotifyResize to resynchronize all features";
        if (bAsyncFailure) return "RDG submission failed";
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
        std::unique_ptr<std::string>    Incompatibility; // only allocated on failure
        bool                            bEnabled        = true;
        bool                            bAttached       = false;
        bool                            bRequestedEnabled = true;
    };

    bool CanRegisterFeature()
    {
        if (!bPipelineAssembled) return true;
        LastError = "Include all features in AssemblePipeline before initialization";
        return false;
    }

    static FRenderAllocation* FindAllocation(const FRenderBudgetPlan& Plan, const IRenderFeature* Feature) noexcept
    {
        for (auto& A : Plan.Allocations) if (A.Feature == Feature) return &A;
        return nullptr;
    }

    // Finite allocations reserve their own capacity before the first
    // declaration. Unassigned features share only the remaining bytes.
    bool CheckBudget(const FRenderBudgetPlan& Plan, std::uint64_t& FreeBytes) const noexcept
    {
        if (Plan.Allocations.size() > Features.size()) return false;
        auto Gpu = Plan.GpuUs, Cpu = Plan.CpuUs;
        const auto Take = [](std::uint64_t& Pool, std::uint64_t N)
        {
            if (Pool == UINT64_MAX) return true;
            if (N > Pool) return false;
            Pool -= N;
            return true;
        };
        for (const auto& A : Plan.Allocations)
        {
            if (!A.Feature || FindAllocation(Plan,A.Feature) != &A
                || !std::ranges::any_of(Features,[&](const FFeatureEntry& E)
                    { return E.Feature == A.Feature && E.bAttached && E.bEnabled; })
                || !Take(Gpu,A.GpuUs) || !Take(Cpu,A.CpuUs)
                || (A.Bytes != UINT64_MAX && !Take(FreeBytes,A.Bytes))) return false;
        }
        return true;
    }

    [[nodiscard]] const IRenderFeature* FindUniqueFeature(std::string_view Name) const noexcept
    {
        const IRenderFeature* Match = nullptr;
        for (const auto& Entry : Features)
        {
            if (Entry.Feature->GetName() != Name) continue;
            if (Match) return nullptr;
            Match = Entry.Feature;
        }
        return Match;
    }

    bool Attach(FFeatureEntry& Entry, const FRenderContext& Ctx)
    {
        // Reserve first so a successful callback can never lose its matching cleanup.
        if (Attached.size() == Attached.capacity()) Attached.reserve(2 * Attached.size() + 1);
        if (!Entry.Feature->OnAttach(Ctx)) return false;
        Attached.push_back(Entry.Feature);
        Entry.bAttached = true;
        return true;
    }

    void ReportPruned(std::string_view Name, const FRenderRequirements& R)
    {
        LastError = "Required IRenderFeature ";
        LastError += Name;
        LastError += " needs compiled-out services";
        if (R.Material && !FTraits::bUseMaterial) LastError += " Material";
        if (R.ShaderCompiler && !FTraits::bUseShaderCompiler) LastError += " ShaderCompiler";
        if ((R.WindowSurface || R.DirectSwapchain) && !FTraits::bUseWindowSurface) LastError += " WindowSurface";
    }

    // Optional incompatibility is tolerated only during registration. A user
    // explicitly requesting activation must receive the actual failure.
    bool CheckFeature(FFeatureEntry& Entry, bool ExplicitEnable)
    {
        const auto& Feature = *Entry.Feature;
        std::string Missing;
        if (!CheckRenderRequirements(Feature.GetRequirements(), ResolvedCaps, &Missing))
        {
            Entry.Incompatibility = std::make_unique<std::string>(std::move(Missing));
            Entry.bEnabled = false;
            if (!ExplicitEnable && !Feature.IsRequired()) return true;
            LastError = "Incompatible IRenderFeature ";
            LastError += Feature.GetName();
            LastError += " (tier ";
            LastError += ResolvedCaps.ActiveTierName;
            LastError += ") - ";
            LastError += *Entry.Incompatibility;
            return false;
        }
        Entry.Incompatibility.reset();
        if (!ExplicitEnable && !Feature.IsRequired() && ActiveDeviceProfile.IsFeatureDisabledByProfile(Feature.GetName()))
            Entry.bEnabled = false;
        return true;
    }

    bool AttachFeatureInternal(IRenderFeature* Raw, std::unique_ptr<IRenderFeature> Owned)
    {
        if (bInitialized && HasDeviceFailure()) return false;
        LastError.clear();
        FFeatureEntry Entry{};
        Entry.Feature = Raw;
        Entry.Owned = std::move(Owned);
        if (!bInitialized && Raw->IsRequired())
        {
            const auto Requirements = Raw->GetRequirements();
            if (!Requirements.template FitsBuild<FTraits>())
            {
                ReportPruned(Raw->GetName(), Requirements);
                return false;
            }
        }
        if (bInitialized && !CheckFeature(Entry, false)) return false;
        // Reserve before OnAttach. All subsequent moves are nonthrowing.
        if (Features.size() == Features.capacity()) Features.reserve(2 * Features.size() + 1);
        if (bInitialized && Entry.bEnabled && !Attach(Entry, BuildContext()))
        {
            LastError = "IRenderFeature::OnAttach failed: ";
            LastError += Raw->GetName();
            return false;
        }
        Entry.RegistrationSeq = NextFeatureSeq++;
        if (bInitialized) InsertSorted(std::move(Entry));
        else Features.push_back(std::move(Entry));
        return true;
    }

    void InsertSorted(FFeatureEntry&& Entry)
    {
        const auto Position = std::upper_bound(Features.begin(), Features.end(), Entry.Feature->GetOrder(),
            [](std::int32_t Order, const FFeatureEntry& E) { return Order < E.Feature->GetOrder(); });
        Features.insert(Position, std::move(Entry));
    }

    void SortFeatures() noexcept
    {
        std::sort(Features.begin(), Features.end(),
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
        bResizeIncomplete = true;
        FRenderContext Ctx = BuildContext();
        Ctx.CurrentExtent = NewExtent;
        for (const FFeatureEntry& Entry : Features)
        {
            if (Entry.bAttached && Entry.Feature != nullptr)
            {
                Entry.Feature->OnResize(Ctx, NewExtent);
            }
        }
        CurrentExtent = NewExtent;
        bResizeIncomplete = false;
    }

    bool HasDeviceFailure() noexcept
    {
        if (RhiLease && RhiLease->GetDeviceFault() != ERHIDeviceFault::None) bDeviceFailure = true;
        return bDeviceFailure;
    }

    bool DrainDevice() noexcept
    {
        if (HasDeviceFailure()) return false;
        try
        {
            if (RhiLease->WaitIdle()) return true;
        }
        catch (...) {}
        bDeviceFailure = true;
        return false;
    }

    // Traversal order and lifetime order are independent, including lazy/dynamic attaches.
    void ReleaseFeatures() noexcept
    {
        if (bOwnsRDGLifetime)
        {
            if (!RdgLease->WaitForSubmissions()) bAsyncFailure = true;
        }
        const bool Safe = Attached.empty() || (RhiLease && RhiLease->IsInitialized() && DrainDevice());
        Blackboard.Clear();
        const auto Ctx = BuildContext();
        for (auto It = Attached.rbegin(); It != Attached.rend(); ++It)
        {
            if (Safe) (*It)->OnDetach(Ctx);
            else (*It)->OnDeviceFault();
        }
        Attached.clear();
        for (auto& Entry : Features) Entry.bAttached = false;
    }

    void RollbackInitialize() noexcept
    {
        ReleaseFeatures();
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
        VSyncSetting = nullptr;
        VSyncConfig.Reset();

        if constexpr (FTraits::bUseShaderCompiler)
        {
            ShaderCompilerLease.Reset();
        }
    }

    [[nodiscard]] FRenderContext BuildContext() const noexcept
    {
        FRenderContext Ctx{};
        Ctx.RHI            = RhiLease ? &RhiLease->ResourceAccess() : nullptr;
        Ctx.RDG            = RdgLease ? &RdgLease->Targets() : nullptr;
        Ctx.Material       = const_cast<IMaterialService*>(GetMaterial());
        Ctx.ShaderCompiler = const_cast<IShaderCompiler*>(GetShaderCompiler());
        Ctx.Caps           = &ResolvedCaps;
        Ctx.CurrentExtent  = CurrentExtent;
        return Ctx;
    }

    std::string                  DebugName              = "Renderer";
    FRenderDeviceProfile         ActiveDeviceProfile{};
    bool                         bInitialized           = false;
    bool                         bPipelineAssembled     = false;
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
    bool                         bDeviceFailure = false;
    bool                         bResizeIncomplete = false;
    std::vector<IRenderFeature*> Attached;

    // Leases held in strict dependency order; released in reverse order inside TeardownServices().
    TServiceLease<IShaderCompiler>  ShaderCompilerLease;
    TServiceLease<ICVarRegistry>    VSyncConfig;
    IConsoleVariable*               VSyncSetting = nullptr;
    TServiceLease<IRHI>             RhiLease;
    TServiceLease<IRDGService>      RdgLease;
    TServiceLease<IMaterialService> MaterialLease;

    std::vector<FFeatureEntry> Features;
    std::uint64_t              NextFeatureSeq = 0;
};

/// @brief Use a built-in profile or a project specialization of TRenderTraits.
template <auto Profile>
using TRenderFramework = TRenderFrameworkWithPolicy<TRenderTraits<Profile>>;

} // namespace Maho
