// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Composable Gameplay Framework scaffold (`TGameplayFramework<Dim, GameType, TTraits>`).
///
/// Architectural Model:
///   - Engine side provides:
///       1. Parallel, component-agnostic mechanism plugins (`ECS`, `SpatialAccel`,
///          `WorldPartition`, `SpatialLease`, plus optional backends `Physics`, `Navigation`,
///          `AI`, `Animation`).
///       2. This header-only assembly scaffold (`TGameplayTraits<Dim, GameType>` +
///          `TGameplayFramework<Dim, GameType, TTraits>` + `IGameplayFeature`) plus generic bridges
///          (`TSpatialSyncBridge`, `FPartitionStreamingBridge`, `FCellAssetStreamer`).
///   - Project side owns ALL concrete ECS components (Transforms, Hierarchy, Bounds, Gameplay state)
///     and wires them via pluggable `IGameplayFeature` instances (symmetric to `IRenderFeature` in
///     `TRenderFramework`). See `Samples/MinimalApp/SceneReference` for a project-side reference Scene plugin.
///   - Stage-free, DAG-driven scheduling:
///     No hard-coded `EGameplayStage` enum. Features are ordered deterministically by `GetOrder()`
///     and submit parallel work onto `FTaskSystem`, whose `FMemoryAccessLedger` automatically
///     derives RAW / WAW / WAR dependencies across ECS components and CPU resources.
///   - Compile-time pruning aligns 1:1 with `maho_link_plugins(...)` (R1-12):
///     Unselected mechanisms are never acquired, instantiated, or linked into the binary.
///   - Strict RAII lifecycle (R0-3 / R1-9 / R1-10):
///     `Shutdown()` detaches features in reverse attach order -> stops async bridges -> destroys
///     mechanism instances -> releases `TServiceLease`s in exact reverse order.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <ECS/IECS.h>
#include <GameplayFramework/IGameplayFeature.h>
#include <GameplayFramework/PartitionStreamingBridge.h>
#include <GameplayFramework/SceneSpatialBridge.h>
#include <Math/IMath.h>
#include <Math/SpaceTraits.h>
#include <Runtime/Async/AsyncHost.h>
#include <Runtime/Async/TaskSystem.h>
#include <SpatialAccel/ISpatialAccel.h>
#include <SpatialLease/ISpatialLease.h>
#include <WorldPartition/IWorldPartition.h>
#include <WorldTypes/WorldTypes.h>

#include <AI/IAI.h>
#include <Animation/IAnimation.h>
#include <Navigation/INavigation.h>
#include <Physics/IPhysics.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief Built-in common game archetypes. Projects may ALSO pass their own enum values to
///        `TGameplayFramework<Dim, MyProject::EMyGameType::CardRoguelike>` without touching engine headers.
enum class EGameType : std::uint16_t
{
    Generic      = 0,
    FPS          = 1,
    MOBA         = 2,
    OpenWorld    = 3,
    SideScroller = 4,
    Strategy     = 5,
    Authoring    = 6,
};

/// @brief Default mechanism selection & policy traits. Specialize for `<Dim, GameType>` in engine or project code.
template <ESpaceDimType Dim, auto GameType>
struct TGameplayTraits
{
    static constexpr ESpaceDimType           Dimension           = Dim;
    static constexpr bool                    bUseSpatialAccel    = true;
    static constexpr bool                    bUseWorldPartition  = false;
    static constexpr bool                    bUseSpatialLease    = false;
    static constexpr bool                    bUsePhysics         = false;
    static constexpr bool                    bUseNavigation      = false;
    static constexpr bool                    bUseAI              = false;
    static constexpr bool                    bUseAnimation       = false;
    static constexpr ELwcPolicyType          DefaultLwcPolicy    = ELwcPolicyType::Disabled;
    static constexpr ERebaseAxisMaskType     DefaultRebaseAxes   = TSpaceTraits<Dim>::DefaultRebaseAxes;
    static constexpr EPartitionAxisPlaneType DefaultAxisPlane    = TSpaceTraits<Dim>::DefaultAxisPlane;
    static constexpr double                  DefaultFixedDt      = 1.0 / 60.0;
    static constexpr bool                    bUseFixedStep       = false;
};

// ── Built-in Canonical Preset Specializations (R1-3 Zero-Config Defaults) ─────────────────────────

/// @brief `(2D, FPS)`: ECS + SpatialAccel(2D) + FixedStep. ZERO WorldPartition, ZERO LWC overhead.
template <>
struct TGameplayTraits<ESpaceDimType::Space2D, EGameType::FPS>
{
    static constexpr ESpaceDimType           Dimension           = ESpaceDimType::Space2D;
    static constexpr bool                    bUseSpatialAccel    = true;
    static constexpr bool                    bUseWorldPartition  = false;
    static constexpr bool                    bUseSpatialLease    = false;
    static constexpr bool                    bUsePhysics         = false;
    static constexpr bool                    bUseNavigation      = false;
    static constexpr bool                    bUseAI              = false;
    static constexpr bool                    bUseAnimation       = false;
    static constexpr ELwcPolicyType          DefaultLwcPolicy    = ELwcPolicyType::Disabled;
    static constexpr ERebaseAxisMaskType     DefaultRebaseAxes   = ERebaseAxisMaskType::None;
    static constexpr EPartitionAxisPlaneType DefaultAxisPlane    = EPartitionAxisPlaneType::XY_2D;
    static constexpr double                  DefaultFixedDt      = 1.0 / 60.0;
    static constexpr bool                    bUseFixedStep       = true;
};

/// @brief `(2.5D, MOBA)`: ECS + SpatialAccel(2.5D) + Deterministic FixedStep. ZERO WorldPartition.
template <>
struct TGameplayTraits<ESpaceDimType::Space2_5D, EGameType::MOBA>
{
    static constexpr ESpaceDimType           Dimension           = ESpaceDimType::Space2_5D;
    static constexpr bool                    bUseSpatialAccel    = true;
    static constexpr bool                    bUseWorldPartition  = false;
    static constexpr bool                    bUseSpatialLease    = false;
    static constexpr bool                    bUsePhysics         = false;
    static constexpr bool                    bUseNavigation      = false;
    static constexpr bool                    bUseAI              = false;
    static constexpr bool                    bUseAnimation       = false;
    static constexpr ELwcPolicyType          DefaultLwcPolicy    = ELwcPolicyType::Disabled;
    static constexpr ERebaseAxisMaskType     DefaultRebaseAxes   = ERebaseAxisMaskType::XY;
    static constexpr EPartitionAxisPlaneType DefaultAxisPlane    = EPartitionAxisPlaneType::XY_Floor;
    static constexpr double                  DefaultFixedDt      = 1.0 / 30.0; // Typical 30 Hz MOBA lockstep tick
    static constexpr bool                    bUseFixedStep       = true;
};

/// @brief `(3D, OpenWorld)`: ECS + SpatialAccel(3D) + WorldPartition + LWC TileRebase.
template <>
struct TGameplayTraits<ESpaceDimType::Space3D, EGameType::OpenWorld>
{
    static constexpr ESpaceDimType           Dimension           = ESpaceDimType::Space3D;
    static constexpr bool                    bUseSpatialAccel    = true;
    static constexpr bool                    bUseWorldPartition  = true;
    static constexpr bool                    bUseSpatialLease    = false;
    static constexpr bool                    bUsePhysics         = false;
    static constexpr bool                    bUseNavigation      = false;
    static constexpr bool                    bUseAI              = false;
    static constexpr bool                    bUseAnimation       = false;
    static constexpr ELwcPolicyType          DefaultLwcPolicy    = ELwcPolicyType::TileRebase;
    static constexpr ERebaseAxisMaskType     DefaultRebaseAxes   = ERebaseAxisMaskType::XYZ;
    static constexpr EPartitionAxisPlaneType DefaultAxisPlane    = EPartitionAxisPlaneType::XZ_Horizontal;
    static constexpr double                  DefaultFixedDt      = 1.0 / 60.0;
    static constexpr bool                    bUseFixedStep       = false;
};

/// @brief Runtime creation parameters for a Gameplay Framework world instance.
struct FGameplayFrameworkDesc
{
    std::string   WorldName              = "World";
    double        LwcTileSize            = KDefaultLwcTileSize;
    double        LwcRebaseThreshold     = KDefaultLwcMaxRelativeOffset * 0.5;
    double        LwcSnapCellSize        = 256.0;
    std::uint32_t SpatialInitialCapacity = 256;
    float         SpatialLooseMargin     = 0.25f;
    float         SpatialLookAhead       = 2.0f;
};

/// A failed backend operation stops the frame and latches its cause. Previously
/// completed substeps and shifts on other backends cannot be rolled back as a unit.
/// Shut down and reinitialize the affected world before driving it again.
enum class EGameplayTickResult : std::uint8_t
{
    Success,
    NotInitialized,
    PhysicsStepFailed,
    PhysicsShiftFailed,
    NavigationShiftFailed,
    SpatialShiftFailed
};

/// @brief Per-frame tick inputs passed to `TGameplayFramework::Tick`.
struct FGameplayFrameParams
{
    std::uint64_t                         FrameNumber = 1;
    double                                DeltaTime   = 1.0 / 60.0;
    FVec3d                                FocusWorldPos{};
    std::span<const FStreamingSourceDesc> StreamingSources;
    std::uint32_t                         MaxLoadsPerFrame       = 8;
    std::uint32_t                         MaxActivationsPerFrame = 8;
    std::uint32_t                         MaxUnloadsPerFrame     = 8;
    FTaskSystem*                          Tasks                  = nullptr;
    void*                                 UserFrameData          = nullptr;
    /// @brief When `Tasks != nullptr`, drains frame tasks at the end of `Tick()` so synchronous callers
    ///        see finalized frame results immediately. Set `false` to overlap Gameplay tasks with
    ///        downstream `TRenderFramework` RDG passes on the same `FTaskSystem` via `AccessLedger`!
    bool                                  bWaitTasksAtFrameEnd   = true;
};

/// @brief Composable, stage-free Gameplay Framework template specialized by `<Dim, GameType, TTraits>`.
///        Compiles away unselected mechanisms via `if constexpr`, dispatches `IGameplayFeature`s onto
///        `FTaskSystem` (`FMemoryAccessLedger`), and guarantees strict reverse-order teardown (R0-3/R1-10).
template <ESpaceDimType Dim, auto GameType, typename TTraits = TGameplayTraits<Dim, GameType>>
class TGameplayFramework
{
public:
    using FTraits     = TTraits;
    using FSpace      = TSpaceTraits<Dim>;
    using FTransformT = typename FSpace::FTransform;

    static_assert(FTraits::Dimension == Dim, "TGameplayTraits::Dimension must match TGameplayFramework Dim");

    TGameplayFramework() = default;
    ~TGameplayFramework() { Shutdown(); }

    TGameplayFramework(const TGameplayFramework&) = delete;
    TGameplayFramework& operator=(const TGameplayFramework&) = delete;

    /// @brief Registers an owned `IGameplayFeature` constructed in-place.
    ///        Can be called before `Initialize()` (attached during `Initialize()`) or after `Initialize()`
    ///        (attached immediately; returns `nullptr` if `OnAttach()` fails).
    template <typename TFeature, typename... TArgs>
        requires std::derived_from<TFeature, IGameplayFeature>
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

    /// @brief Attaches a non-owning external `IGameplayFeature*`. Caller keeps ownership and must keep
    ///        the object alive until `DetachExternalFeature()` or `Shutdown()`.
    bool AttachExternalFeature(IGameplayFeature* Feature)
    {
        if (Feature == nullptr) { return false; }
        for (const FFeatureEntry& Entry : Features)
        {
            if (Entry.Feature == Feature) { return false; }
        }
        return AttachFeatureInternal(Feature, nullptr);
    }

    /// @brief Detaches a previously attached external feature immediately (invokes `OnDetach()` if attached).
    bool DetachExternalFeature(IGameplayFeature* Feature) noexcept
    {
        if (Feature == nullptr) { return false; }
        for (auto It = Features.begin(); It != Features.end(); ++It)
        {
            if (It->Feature == Feature && !It->Owned)
            {
                if (It->bAttached)
                {
                    const FGameplayContext Ctx = BuildContext();
                    It->Feature->OnDetach(Ctx);
                }
                Features.erase(It);
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::size_t GetFeatureCount() const noexcept { return Features.size(); }

    // ── World-Scoped Lazy Submodule Registration & Access (Zero `static` Global Singletons) ──────

    /// @brief Registers a lazy factory for a World-scoped submodule (`TInterface` deriving from
    ///        `IGameplaySubmodule`). Never constructs `TInterface` until first `Require<TInterface>()`.
    template <typename TInterface, typename TFactory>
        requires std::derived_from<TInterface, IGameplaySubmodule>
              && std::invocable<TFactory&>
    bool RegisterLazySubmodule(TFactory&& Factory)
    {
        return SubmoduleHost.RegisterLazy<TInterface>(std::forward<TFactory>(Factory));
    }

    /// @brief Convenience overload registering a concrete `TImpl` for `TInterface` with captured args.
    template <typename TInterface, typename TImpl = TInterface, typename... TArgs>
        requires std::derived_from<TInterface, IGameplaySubmodule>
              && std::derived_from<TImpl, TInterface>
              && std::constructible_from<TImpl, std::decay_t<TArgs>...>
    bool RegisterLazySubmoduleType(TArgs&&... Args)
    {
        return SubmoduleHost.RegisterLazyType<TInterface, TImpl>(std::forward<TArgs>(Args)...);
    }

    /// @brief Lazily materializes (on first access) and returns a registered World-scoped submodule.
    template <typename TInterface>
        requires std::derived_from<TInterface, IGameplaySubmodule>
    [[nodiscard]] TInterface* RequireSubmodule()
    {
        return SubmoduleHost.Require<TInterface>();
    }

    /// @brief Non-triggering lookup for an already materialized World-scoped submodule.
    template <typename TInterface>
        requires std::derived_from<TInterface, IGameplaySubmodule>
    [[nodiscard]] TInterface* TryGetSubmodule() noexcept
    {
        return SubmoduleHost.TryGet<TInterface>();
    }

    template <typename TInterface>
        requires std::derived_from<TInterface, IGameplaySubmodule>
    [[nodiscard]] const TInterface* TryGetSubmodule() const noexcept
    {
        return SubmoduleHost.TryGet<TInterface>();
    }

    [[nodiscard]] FGameplaySubmoduleHost&       GetSubmodules() noexcept { return SubmoduleHost; }
    [[nodiscard]] const FGameplaySubmoduleHost& GetSubmodules() const noexcept { return SubmoduleHost; }

    /// @brief Acquires ONLY the services enabled by `TTraits`, creates mechanism instances, wires bridges,
    ///        and attaches all registered `IGameplayFeature`s in deterministic `GetOrder()` sequence.
    bool Initialize(const FGameplayFrameworkDesc& InDesc = {},
        const FServiceRegistry& Services = GetServiceRegistry())
    {
        if (bInitialized) { return false; }
        Desc = InDesc;

        // 1. ECS is the shared data foundation for every Gameplay framework.
        EcsLease = Services.Acquire<IECSService>();
        if (!EcsLease) { Shutdown(); return false; }
        Registry = EcsLease->CreateRegistry(Desc.WorldName + ".ECS");
        if (Registry == nullptr) { Shutdown(); return false; }

        // 2. Configure standalone LWC origin tracker & publish as ECS singletons.
        OriginTracker = {};
        AppliedOrigin = {};
        OriginCursor = 0;
        OriginTracker.Configure(FTraits::DefaultLwcPolicy, FTraits::DefaultRebaseAxes,
            Desc.LwcTileSize, Desc.LwcRebaseThreshold, Desc.LwcSnapCellSize);
        Clock                = {};
        Clock.FixedDeltaTime = FTraits::DefaultFixedDt;
        (void)Registry->SetSingleton<FWorldOriginState>(OriginTracker.GetState());
        (void)Registry->SetSingleton<FSimulationClock>(Clock);

        // 3. SpatialAccel (optional via Traits::bUseSpatialAccel).
        if constexpr (FTraits::bUseSpatialAccel)
        {
            SpatialLease = Services.Acquire<ISpatialAccelService>();
            if (!SpatialLease) { Shutdown(); return false; }
            FSpatialIndexDesc IdxDesc{};
            IdxDesc.Dimension       = Dim;
            IdxDesc.InitialCapacity = Desc.SpatialInitialCapacity;
            IdxDesc.LooseMarginHint = Desc.SpatialLooseMargin;
            IdxDesc.LookAheadHint   = Desc.SpatialLookAhead;
            const std::string IdxName = Desc.WorldName + ".Spatial";
            IdxDesc.Name            = IdxName;
            SpatialIndex = SpatialLease->CreateIndex(IdxDesc);
            if (SpatialIndex == nullptr) { Shutdown(); return false; }
        }

        // 4. WorldPartition + Async Streaming Bridge (optional via Traits::bUseWorldPartition).
        if constexpr (FTraits::bUseWorldPartition)
        {
            PartitionLease = Services.Acquire<IWorldPartitionFactory>();
            if (!PartitionLease) { Shutdown(); return false; }
            Partition = PartitionLease->CreateSession(Desc.WorldName + ".Partition");
            if (Partition == nullptr) { Shutdown(); return false; }

            AsyncLease = Services.Acquire<IAsyncRuntime>();
            const bool bUseAsync = static_cast<bool>(AsyncLease);
            StreamingBridge = std::make_unique<FPartitionStreamingBridge>();
            if (!StreamingBridge->Initialize(*Registry, *Partition, bUseAsync))
            {
                Shutdown();
                return false;
            }
        }

        // 5. Authoring SpatialLease (optional via Traits::bUseSpatialLease).
        if constexpr (FTraits::bUseSpatialLease)
        {
            LeaseServiceLease = Services.Acquire<ISpatialLeaseService>();
            if (!LeaseServiceLease) { Shutdown(); return false; }
            LeaseSession = LeaseServiceLease->CreateSession(Desc.WorldName + ".Lease");
            if (LeaseSession == nullptr) { Shutdown(); return false; }
        }

        // 6. Optional backend worlds, acquired only for enabled traits.
        if constexpr (FTraits::bUsePhysics)
        {
            PhysicsLease = Services.Acquire<IPhysicsService>();
            if (!PhysicsLease) { Shutdown(); return false; }
            FPhysicsWorldDesc PDesc{};
            PDesc.Dimension      = Dim;
            PDesc.FixedDeltaTime = FTraits::DefaultFixedDt;
            const std::string PName = Desc.WorldName + ".Physics";
            PDesc.Name           = PName;
            PhysicsWorld = PhysicsLease->CreateWorld(PDesc);
            if (PhysicsWorld == nullptr) { Shutdown(); return false; }
        }
        if constexpr (FTraits::bUseNavigation)
        {
            NavLease = Services.Acquire<INavigationService>();
            if (!NavLease) { Shutdown(); return false; }
            FNavWorldDesc NDesc{};
            NDesc.Dimension = Dim;
            const std::string NName = Desc.WorldName + ".Navigation";
            NDesc.Name      = NName;
            NavWorld = NavLease->CreateWorld(NDesc);
            if (NavWorld == nullptr) { Shutdown(); return false; }
        }
        if constexpr (FTraits::bUseAI)
        {
            AILease = Services.Acquire<IAIService>();
            if (!AILease) { Shutdown(); return false; }
            FAIWorldDesc ADesc{};
            ADesc.Dimension = Dim;
            const std::string AName = Desc.WorldName + ".AI";
            ADesc.Name      = AName;
            AIWorld = AILease->CreateWorld(ADesc);
            if (AIWorld == nullptr) { Shutdown(); return false; }
        }
        if constexpr (FTraits::bUseAnimation)
        {
            AnimLease = Services.Acquire<IAnimationService>();
            if (!AnimLease) { Shutdown(); return false; }
            FAnimWorldDesc AnDesc{};
            AnDesc.Dimension = Dim;
            const std::string AnName = Desc.WorldName + ".Animation";
            AnDesc.Name      = AnName;
            AnimWorld = AnimLease->CreateWorld(AnDesc);
            if (AnimWorld == nullptr) { Shutdown(); return false; }
        }

        // 7. Bind World-scoped lazy submodule host so features & submodules can Require<T>() during OnAttach.
        SubmoduleHost.BindContextBuilder([this]() noexcept { return BuildContext(); });

        // 8. Attach all pre-registered features in deterministic `GetOrder()` order.
        SortFeatures();
        const FGameplayContext Ctx = BuildContext();
        for (FFeatureEntry& Entry : Features)
        {
            if (Entry.Feature == nullptr) { continue; }
            if (!Entry.Feature->OnAttach(Ctx))
            {
                Shutdown();
                return false;
            }
            Entry.bAttached = true;
        }

        TickResult       = EGameplayTickResult::Success;
        FixedAccumulator = 0.0;
        bInitialized     = true;
        return true;
    }

    /// @brief Strict reverse-order teardown: detaches features in reverse order -> shuts down & destroys
    ///        materialized World-scoped submodules in exact reverse creation order -> stops async streams
    ///        -> destroys mechanism instances -> releases all `TServiceLease`s.
    void Shutdown() noexcept
    {
        // 1. Detach all attached features in exact reverse order while submodules & services are still live.
        const FGameplayContext Ctx = BuildContext();
        for (auto It = Features.rbegin(); It != Features.rend(); ++It)
        {
            if (It->bAttached && It->Feature != nullptr)
            {
                It->Feature->OnDetach(Ctx);
                It->bAttached = false;
            }
        }
        Features.clear();

        // 2. Shut down and destroy all materialized World-scoped submodules in exact reverse creation order
        //    while ECS / SpatialAccel / engine leases are still live (zero static global leakage).
        SubmoduleHost.ShutdownMaterialized(Ctx);

        if constexpr (FTraits::bUseAnimation)
        {
            if (AnimWorld != nullptr && AnimLease) { (void)AnimLease->DestroyWorld(AnimWorld); }
            AnimWorld = nullptr;
            AnimLease.Reset();
        }
        if constexpr (FTraits::bUseAI)
        {
            if (AIWorld != nullptr && AILease) { (void)AILease->DestroyWorld(AIWorld); }
            AIWorld = nullptr;
            AILease.Reset();
        }
        if constexpr (FTraits::bUseNavigation)
        {
            if (NavWorld != nullptr && NavLease) { (void)NavLease->DestroyWorld(NavWorld); }
            NavWorld = nullptr;
            NavLease.Reset();
        }
        if constexpr (FTraits::bUsePhysics)
        {
            if (PhysicsWorld != nullptr && PhysicsLease) { (void)PhysicsLease->DestroyWorld(PhysicsWorld); }
            PhysicsWorld = nullptr;
            PhysicsLease.Reset();
        }
        if constexpr (FTraits::bUseSpatialLease)
        {
            if (LeaseSession != nullptr && LeaseServiceLease) { (void)LeaseServiceLease->DestroySession(LeaseSession); }
            LeaseSession = nullptr;
            LeaseServiceLease.Reset();
        }
        if constexpr (FTraits::bUseWorldPartition)
        {
            if (StreamingBridge)
            {
                StreamingBridge->Shutdown();
                StreamingBridge.reset();
            }
            AsyncLease.Reset();
            if (Partition != nullptr && PartitionLease) { (void)PartitionLease->DestroySession(Partition); }
            Partition = nullptr;
            PartitionLease.Reset();
        }
        if constexpr (FTraits::bUseSpatialAccel)
        {
            if (SpatialIndex != nullptr && SpatialLease) { (void)SpatialLease->DestroyIndex(SpatialIndex); }
            SpatialIndex = nullptr;
            SpatialLease.Reset();
        }
        if (Registry != nullptr && EcsLease)
        {
            (void)EcsLease->DestroyRegistry(Registry);
        }
        Registry = nullptr;
        EcsLease.Reset();

        bInitialized = false;
        TickResult = EGameplayTickResult::NotInitialized;
    }

    [[nodiscard]] EGameplayTickResult GetLastTickResult() const noexcept { return TickResult; }
    [[nodiscard]] bool IsInitialized() const noexcept { return bInitialized; }

    /// @brief Executes one composable frame:
    ///        1. Frame prologue (ECS BeginFrame, LWC origin tracking + rebase propagation, WorldPartition pump)
    ///        2. Optional FixedStep accumulator loop (`PhysicsWorld->Step` + `IGameplayFeature::OnFixedTick`)
    ///        3. VariableFrame tick (enabled AI/Nav/Anim + `IGameplayFeature::OnTick` submitting into `FTaskSystem`)
    ///        4. Optional frame-end `Tasks->Wait()` (disable via `Params.bWaitTasksAtFrameEnd = false` to
    ///           overlap Gameplay tasks with downstream Render/RDG tasks on the same `FTaskSystem`).
    EGameplayTickResult Tick(const FGameplayFrameParams& Params)
    {
        if (!bInitialized) { return EGameplayTickResult::NotInitialized; }
        if (TickResult != EGameplayTickResult::Success) { return TickResult; }

        // A mutable origin tracker can also be updated between frames. Use the full
        // change since the last applied origin, even if its event ring has wrapped.
        (void)OriginTracker.Update(Params.FocusWorldPos);
        const auto Latest = OriginTracker.GetLatestEventSequence();
        const auto Origin = OriginTracker.GetState().Origin;
        bFrameOriginRebased = Latest != OriginCursor || Origin != AppliedOrigin;
        bFrameRebaseOverflowed = Latest < OriginCursor || Latest - OriginCursor > OriginTracker.GetStoredEventCount();
        FrameRebaseDelta = Origin - AppliedOrigin;
        if (bFrameOriginRebased)
        {
            if constexpr (FTraits::bUsePhysics)
            {
                if (!PhysicsWorld->ShiftOrigin(FrameRebaseDelta))
                {
                    return TickResult = EGameplayTickResult::PhysicsShiftFailed;
                }
            }
            if constexpr (FTraits::bUseNavigation)
            {
                if (!NavWorld->ShiftOrigin(FrameRebaseDelta))
                {
                    return TickResult = EGameplayTickResult::NavigationShiftFailed;
                }
            }
            if constexpr (FTraits::bUseSpatialAccel)
            {
                if (!SpatialIndex->ShiftOrigin(FrameRebaseDelta))
                {
                    return TickResult = EGameplayTickResult::SpatialShiftFailed;
                }
            }
            AppliedOrigin = Origin;
            OriginCursor = Latest;
        }

        [[maybe_unused]] const FSimulationClock PreviousClock = Clock;
        const double SafeDt = (std::isfinite(Params.DeltaTime) && Params.DeltaTime >= 0.0) ? Params.DeltaTime : 0.0;
        Clock.FrameNumber    = Params.FrameNumber;
        Clock.DeltaTime      = SafeDt;
        Clock.ElapsedTime   += SafeDt;
        Clock.FixedStepCount = 0;
        Registry->BeginFrame(Params.FrameNumber);
        (void)Registry->SetSingleton<FWorldOriginState>(OriginTracker.GetState());
        (void)Registry->SetSingleton<FSimulationClock>(Clock);

        if constexpr (FTraits::bUseWorldPartition)
        {
            (void)StreamingBridge->PumpAsyncCellLoads();
            Partition->SetStreamingSources(Params.StreamingSources);
            (void)Partition->UpdateStreaming(Params.MaxLoadsPerFrame,
                Params.MaxActivationsPerFrame, Params.MaxUnloadsPerFrame);
            (void)StreamingBridge->PumpAsyncCellLoads();
        }

        // ── 2. Deterministic Fixed-Step Loop (only when bUseFixedStep || bUsePhysics) ─────────────
        if constexpr (FTraits::bUseFixedStep || FTraits::bUsePhysics)
        {
            FixedAccumulator += SafeDt;
            const double StepDt = (Clock.FixedDeltaTime > 0.0) ? Clock.FixedDeltaTime : (1.0 / 60.0);
            constexpr std::uint32_t KMaxSubSteps = 8;
            while (FixedAccumulator + 1e-9 >= StepDt && Clock.FixedStepCount < KMaxSubSteps)
            {
                const std::uint32_t SubStepIdx = Clock.FixedStepCount;
                if constexpr (FTraits::bUsePhysics)
                {
                    if (!PhysicsWorld->Step(StepDt))
                    {
                        // Publish only successful steps. A rejected first step has no
                        // simulation time to commit. Earlier completed steps stay visible.
                        if (SubStepIdx == 0)
                        {
                            Clock = PreviousClock;
                            (void)Registry->SetSingleton<FSimulationClock>(Clock);
                        }
                        return TickResult = EGameplayTickResult::PhysicsStepFailed;
                    }
                }
                FixedAccumulator -= StepDt;
                ++Clock.FixedStepCount;
                (void)Registry->SetSingleton<FSimulationClock>(Clock);

                const FGameplayTickContext FixedCtx = BuildTickContext(
                    Params.Tasks, Params.UserFrameData, StepDt, SubStepIdx);
                for (const FFeatureEntry& Entry : Features)
                {
                    if (Entry.bAttached && Entry.Feature != nullptr)
                    {
                        Entry.Feature->OnFixedTick(FixedCtx);
                    }
                }
                // Deterministic substep fence: ensures substep N+1 observes finalized substep N results.
                if (Params.Tasks != nullptr)
                {
                    Params.Tasks->Wait();
                }
            }
        }

        // ── 3. Variable-Frame Tick (Engine sub-worlds + IGameplayFeature DAG submission) ──────────
        if constexpr (FTraits::bUseAI)         { AIWorld->Tick(Clock); }
        if constexpr (FTraits::bUseNavigation) { NavWorld->Update(SafeDt); }
        if constexpr (FTraits::bUseAnimation)  { AnimWorld->Evaluate(Clock); }

        const FGameplayTickContext TickCtx = BuildTickContext(
            Params.Tasks, Params.UserFrameData, SafeDt, 0u);
        for (const FFeatureEntry& Entry : Features)
        {
            if (Entry.bAttached && Entry.Feature != nullptr)
            {
                Entry.Feature->OnTick(TickCtx);
            }
        }

        // ── 4. Optional frame-end convergence ─────────────────────────────────────────────────────
        if (Params.Tasks != nullptr && Params.bWaitTasksAtFrameEnd)
        {
            Params.Tasks->Wait();
        }
        return TickResult;
    }

    // ── Direct Typed Accessors (available based on TTraits) ───────────────────────────────────────

    [[nodiscard]] IECSRegistry&                 GetRegistry() noexcept { return *Registry; }
    [[nodiscard]] const IECSRegistry&           GetRegistry() const noexcept { return *Registry; }
    [[nodiscard]] FWorldOriginTracker&          GetOriginTracker() noexcept { return OriginTracker; }
    [[nodiscard]] const FWorldOriginTracker&    GetOriginTracker() const noexcept { return OriginTracker; }
    [[nodiscard]] const FSimulationClock&       GetClock() const noexcept { return Clock; }

    [[nodiscard]] ISpatialIndex*                GetSpatialIndex() noexcept { return SpatialIndex; }
    [[nodiscard]] const ISpatialIndex*          GetSpatialIndex() const noexcept { return SpatialIndex; }
    [[nodiscard]] IWorldPartitionSession*       GetPartition() noexcept { return Partition; }
    [[nodiscard]] const IWorldPartitionSession* GetPartition() const noexcept { return Partition; }
    [[nodiscard]] FPartitionStreamingBridge*    GetStreamingBridge() noexcept { return StreamingBridge.get(); }
    [[nodiscard]] ISpatialLeaseSession*         GetLeaseSession() noexcept { return LeaseSession; }
    [[nodiscard]] IPhysicsWorld*                GetPhysics() noexcept { return PhysicsWorld; }
    [[nodiscard]] INavWorld*                    GetNavigation() noexcept { return NavWorld; }
    [[nodiscard]] IAIWorld*                     GetAI() noexcept { return AIWorld; }
    [[nodiscard]] IAnimationWorld*              GetAnimation() noexcept { return AnimWorld; }

private:
    struct FFeatureEntry
    {
        IGameplayFeature*                 Feature         = nullptr;
        std::unique_ptr<IGameplayFeature> Owned;
        std::uint64_t                     RegistrationSeq = 0;
        bool                              bAttached       = false;
    };

    bool AttachFeatureInternal(IGameplayFeature* Raw, std::unique_ptr<IGameplayFeature> Owned)
    {
        FFeatureEntry Entry{};
        Entry.Feature         = Raw;
        Entry.Owned           = std::move(Owned);
        Entry.RegistrationSeq = NextFeatureSeq++;
        Entry.bAttached       = false;

        if (bInitialized)
        {
            const FGameplayContext Ctx = BuildContext();
            if (!Entry.Feature->OnAttach(Ctx))
            {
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

    [[nodiscard]] FGameplayContext BuildContext() const noexcept
    {
        FGameplayContext Ctx{};
        Ctx.Registry        = Registry;
        Ctx.SpatialIndex    = SpatialIndex;
        Ctx.Partition       = Partition;
        Ctx.StreamingBridge = StreamingBridge.get();
        Ctx.LeaseSession    = LeaseSession;
        Ctx.Physics         = PhysicsWorld;
        Ctx.Navigation      = NavWorld;
        Ctx.AI              = AIWorld;
        Ctx.Animation       = AnimWorld;
        Ctx.OriginTracker   = const_cast<FWorldOriginTracker*>(&OriginTracker);
        Ctx.Submodules      = const_cast<FGameplaySubmoduleHost*>(&SubmoduleHost);
        return Ctx;
    }

    [[nodiscard]] FGameplayTickContext BuildTickContext(
        FTaskSystem* Tasks, void* UserFrameData, double StepDt, std::uint32_t SubStepIdx) const noexcept
    {
        FGameplayTickContext Ctx{};
        Ctx.Clock             = &Clock;
        Ctx.Registry          = Registry;
        Ctx.SpatialIndex      = SpatialIndex;
        Ctx.Partition         = Partition;
        Ctx.StreamingBridge   = StreamingBridge.get();
        Ctx.LeaseSession      = LeaseSession;
        Ctx.Physics           = PhysicsWorld;
        Ctx.Navigation        = NavWorld;
        Ctx.AI                = AIWorld;
        Ctx.Animation         = AnimWorld;
        Ctx.OriginTracker     = const_cast<FWorldOriginTracker*>(&OriginTracker);
        Ctx.Submodules        = const_cast<FGameplaySubmoduleHost*>(&SubmoduleHost);
        Ctx.Tasks             = Tasks;
        Ctx.UserFrameData     = UserFrameData;
        Ctx.StepDeltaTime     = StepDt;
        Ctx.SubStepIndex      = SubStepIdx;
        Ctx.bOriginRebased    = bFrameOriginRebased;
        Ctx.bRebaseOverflowed = bFrameRebaseOverflowed;
        Ctx.OriginRebaseDelta = FrameRebaseDelta;
        return Ctx;
    }

    FGameplayFrameworkDesc Desc{};
    bool                   bInitialized           = false;
    EGameplayTickResult    TickResult             = EGameplayTickResult::NotInitialized;
    FSimulationClock       Clock{};
    double                 FixedAccumulator       = 0.0;
    FWorldOriginTracker    OriginTracker{};
    FVec3d                 AppliedOrigin{};
    std::uint64_t          OriginCursor           = 0;
    bool                   bFrameOriginRebased    = false;
    bool                   bFrameRebaseOverflowed = false;
    FVec3d                 FrameRebaseDelta{};

    // Leases held in strict dependency order; released in reverse order inside Shutdown().
    TServiceLease<IECSService>            EcsLease;
    TServiceLease<ISpatialAccelService>   SpatialLease;
    TServiceLease<IWorldPartitionFactory> PartitionLease;
    TServiceLease<IAsyncRuntime>          AsyncLease;
    TServiceLease<ISpatialLeaseService>   LeaseServiceLease;
    TServiceLease<IPhysicsService>        PhysicsLease;
    TServiceLease<INavigationService>     NavLease;
    TServiceLease<IAIService>             AILease;
    TServiceLease<IAnimationService>      AnimLease;

    IECSRegistry*                              Registry     = nullptr;
    ISpatialIndex*                             SpatialIndex = nullptr;
    IWorldPartitionSession*                    Partition    = nullptr;
    std::unique_ptr<FPartitionStreamingBridge> StreamingBridge;
    ISpatialLeaseSession*                      LeaseSession = nullptr;
    IPhysicsWorld*                             PhysicsWorld = nullptr;
    INavWorld*                                 NavWorld     = nullptr;
    IAIWorld*                                  AIWorld      = nullptr;
    IAnimationWorld*                           AnimWorld    = nullptr;

    FGameplaySubmoduleHost     SubmoduleHost;
    std::vector<FFeatureEntry> Features;
    std::uint64_t              NextFeatureSeq = 0;
};

} // namespace Maho
