// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Composable Gameplay Framework scaffold (`FGameplayFramework<Dim, GameType>`).
///
/// Architectural Model:
///   - Engine side provides:
///       1. Parallel, zero-cross-coupling mechanism plugins (`ECS`, `Scene`, `SpatialAccel`,
///          `WorldPartition`, `SpatialLease`, plus reserved interfaces `Physics`, `Navigation`,
///          `AI`, `Animation`).
///       2. This header-only assembly scaffold (`TGameplayTraits<Dim, GameType>` +
///          `FGameplayFramework<Dim, GameType>`).
///   - Project side specializes `TGameplayTraits<Dim, GameType>` (or subclasses/specializes
///     `FGameplayFramework<Dim, GameType>`) using either built-in `EGameType` or ANY project-defined
///     enum / tag value (via C++20 `auto GameType` non-type template parameter — zero engine edits!).
///   - Compile-time pruning aligns 1:1 with `maho_link_plugins(...)` (R1-12):
///     Unselected mechanisms are never acquired, instantiated, or linked into the binary.
///   - Strict RAII lifecycle (R0-3 / R1-9 / R1-10):
///     `Shutdown()` tears down async bridges -> custom hooks -> mechanism instances -> `TServiceLease`s
///     in exact reverse order, preventing UAF or blocked module unloads.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <ECS/IECS.h>
#include <GameplayFramework/PartitionStreamingBridge.h>
#include <GameplayFramework/SceneSpatialBridge.h>
#include <Math/IMath.h>
#include <Math/SpaceTraits.h>
#include <Runtime/Async/AsyncHost.h>
#include <Runtime/Async/TaskSystem.h>
#include <Runtime/Async/UniqueFunction.h>
#include <Scene/IScene.h>
#include <SpatialAccel/ISpatialAccel.h>
#include <SpatialLease/ISpatialLease.h>
#include <WorldPartition/IWorldPartition.h>
#include <WorldTypes/WorldTypes.h>

#include <AI/IAI.h>
#include <Animation/IAnimation.h>
#include <Navigation/INavigation.h>
#include <Physics/IPhysics.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

/// @brief Built-in common game archetypes. Projects may ALSO pass their own enum values to
///        `FGameplayFramework<Dim, MyProject::EMyGameType::CardRoguelike>` without touching engine headers.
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
    static constexpr bool                    bUseScene           = true;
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

/// @brief `(2D, FPS)`: ECS + Scene(2D) + SpatialAccel(2D). ZERO WorldPartition, ZERO LWC overhead.
template <>
struct TGameplayTraits<ESpaceDimType::Space2D, EGameType::FPS>
{
    static constexpr ESpaceDimType           Dimension           = ESpaceDimType::Space2D;
    static constexpr bool                    bUseScene           = true;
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

/// @brief `(2.5D, MOBA)`: ECS + Scene(2.5D) + SpatialAccel(2.5D) + Deterministic FixedStep. ZERO WorldPartition.
template <>
struct TGameplayTraits<ESpaceDimType::Space2_5D, EGameType::MOBA>
{
    static constexpr ESpaceDimType           Dimension           = ESpaceDimType::Space2_5D;
    static constexpr bool                    bUseScene           = true;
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

/// @brief `(3D, OpenWorld)`: ECS + Scene(3D) + SpatialAccel(3D) + WorldPartition + LWC TileRebase.
template <>
struct TGameplayTraits<ESpaceDimType::Space3D, EGameType::OpenWorld>
{
    static constexpr ESpaceDimType           Dimension           = ESpaceDimType::Space3D;
    static constexpr bool                    bUseScene           = true;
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
    std::string          WorldName         = "World";
    EParentDestroyPolicy ParentDestroyPolicy = EParentDestroyPolicy::DetachChildren;
    double               LwcTileSize       = KDefaultLwcTileSize;
    double               LwcRebaseThreshold = KDefaultLwcMaxRelativeOffset * 0.5;
    double               LwcSnapCellSize   = 256.0;
    std::uint32_t        SpatialInitialCapacity = 256;
    float                SpatialLooseMargin = 0.25f;
    float                SpatialLookAhead   = 2.0f;
};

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
};

/// @brief Non-owning blackboard view passed to stage callbacks so systems access only enabled mechanisms.
struct FGameplayStageContext
{
    const FSimulationClock* Clock         = nullptr;
    IECSRegistry*           Registry      = nullptr;
    ISceneGraph*            Scene         = nullptr;
    ISpatialIndex*          SpatialIndex  = nullptr;
    IWorldPartitionSession* Partition     = nullptr;
    ISpatialLeaseSession*   LeaseSession  = nullptr;
    IPhysicsWorld*          Physics       = nullptr;
    INavWorld*              Navigation    = nullptr;
    IAIWorld*               AI            = nullptr;
    IAnimationWorld*        Animation     = nullptr;
    FWorldOriginTracker*    OriginTracker = nullptr;
    FTaskSystem*            Tasks         = nullptr;
};

using FGameplayStageCallback = TUniqueFunction<void(const FGameplayStageContext&)>;

/// @brief Composable Gameplay Framework template specialized by `<Dim, GameType>`.
///        Compiles away unselected mechanisms via `if constexpr` while guaranteeing R0-3/R1-10 teardown.
template <ESpaceDimType Dim, auto GameType, typename TTraits = TGameplayTraits<Dim, GameType>>
class FGameplayFramework
{
public:
    using FTraits     = TTraits;
    using FSpace      = TSpaceTraits<Dim>;
    using FTransformT = typename FSpace::FTransform;

    static_assert(FTraits::Dimension == Dim, "TGameplayTraits::Dimension must match FGameplayFramework Dim");
    static_assert(!FTraits::bUseWorldPartition || FTraits::bUseScene,
        "bUseWorldPartition requires bUseScene == true for entity materialization");

    FGameplayFramework() = default;
    ~FGameplayFramework() { Shutdown(); }

    FGameplayFramework(const FGameplayFramework&) = delete;
    FGameplayFramework& operator=(const FGameplayFramework&) = delete;

    /// @brief Acquires ONLY the services enabled by `TTraits`, creates mechanism instances, and wires bridges.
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
        OriginTracker.Configure(FTraits::DefaultLwcPolicy, FTraits::DefaultRebaseAxes,
            Desc.LwcTileSize, Desc.LwcRebaseThreshold, Desc.LwcSnapCellSize);
        Clock               = {};
        Clock.FixedDeltaTime = FTraits::DefaultFixedDt;
        (void)Registry->SetSingleton<FWorldOriginState>(OriginTracker.GetState());
        (void)Registry->SetSingleton<FSimulationClock>(Clock);

        // 3. Scene Graph (optional via Traits::bUseScene).
        if constexpr (FTraits::bUseScene)
        {
            SceneLease = Services.Acquire<ISceneService>();
            if (!SceneLease) { Shutdown(); return false; }
            FSceneGraphDesc SDesc{};
            SDesc.Name                = Desc.WorldName + ".Scene";
            SDesc.Dimension           = Dim;
            SDesc.ParentDestroyPolicy = Desc.ParentDestroyPolicy;
            Scene = SceneLease->CreateGraph(*Registry, SDesc);
            if (Scene == nullptr) { Shutdown(); return false; }
        }

        // 4. SpatialAccel (optional via Traits::bUseSpatialAccel).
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

            if constexpr (FTraits::bUseScene)
            {
                SpatialBridge.Bind(*Registry, *SpatialIndex);
            }
        }

        // 5. WorldPartition + Async Streaming Bridge (optional via Traits::bUseWorldPartition).
        if constexpr (FTraits::bUseWorldPartition)
        {
            PartitionLease = Services.Acquire<IWorldPartitionFactory>();
            if (!PartitionLease) { Shutdown(); return false; }
            Partition = PartitionLease->CreateSession(Desc.WorldName + ".Partition");
            if (Partition == nullptr) { Shutdown(); return false; }

            AsyncLease = Services.Acquire<IAsyncRuntime>();
            const bool bUseAsync = static_cast<bool>(AsyncLease);
            StreamingBridge = std::make_unique<TPartitionStreamingBridge<Dim>>();
            if (!StreamingBridge->Initialize(*Registry, *Scene, *Partition, bUseAsync))
            {
                Shutdown();
                return false;
            }
        }

        // 6. Authoring SpatialLease (optional via Traits::bUseSpatialLease).
        if constexpr (FTraits::bUseSpatialLease)
        {
            LeaseServiceLease = Services.Acquire<ISpatialLeaseService>();
            if (!LeaseServiceLease) { Shutdown(); return false; }
            LeaseSession = LeaseServiceLease->CreateSession(Desc.WorldName + ".Lease");
            if (LeaseSession == nullptr) { Shutdown(); return false; }
        }

        // 7. Reserved future mechanisms (acquired ONLY if project enables them and installs an impl).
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

        OriginCursor    = OriginTracker.GetLatestEventSequence();
        FixedAccumulator = 0.0;
        bInitialized    = true;
        return true;
    }

    /// @brief Strict reverse-order teardown: stops async streams -> destroys instances -> releases leases.
    void Shutdown() noexcept
    {
        for (auto& StageList : CustomStageHooks)
        {
            StageList.clear();
        }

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
            if constexpr (FTraits::bUseScene)
            {
                SpatialBridge.Unbind();
            }
            if (SpatialIndex != nullptr && SpatialLease) { (void)SpatialLease->DestroyIndex(SpatialIndex); }
            SpatialIndex = nullptr;
            SpatialLease.Reset();
        }
        if constexpr (FTraits::bUseScene)
        {
            if (Scene != nullptr && SceneLease) { (void)SceneLease->DestroyGraph(Scene); }
            Scene = nullptr;
            SceneLease.Reset();
        }
        if (Registry != nullptr && EcsLease)
        {
            (void)EcsLease->DestroyRegistry(Registry);
        }
        Registry = nullptr;
        EcsLease.Reset();

        bInitialized = false;
    }

    [[nodiscard]] bool IsInitialized() const noexcept { return bInitialized; }

    /// @brief Registers a project-defined callback into any pipeline stage.
    void AddStageHook(EGameplayStage Stage, FGameplayStageCallback Callback)
    {
        const std::size_t Idx = static_cast<std::size_t>(Stage);
        if (Idx < CustomStageHooks.size() && Callback)
        {
            CustomStageHooks[Idx].push_back(std::move(Callback));
        }
    }

    /// @brief Executes one complete composable frame across all 5 standard stages.
    void Tick(const FGameplayFrameParams& Params)
    {
        if (!bInitialized) { return; }

        const double SafeDt = (std::isfinite(Params.DeltaTime) && Params.DeltaTime >= 0.0) ? Params.DeltaTime : 0.0;
        Clock.FrameNumber    = Params.FrameNumber;
        Clock.DeltaTime      = SafeDt;
        Clock.ElapsedTime   += SafeDt;
        Clock.FixedStepCount = 0;

        Registry->BeginFrame(Params.FrameNumber);

        // ── Stage 0: PreSimulation (LWC Origin, Rebase propagation, WorldPartition streaming) ──
        if (OriginTracker.Update(Params.FocusWorldPos))
        {
            std::vector<FWorldOriginRebaseEvent> Events;
            bool bOverflowed = false;
            if (OriginTracker.ReadRebaseEvents(OriginCursor, Events, &bOverflowed) > 0)
            {
                FVec3d TotalDelta{};
                for (const FWorldOriginRebaseEvent& Ev : Events) { TotalDelta += Ev.Delta; }
                if constexpr (FTraits::bUseSpatialAccel && FTraits::bUseScene)
                {
                    SpatialBridge.ApplyOriginRebase(TotalDelta, bOverflowed);
                }
                else if constexpr (FTraits::bUseSpatialAccel)
                {
                    (void)SpatialIndex->ShiftOrigin(TotalDelta);
                }
                if constexpr (FTraits::bUsePhysics)    { (void)PhysicsWorld->ShiftOrigin(TotalDelta); }
                if constexpr (FTraits::bUseNavigation) { (void)NavWorld->ShiftOrigin(TotalDelta); }
            }
        }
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
        RunStageHooks(EGameplayStage::PreSimulation, Params.Tasks);

        // ── Stage 1: FixedSimulation (deterministic fixed-step accumulator for FPS / MOBA / Physics) ──
        if constexpr (FTraits::bUseFixedStep || FTraits::bUsePhysics)
        {
            FixedAccumulator += SafeDt;
            const double StepDt = (Clock.FixedDeltaTime > 0.0) ? Clock.FixedDeltaTime : (1.0 / 60.0);
            constexpr std::uint32_t KMaxSubSteps = 8;
            while (FixedAccumulator + 1e-9 >= StepDt && Clock.FixedStepCount < KMaxSubSteps)
            {
                FixedAccumulator -= StepDt;
                ++Clock.FixedStepCount;
                (void)Registry->SetSingleton<FSimulationClock>(Clock);
                if constexpr (FTraits::bUsePhysics)
                {
                    PhysicsWorld->Step(StepDt);
                }
                RunStageHooks(EGameplayStage::FixedSimulation, Params.Tasks);
            }
        }
        else
        {
            RunStageHooks(EGameplayStage::FixedSimulation, Params.Tasks);
        }

        // ── Stage 2: Simulation (AI, Navigation, Animation, project gameplay systems) ───────────
        if constexpr (FTraits::bUseAI)         { AIWorld->Tick(Clock); }
        if constexpr (FTraits::bUseNavigation) { NavWorld->Update(SafeDt); }
        if constexpr (FTraits::bUseAnimation)  { AnimWorld->Evaluate(Clock); }
        RunStageHooks(EGameplayStage::Simulation, Params.Tasks);

        // ── Stage 3: PostSimulation (Scene hierarchy transform propagation -> SpatialAccel sync) ──
        if constexpr (FTraits::bUseScene)
        {
            Scene->PropagateTransforms(OriginTracker.GetState(), Params.Tasks);
        }
        if constexpr (FTraits::bUseSpatialAccel && FTraits::bUseScene)
        {
            SpatialBridge.SyncFromRegistry();
        }
        RunStageHooks(EGameplayStage::PostSimulation, Params.Tasks);

        // ── Stage 4: Extraction (read-only render/audio/net snapshot hooks) ─────────────────────
        RunStageHooks(EGameplayStage::Extraction, Params.Tasks);
    }

    // ── Snapshot Extraction Convenience (uses SpatialAccel when enabled, falls back to Scene) ───

    void ExtractSnapshotInBox(const FAabb3& RelativeQueryBox, std::vector<FSceneSnapshotItem>& OutItems) const
    {
        OutItems.clear();
        if constexpr (!FTraits::bUseScene) { return; }
        if constexpr (FTraits::bUseSpatialAccel)
        {
            std::vector<std::uint64_t> RawIds;
            SpatialIndex->QueryAabb(RelativeQueryBox, RawIds);
            std::vector<FEntity> Candidates;
            Candidates.reserve(RawIds.size());
            for (const std::uint64_t Packed : RawIds) { Candidates.push_back(FEntity::Unpack(Packed)); }
            Scene->ExtractSnapshotForEntities(Candidates, OutItems);
        }
        else
        {
            Scene->ExtractSnapshotInBox(RelativeQueryBox, OutItems);
        }
    }

    void ExtractSnapshotInFrustum(const FFrustum& Frustum, std::vector<FSceneSnapshotItem>& OutItems) const
    {
        OutItems.clear();
        if constexpr (!FTraits::bUseScene || !FTraits::bUseSpatialAccel) { return; }
        std::vector<std::uint64_t> RawIds;
        SpatialIndex->QueryFrustum(Frustum, RawIds);
        std::vector<FEntity> Candidates;
        Candidates.reserve(RawIds.size());
        for (const std::uint64_t Packed : RawIds) { Candidates.push_back(FEntity::Unpack(Packed)); }
        Scene->ExtractSnapshotForEntities(Candidates, OutItems);
    }

    // ── Direct Typed Accessors (available based on TTraits) ───────────────────────────────────

    [[nodiscard]] IECSRegistry&            GetRegistry() noexcept { return *Registry; }
    [[nodiscard]] const IECSRegistry&      GetRegistry() const noexcept { return *Registry; }
    [[nodiscard]] FWorldOriginTracker&     GetOriginTracker() noexcept { return OriginTracker; }
    [[nodiscard]] const FWorldOriginTracker& GetOriginTracker() const noexcept { return OriginTracker; }
    [[nodiscard]] const FSimulationClock&  GetClock() const noexcept { return Clock; }

    [[nodiscard]] ISceneGraph*             GetScene() noexcept { return Scene; }
    [[nodiscard]] const ISceneGraph*       GetScene() const noexcept { return Scene; }
    [[nodiscard]] ISpatialIndex*           GetSpatialIndex() noexcept { return SpatialIndex; }
    [[nodiscard]] const ISpatialIndex*     GetSpatialIndex() const noexcept { return SpatialIndex; }
    [[nodiscard]] FSceneSpatialBridge&     GetSpatialBridge() noexcept { return SpatialBridge; }
    [[nodiscard]] IWorldPartitionSession*  GetPartition() noexcept { return Partition; }
    [[nodiscard]] const IWorldPartitionSession* GetPartition() const noexcept { return Partition; }
    [[nodiscard]] TPartitionStreamingBridge<Dim>* GetStreamingBridge() noexcept { return StreamingBridge.get(); }
    [[nodiscard]] ISpatialLeaseSession*    GetLeaseSession() noexcept { return LeaseSession; }
    [[nodiscard]] IPhysicsWorld*           GetPhysics() noexcept { return PhysicsWorld; }
    [[nodiscard]] INavWorld*               GetNavigation() noexcept { return NavWorld; }
    [[nodiscard]] IAIWorld*                GetAI() noexcept { return AIWorld; }
    [[nodiscard]] IAnimationWorld*         GetAnimation() noexcept { return AnimWorld; }

private:
    void RunStageHooks(EGameplayStage Stage, FTaskSystem* Tasks)
    {
        auto& List = CustomStageHooks[static_cast<std::size_t>(Stage)];
        if (List.empty()) { return; }

        FGameplayStageContext Ctx{};
        Ctx.Clock         = &Clock;
        Ctx.Registry      = Registry;
        Ctx.Scene         = Scene;
        Ctx.SpatialIndex  = SpatialIndex;
        Ctx.Partition     = Partition;
        Ctx.LeaseSession  = LeaseSession;
        Ctx.Physics       = PhysicsWorld;
        Ctx.Navigation    = NavWorld;
        Ctx.AI            = AIWorld;
        Ctx.Animation     = AnimWorld;
        Ctx.OriginTracker = &OriginTracker;
        Ctx.Tasks         = Tasks;

        for (FGameplayStageCallback& Hook : List)
        {
            if (Hook) { Hook(Ctx); }
        }
    }

    FGameplayFrameworkDesc Desc{};
    bool                   bInitialized     = false;
    FSimulationClock       Clock{};
    double                 FixedAccumulator = 0.0;
    FWorldOriginTracker    OriginTracker{};
    std::uint64_t          OriginCursor     = 0;

    // Leases held in strict dependency order; released in reverse order inside Shutdown().
    TServiceLease<IECSService>             EcsLease;
    TServiceLease<ISceneService>           SceneLease;
    TServiceLease<ISpatialAccelService>    SpatialLease;
    TServiceLease<IWorldPartitionFactory>  PartitionLease;
    TServiceLease<IAsyncRuntime>           AsyncLease;
    TServiceLease<ISpatialLeaseService>    LeaseServiceLease;
    TServiceLease<IPhysicsService>         PhysicsLease;
    TServiceLease<INavigationService>      NavLease;
    TServiceLease<IAIService>              AILease;
    TServiceLease<IAnimationService>       AnimLease;

    IECSRegistry*                                      Registry     = nullptr;
    ISceneGraph*                                       Scene        = nullptr;
    ISpatialIndex*                                     SpatialIndex = nullptr;
    FSceneSpatialBridge                                SpatialBridge;
    IWorldPartitionSession*                            Partition    = nullptr;
    std::unique_ptr<TPartitionStreamingBridge<Dim>>    StreamingBridge;
    ISpatialLeaseSession*                              LeaseSession = nullptr;
    IPhysicsWorld*                                     PhysicsWorld = nullptr;
    INavWorld*                                         NavWorld     = nullptr;
    IAIWorld*                                          AIWorld      = nullptr;
    IAnimationWorld*                                   AnimWorld    = nullptr;

    std::array<std::vector<FGameplayStageCallback>, static_cast<std::size_t>(EGameplayStage::Count)> CustomStageHooks;
};

} // namespace Maho
