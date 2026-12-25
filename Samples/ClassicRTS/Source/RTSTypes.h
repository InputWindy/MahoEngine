// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief ClassicRTS Layer 5 -> Layer 3 POD types, Gameplay/Render Framework specializations,
///        dense `uint16_t` catalog handles, orthogonal static/mobile ECS components (`CComponent`),
///        isometric projection helpers, and decoupled render snapshot packets.
#pragma once

#include <GameplayFramework/GameplayFramework.h>
#include <RenderFramework/RenderFramework.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>

namespace ClassicRTS
{

// ── 1. Project-Defined Archetype & Profile Enums (Zero Engine Header Edits!) ─────────────────────

enum class ERTSGameType : std::uint16_t
{
    ClassicRTS = 1,
};

enum class ERTSRenderProfile : std::uint16_t
{
    IsometricRTS = 1,
};

} // namespace ClassicRTS

// ── 2. Compile-Time Traits Specializations ───────────────────────────────────────────────────────

/// @brief Gameplay specialization: 2.5D + ECS + SpatialAccel + 30 Hz Deterministic FixedStep.
///        WorldPartition / SpatialLease / Physics / Navigation / AI / Animation are compiled OUT.
template <>
struct Maho::TGameplayTraits<Maho::ESpaceDimType::Space2_5D, ClassicRTS::ERTSGameType::ClassicRTS>
{
    static constexpr Maho::ESpaceDimType           Dimension          = Maho::ESpaceDimType::Space2_5D;
    static constexpr bool                          bUseSpatialAccel   = true;
    static constexpr bool                          bUseWorldPartition = false;
    static constexpr bool                          bUseSpatialLease   = false;
    static constexpr bool                          bUsePhysics        = false;
    static constexpr bool                          bUseNavigation     = false;
    static constexpr bool                          bUseAI             = false;
    static constexpr bool                          bUseAnimation      = false;
    static constexpr Maho::ELwcPolicyType          DefaultLwcPolicy   = Maho::ELwcPolicyType::Disabled;
    static constexpr Maho::ERebaseAxisMaskType     DefaultRebaseAxes  = Maho::ERebaseAxisMaskType::None;
    static constexpr Maho::EPartitionAxisPlaneType DefaultAxisPlane   = Maho::EPartitionAxisPlaneType::XY_Floor;
    static constexpr double                        DefaultFixedDt     = 1.0 / 30.0;
    static constexpr bool                          bUseFixedStep      = true;
};

/// @brief Render specialization: Isometric 2.5D Canvas (RHI + RDG + ShaderCompiler + WindowSurface,
///        no 3D depth buffer, no Material plugin overhead, prefers tile transient crisp 2D).
template <>
struct Maho::TRenderTraits<ClassicRTS::ERTSRenderProfile::IsometricRTS>
{
    static constexpr bool                  bUseWindowSurface         = true;
    static constexpr bool                  bUseMaterial              = false;
    static constexpr bool                  bUseShaderCompiler        = true;
    static constexpr std::size_t           DefaultFramesInFlight     = 2;
    static constexpr bool                  bUseReverseZ              = false;
    static constexpr Maho::ERHIFormat      ColorFormat               = Maho::ERHIFormat::R8G8B8A8_UNorm;
    static constexpr Maho::ERHIFormat      DepthFormat               = Maho::ERHIFormat::Unknown;
    static constexpr Maho::ERHISampleCount SampleCount               = Maho::ERHISampleCount::Count1;
    static constexpr bool                  bUseGpuTimings            = false;
    static constexpr bool                  bRequireBindless          = false;
    static constexpr bool                  bRequireTimelineSemaphore = false;
    static constexpr bool                  bRequireAsyncCompute      = false;
    static constexpr bool                  bRequireMultiDrawIndirect = false;
    static constexpr bool                  bRequireMeshShaders       = false;
    static constexpr bool                  bRequireRayTracing        = false;
    static constexpr bool                  bPreferBindless           = false;
    static constexpr bool                  bPreferAsyncCompute       = false;
    static constexpr bool                  bPreferDirectSwapchain    = false;
    static constexpr bool                  bPreferTileTransient      = true;
    static constexpr bool                  bPreferMultiDrawIndirect  = false;
    static constexpr bool                  bPreferMeshShaders        = false;
    static constexpr bool                  bPreferRayTracing         = false;
};

namespace ClassicRTS
{

using FRTSGameplayFramework = Maho::TGameplayFramework<
    Maho::ESpaceDimType::Space2_5D,
    ERTSGameType::ClassicRTS>;

using FRTSRenderFramework = Maho::TRenderFramework<ERTSRenderProfile::IsometricRTS>;

// ── 3. Isometric Grid Constants & Dense Catalog Handles ──────────────────────────────────────────

inline constexpr std::uint32_t KMapCols        = 32u;
inline constexpr std::uint32_t KMapRows        = 32u;
inline constexpr float         KTileHalfWidth  = 32.0f; ///< 64px wide isometric diamond
inline constexpr float         KTileHalfHeight = 16.0f; ///< 32px tall isometric diamond (classic 2:1 isometric ratio)
inline constexpr float         KSidebarWidth   = 240.0f;
inline constexpr std::uint8_t  KMaxFactions    = 8u;
inline constexpr std::uint16_t KInvalidHandle  = 0xFFFFu;

using FArchetypeHandle  = std::uint16_t;
using FWeaponHandle     = std::uint16_t;
using FProjectileHandle = std::uint16_t;
using FWarheadHandle    = std::uint16_t;
using FTerrainHandle    = std::uint16_t;

enum class ERTSArmorType : std::uint8_t
{
    None = 0,
    Flak,
    Plate,
    Light,
    Medium,
    Heavy,
    Wood,
    Steel,
    Concrete,
    Count
};
inline constexpr std::size_t KArmorTypeCount = static_cast<std::size_t>(ERTSArmorType::Count);

enum class ERTSSpeedType : std::uint8_t
{
    Foot = 0,
    Wheel,
    Track,
    Hover,
    Air,
    Count
};
inline constexpr std::size_t KSpeedTypeCount = static_cast<std::size_t>(ERTSSpeedType::Count);

enum class ERTSLocomotorType : std::uint8_t
{
    None = 0,
    Foot,
    Drive,
    Hover,
    Fly,
    Jumpjet,
};

enum class ERTSProjectileKind : std::uint8_t
{
    Hitscan = 0,
    Ballistic,
    Missile,
    Beam,
};

enum class ERTSBuildCategory : std::uint8_t
{
    Building = 0,
    Defense,
    Infantry,
    Vehicle,
};

enum class ERTSUnitKind : std::uint8_t
{
    ConstructionYard = 0,
    PowerPlant       = 1,
    OreRefinery      = 2,
    WarFactory       = 3,
    Infantry         = 4,
    LightTank        = 5,
    Harvester        = 6,
    PrismTower       = 7,
    RocketBuggy      = 8,
};

enum class ERTSTileTerrain : std::uint8_t
{
    Grass = 0,
    Ore   = 1,
    Water = 2,
    Road  = 3,
    Count = 4,
};

enum class ERTSOrderType : std::uint8_t
{
    Idle = 0,
    Move,
    AttackMove,
    AttackTarget,
    Patrol,
    Stop,
    Hold,
    Harvest,
    Guard,
};

enum class ERTSCursorAction : std::uint8_t
{
    None = 0,
    Select,
    Move,
    Attack,
    AttackMove,
    Harvest,
    EnterDock,
    NoMove,
};

struct FScreenPoint
{
    float X = 0.0f;
    float Y = 0.0f;
};

struct FGridPoint
{
    float X = 0.0f;
    float Y = 0.0f;
};

struct FRTSCameraState
{
    float CenterGridX = 10.0f;
    float CenterGridY = 10.0f;
    float Zoom        = 1.0f;
    float ViewportW   = 1280.0f;
    float ViewportH   = 720.0f;

    [[nodiscard]] float PlayAreaWidth() const noexcept
    {
        return (ViewportW > KSidebarWidth + 64.0f) ? (ViewportW - KSidebarWidth) : ViewportW;
    }

    [[nodiscard]] FScreenPoint GridToScreen(float GridX, float GridY) const noexcept
    {
        const float Dx   = GridX - CenterGridX;
        const float Dy   = GridY - CenterGridY;
        const float IsoX = (Dx - Dy) * KTileHalfWidth * Zoom;
        const float IsoY = (Dx + Dy) * KTileHalfHeight * Zoom;
        return FScreenPoint{ PlayAreaWidth() * 0.5f + IsoX, ViewportH * 0.5f + IsoY };
    }

    [[nodiscard]] FGridPoint ScreenToGrid(float ScreenX, float ScreenY) const noexcept
    {
        const float IsoX  = ScreenX - PlayAreaWidth() * 0.5f;
        const float IsoY  = ScreenY - ViewportH * 0.5f;
        const float HalfW = (KTileHalfWidth * Zoom > 1e-4f) ? (KTileHalfWidth * Zoom) : 1.0f;
        const float HalfH = (KTileHalfHeight * Zoom > 1e-4f) ? (KTileHalfHeight * Zoom) : 1.0f;
        const float A     = IsoX / HalfW;
        const float B     = IsoY / HalfH;
        return FGridPoint{ CenterGridX + 0.5f * (A + B), CenterGridY + 0.5f * (B - A) };
    }
};

// ── 4. Fixed-Capacity Inline Ring Queue (Strictly `trivially_copyable` for POD ECS Components) ───

template <typename T, std::size_t N>
    requires std::is_trivially_copyable_v<T>
struct TInlineQueue
{
    static constexpr std::size_t KCapacity = N;

    std::array<T, N> Items{};
    std::uint8_t     Head  = 0u;
    std::uint8_t     Count = 0u;

    [[nodiscard]] constexpr bool Empty() const noexcept { return Count == 0u; }
    [[nodiscard]] constexpr bool Full() const noexcept { return Count >= N; }
    [[nodiscard]] constexpr std::size_t Size() const noexcept { return Count; }

    constexpr void Clear() noexcept
    {
        Head  = 0u;
        Count = 0u;
    }

    constexpr bool Push(const T& Value) noexcept
    {
        if (Count >= N) { return false; }
        const std::size_t Tail = (static_cast<std::size_t>(Head) + Count) % N;
        Items[Tail] = Value;
        ++Count;
        return true;
    }

    constexpr const T* Front() const noexcept
    {
        return (Count > 0u) ? &Items[Head] : nullptr;
    }

    constexpr T* Front() noexcept
    {
        return (Count > 0u) ? &Items[Head] : nullptr;
    }

    constexpr bool Pop() noexcept
    {
        if (Count == 0u) { return false; }
        Head = static_cast<std::uint8_t>((static_cast<std::size_t>(Head) + 1u) % N);
        --Count;
        return true;
    }
};

// ── 5. Layer 3 Pure-POD Orthogonal ECS Components (Static vs Mobile Archetype Separation) ────────

/// @brief Core identity shared by every combatant/structure (dense `ArchetypeHandle` into Catalog).
struct FIdentityComp
{
    FArchetypeHandle Archetype   = KInvalidHandle;
    ERTSUnitKind     Kind        = ERTSUnitKind::LightTank;
    std::uint8_t     FactionId   = 0u;
    std::uint8_t     Footprint   = 1u;
    std::uint8_t     bBuilding   = 0u;
    std::uint8_t     SightRadius = 6u;
    std::uint16_t    ControlMask = 0u; ///< Bitmask of player control groups 0..9
};

/// @brief Core 2.5D grid position + body orientation.
struct FTransformComp
{
    float GridX  = 0.0f;
    float GridY  = 0.0f;
    float Height = 0.0f;
    float Facing = 0.0f; ///< Body yaw in radians
};

/// @brief Core health & armor classification for Warhead[Verses] resolution.
struct FHealthArmorComp
{
    float         Current = 100.0f;
    float         Max     = 100.0f;
    ERTSArmorType Armor   = ERTSArmorType::None;
    std::uint8_t  bDead   = 0u;
    std::uint16_t Pad     = 0u;
};

/// @brief Spatial acceleration bounding box (synchronized via sparse `TSpatialSyncBridge`).
struct FSpatialBoundsComp
{
    Maho::FAabb3 Bounds{};
};

/// @brief Selection state for UI/command targeting.
struct FSelectableComp
{
    std::uint8_t bSelected = 0u;
    std::uint8_t Pad[3]{};
};

/// @brief Single deterministic tactical order entry.
struct FRTSOrder
{
    ERTSOrderType Type        = ERTSOrderType::Idle;
    std::uint8_t  Pad[3]{};
    float         TargetX     = 0.0f;
    float         TargetY     = 0.0f;
    Maho::FEntity TargetEntity{};
    float         PatrolOriginX = 0.0f;
    float         PatrolOriginY = 0.0f;
};

/// @brief Mission & Shift-queued order stack (inline capacity 8, zero heap allocation).
struct FMissionComp
{
    FRTSOrder                  Active{};
    TInlineQueue<FRTSOrder, 8> Queue{};
    std::uint8_t               bHoldPosition = 0u;
    std::uint8_t               Pad[3]{};
};

/// @brief Safe `FEntity` handle dock lease replacing legacy RA2 raw-pointer `RadioClass` handshakes.
struct FDockLeaseComp
{
    Maho::FEntity Partner{};
    std::uint8_t  State = 0u; ///< 0 = None, 1 = Approaching, 2 = Docked, 3 = Unloading
    std::uint8_t  Pad[3]{};
};

// ── Mobile-Only Components (NEVER attached to static buildings -> `WithChanged` skips all buildings) ──

/// @brief Mobile locomotion state with base strategy + optional temporary override slot.
struct FLocomotionComp
{
    ERTSLocomotorType BaseType           = ERTSLocomotorType::Drive;
    ERTSLocomotorType OverrideType       = ERTSLocomotorType::None;
    ERTSSpeedType     SpeedType          = ERTSSpeedType::Track;
    std::uint8_t      bHasMoveGoal       = 0u;
    float             BaseSpeed          = 3.0f;
    float             TurnRate           = 5.0f;
    float             GoalX              = 0.0f;
    float             GoalY              = 0.0f;
    float             OverrideTimerSec   = 0.0f;
};

/// @brief Fixed-capacity waypoint buffer for mobile units (populated in M2 direct / M3 A*+FlowField).
struct FPathComp
{
    std::array<FGridPoint, 8> Waypoints{};
    std::uint8_t              Count   = 0u;
    std::uint8_t              Cursor  = 0u;
    std::uint8_t              bDirty  = 0u;
    std::uint8_t              Pad     = 0u;
};

/// @brief Continuous 2D steering / separation velocity accumulator for mobile units.
struct FSteeringComp
{
    float VelX        = 0.0f;
    float VelY        = 0.0f;
    float RadiusCells = 0.42f;
};

// ── Combat, Veterancy, Production & Economy Components ──────────────────────────────────────────

/// @brief Primary + Secondary weapon slots and independent turret facing.
struct FWeaponRuntimeComp
{
    FWeaponHandle PrimaryWeapon    = KInvalidHandle;
    FWeaponHandle SecondaryWeapon  = KInvalidHandle;
    float         PrimaryCooldown  = 0.0f;
    float         SecondaryCooldown = 0.0f;
    float         TurretFacing     = 0.0f;
    float         TurretTurnRate   = 6.0f;
    Maho::FEntity LockedTarget{};
    std::uint8_t  bHasTurret       = 0u;
    std::uint8_t  BurstRemaining   = 0u;
    std::uint16_t Pad              = 0u;
};

/// @brief In-flight projectile entity (spawned via ECB by Weapon -> resolved on impact via Warhead).
struct FProjectileComp
{
    FProjectileHandle ProjectileDef = KInvalidHandle;
    FWarheadHandle    WarheadDef    = KInvalidHandle;
    Maho::FEntity     SourceEntity{};
    Maho::FEntity     TargetEntity{};
    std::uint8_t      SourceFaction = 0u;
    ERTSProjectileKind Kind         = ERTSProjectileKind::Ballistic;
    std::uint16_t     Pad           = 0u;
    float             Damage        = 0.0f;
    float             OriginX       = 0.0f;
    float             OriginY       = 0.0f;
    float             TargetX       = 0.0f;
    float             TargetY       = 0.0f;
    float             Speed         = 18.0f;
    float             Progress      = 0.0f; ///< 0..1 parametric flight progress
    float             TotalDistance = 1.0f;
    float             ArcHeight     = 0.0f;
    float             LifetimeSec   = 0.0f;
};

/// @brief Experience & star-rank promotion (0 = Rookie, 1 = Veteran, 2 = Elite).
struct FVeterancyComp
{
    float        Xp         = 0.0f;
    std::uint8_t Rank       = 0u;
    std::uint8_t KillCount  = 0u;
    std::uint16_t Pad       = 0u;
    float        DamageMult = 1.0f;
    float        RofMult    = 1.0f;
    float        ArmorMult  = 1.0f;
};

/// @brief Static building runtime state (power toggle, rally point, refinery marker).
struct FBuildingRuntimeComp
{
    std::int16_t PowerDelta     = 0;
    std::uint8_t bPowerEnabled  = 1u;
    std::uint8_t bIsRefinery    = 0u;
    std::uint8_t bIsPrimary     = 0u;
    std::uint8_t Pad[3]{};
    float        RallyX         = 0.0f;
    float        RallyY         = 0.0f;
};

/// @brief Active streaming production queue item (can live on a factory building or faction coordinator).
struct FProductionQueueComp
{
    FArchetypeHandle ActiveArchetype = KInvalidHandle;
    ERTSBuildCategory Category       = ERTSBuildCategory::Vehicle;
    std::uint8_t     bPaused         = 0u;
    float            ElapsedSec      = 0.0f;
    float            DurationSec     = 0.0f;
    std::int32_t     RemainingCost   = 0;
    std::int32_t     TotalCost       = 0;
};

/// @brief Harvester gathering loop state.
struct FHarvesterComp
{
    float        Cargo      = 0.0f;
    float        MaxCargo   = 400.0f;
    float        GatherRate = 90.0f;
    std::uint8_t bReturning = 0u;
    std::uint8_t Pad[3]{};
};

// Compile-time enforcement: every ECS component MUST satisfy Maho::CComponent (trivially copyable).
static_assert(Maho::CComponent<FIdentityComp>);
static_assert(Maho::CComponent<FTransformComp>);
static_assert(Maho::CComponent<FHealthArmorComp>);
static_assert(Maho::CComponent<FSpatialBoundsComp>);
static_assert(Maho::CComponent<FSelectableComp>);
static_assert(Maho::CComponent<FMissionComp>);
static_assert(Maho::CComponent<FDockLeaseComp>);
static_assert(Maho::CComponent<FLocomotionComp>);
static_assert(Maho::CComponent<FPathComp>);
static_assert(Maho::CComponent<FSteeringComp>);
static_assert(Maho::CComponent<FWeaponRuntimeComp>);
static_assert(Maho::CComponent<FProjectileComp>);
static_assert(Maho::CComponent<FVeterancyComp>);
static_assert(Maho::CComponent<FBuildingRuntimeComp>);
static_assert(Maho::CComponent<FProductionQueueComp>);
static_assert(Maho::CComponent<FHarvesterComp>);

// ── 6. Gameplay <-> Render Decoupled Snapshot Packet ─────────────────────────────────────────────

struct FRTSRenderEntityInstance
{
    Maho::FEntity    Entity{};
    FArchetypeHandle Archetype    = KInvalidHandle;
    ERTSUnitKind     Kind         = ERTSUnitKind::LightTank;
    std::uint8_t     FactionId    = 0u;
    bool             bBuilding    = false;
    bool             bSelected    = false;
    bool             bHasTurret   = false;
    std::uint8_t     Footprint    = 1u;
    std::uint8_t     VetRank      = 0u;
    float            GridX        = 0.0f;
    float            GridY        = 0.0f;
    float            Facing       = 0.0f;
    float            TurretFacing = 0.0f;
    float            HpRatio      = 1.0f;
};

struct FRTSProjectileTrace
{
    float              FromGridX = 0.0f;
    float              FromGridY = 0.0f;
    float              ToGridX   = 0.0f;
    float              ToGridY   = 0.0f;
    float              LifeRatio = 1.0f;
    std::uint8_t       FactionId = 0u;
    ERTSProjectileKind Kind      = ERTSProjectileKind::Ballistic;
};

struct FRTSBoxSelectOverlay
{
    bool  bActive = false;
    float StartX  = 0.0f;
    float StartY  = 0.0f;
    float EndX    = 0.0f;
    float EndY    = 0.0f;
};

/// @brief Read-only frame packet produced at the end of `FRTSGameplayFramework::Tick` and consumed
///        by every `IRenderFeature` inside `FRTSRenderFramework::RenderFrame`.
struct FRTSRenderPacket
{
    FRTSCameraState                       Camera{};
    std::uint32_t                         MapCols = KMapCols;
    std::uint32_t                         MapRows = KMapRows;
    std::vector<ERTSTileTerrain>          Tiles;
    std::vector<std::uint8_t>             FogMask; ///< 0 = shroud, 1 = explored, 2 = visible
    std::vector<FRTSRenderEntityInstance> Entities;
    std::vector<FRTSProjectileTrace>      Traces;
    FRTSBoxSelectOverlay                  BoxSelect{};

    // HUD summary
    std::int32_t     Credits         = 2500;
    std::int32_t     PowerProduced   = 100;
    std::int32_t     PowerConsumed   = 40;
    std::uint32_t    SelectedCount   = 0u;
    std::uint32_t    PlayerUnitCount = 0u;
    std::uint32_t    EnemyUnitCount  = 0u;
    std::uint64_t    SimTick         = 0u;
    float            BuildProgress   = 0.0f;
    std::string      ActiveBuildName;
    ERTSCursorAction HoverAction     = ERTSCursorAction::None;
};

// ── 7. Per-Frame Input/Command Envelope Fed From Host / UI / Script / Replay ─────────────────────

enum class ERTSBuildRequest : std::uint8_t
{
    None       = 0,
    PowerPlant = 1,
    Infantry   = 2,
    LightTank  = 3,
    Harvester  = 4,
    PrismTower = 5,
    RocketBuggy = 6,
};

struct FRTSGameplayFrameInput
{
    FRTSCameraState      Camera{};
    bool                 bLeftClickSelect  = false;
    float                ClickGridX        = 0.0f;
    float                ClickGridY        = 0.0f;
    bool                 bBoxSelectCommit  = false;
    float                BoxMinScreenX     = 0.0f;
    float                BoxMinScreenY     = 0.0f;
    float                BoxMaxScreenX     = 0.0f;
    float                BoxMaxScreenY     = 0.0f;
    bool                 bRightClickMove   = false;
    bool                 bShiftQueue       = false;
    float                OrderGridX        = 0.0f;
    float                OrderGridY        = 0.0f;
    float                HoverGridX        = -1.0f;
    float                HoverGridY        = -1.0f;
    ERTSBuildRequest     BuildRequest      = ERTSBuildRequest::None;
    FRTSBoxSelectOverlay LiveBoxSelect{};

    // Output flags raised during Gameplay tick so host can trigger Audio SFX
    bool                 bMovedEvent       = false;
    bool                 bFiredEvent       = false;
    bool                 bBuiltEvent       = false;
    FRTSRenderPacket*    OutRenderPacket   = nullptr;
};

} // namespace ClassicRTS
