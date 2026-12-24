// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief ClassicRTS project-side Gameplay & Render Framework specializations, ECS components,
///        isometric projection helpers, and gameplay->render frame extraction packet.
#pragma once

#include <GameplayFramework/GameplayFramework.h>
#include <RenderFramework/RenderFramework.h>

#include <cmath>
#include <cstdint>
#include <string>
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
    static constexpr Maho::ESpaceDimType           Dimension         = Maho::ESpaceDimType::Space2_5D;
    static constexpr bool                          bUseSpatialAccel  = true;
    static constexpr bool                          bUseWorldPartition = false;
    static constexpr bool                          bUseSpatialLease  = false;
    static constexpr bool                          bUsePhysics       = false;
    static constexpr bool                          bUseNavigation    = false;
    static constexpr bool                          bUseAI            = false;
    static constexpr bool                          bUseAnimation     = false;
    static constexpr Maho::ELwcPolicyType          DefaultLwcPolicy  = Maho::ELwcPolicyType::Disabled;
    static constexpr Maho::ERebaseAxisMaskType     DefaultRebaseAxes = Maho::ERebaseAxisMaskType::None;
    static constexpr Maho::EPartitionAxisPlaneType DefaultAxisPlane  = Maho::EPartitionAxisPlaneType::XY_Floor;
    static constexpr double                        DefaultFixedDt    = 1.0 / 30.0;
    static constexpr bool                          bUseFixedStep     = true;
};

/// @brief Render specialization: Isometric 2.5D Canvas (RHI + RDG + ShaderCompiler + WindowSurface,
///        no 3D depth buffer, no Material plugin overhead, prefers direct swapchain / crisp 2D).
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

// ── 3. Isometric Grid Constants & Projection Helpers ─────────────────────────────────────────────

inline constexpr std::uint32_t KMapCols       = 32u;
inline constexpr std::uint32_t KMapRows       = 32u;
inline constexpr float         KTileHalfWidth = 32.0f; ///< 64px wide isometric diamond
inline constexpr float         KTileHalfHeight = 16.0f; ///< 32px tall isometric diamond (classic 2:1 isometric ratio)
inline constexpr float         KSidebarWidth  = 240.0f;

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
        const float Dx = GridX - CenterGridX;
        const float Dy = GridY - CenterGridY;
        const float IsoX = (Dx - Dy) * KTileHalfWidth * Zoom;
        const float IsoY = (Dx + Dy) * KTileHalfHeight * Zoom;
        return FScreenPoint{ PlayAreaWidth() * 0.5f + IsoX, ViewportH * 0.5f + IsoY };
    }

    [[nodiscard]] FGridPoint ScreenToGrid(float ScreenX, float ScreenY) const noexcept
    {
        const float IsoX = ScreenX - PlayAreaWidth() * 0.5f;
        const float IsoY = ScreenY - ViewportH * 0.5f;
        const float HalfW = (KTileHalfWidth * Zoom > 1e-4f) ? (KTileHalfWidth * Zoom) : 1.0f;
        const float HalfH = (KTileHalfHeight * Zoom > 1e-4f) ? (KTileHalfHeight * Zoom) : 1.0f;
        const float A = IsoX / HalfW; // Dx - Dy
        const float B = IsoY / HalfH; // Dx + Dy
        return FGridPoint{ CenterGridX + 0.5f * (A + B), CenterGridY + 0.5f * (B - A) };
    }
};

// ── 4. Project-Owned ECS Components (Zero Engine Coupling) ───────────────────────────────────────

enum class ERTSUnitKind : std::uint8_t
{
    ConstructionYard = 0,
    PowerPlant       = 1,
    OreRefinery      = 2,
    WarFactory       = 3,
    Infantry         = 4,
    LightTank        = 5,
    Harvester        = 6,
};

enum class ERTSTileTerrain : std::uint8_t
{
    Grass = 0,
    Ore   = 1,
    Water = 2,
    Road  = 3,
};

struct FRTSUnitIdentityComp
{
    ERTSUnitKind  Kind      = ERTSUnitKind::LightTank;
    std::uint8_t  FactionId = 0u; ///< 0 = Player (Allied Blue), 1 = AI (Soviet Red)
    bool          bBuilding = false;
    std::uint8_t  Footprint = 1u; ///< Grid cells per side (buildings = 2, units = 1)
};

struct FRTSGridTransformComp
{
    float GridX  = 0.0f;
    float GridY  = 0.0f;
    float Height = 0.0f;
    float Facing = 0.0f; ///< Radians
};

struct FRTSLocomotionComp
{
    float TargetGridX = 0.0f;
    float TargetGridY = 0.0f;
    float SpeedCellsPerSec = 3.5f;
    bool  bHasOrder   = false;
};

struct FRTSHealthComp
{
    float Current = 100.0f;
    float Max     = 100.0f;
};

struct FRTSSelectionComp
{
    bool bSelected = false;
};

struct FRTSWeaponComp
{
    float RangeCells   = 5.0f;
    float Damage       = 14.0f;
    float CooldownSec  = 1.0f;
    float CooldownLeft = 0.0f;
};

struct FRTSHarvesterComp
{
    float Cargo     = 0.0f;
    float MaxCargo  = 400.0f;
    bool  bReturning = false;
};

struct FRTSBoundsComp
{
    Maho::FAabb3 Bounds{};
};

// ── 5. Gameplay <-> Render Decoupled Snapshot Packet ─────────────────────────────────────────────

struct FRTSRenderEntityInstance
{
    Maho::FEntity   Entity{};
    ERTSUnitKind    Kind      = ERTSUnitKind::LightTank;
    std::uint8_t    FactionId = 0u;
    bool            bBuilding = false;
    bool            bSelected = false;
    std::uint8_t    Footprint = 1u;
    float           GridX     = 0.0f;
    float           GridY     = 0.0f;
    float           Facing    = 0.0f;
    float           HpRatio   = 1.0f;
};

struct FRTSProjectileTrace
{
    float FromGridX = 0.0f;
    float FromGridY = 0.0f;
    float ToGridX   = 0.0f;
    float ToGridY   = 0.0f;
    float LifeRatio = 1.0f;
    std::uint8_t FactionId = 0u;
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
    std::int32_t  Credits         = 2500;
    std::int32_t  PowerProduced   = 100;
    std::int32_t  PowerConsumed   = 40;
    std::uint32_t SelectedCount   = 0u;
    std::uint32_t PlayerUnitCount = 0u;
    std::uint32_t EnemyUnitCount  = 0u;
    std::uint64_t SimTick         = 0u;
    float         BuildProgress   = 0.0f;
    std::string   ActiveBuildName;
};

// ── 6. Per-Frame Commands Fed From Host Input / UI Into Gameplay Features ────────────────────────

enum class ERTSBuildRequest : std::uint8_t
{
    None       = 0,
    PowerPlant = 1,
    Infantry   = 2,
    LightTank  = 3,
    Harvester  = 4,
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
    float                OrderGridX        = 0.0f;
    float                OrderGridY        = 0.0f;
    ERTSBuildRequest     BuildRequest      = ERTSBuildRequest::None;
    FRTSBoxSelectOverlay LiveBoxSelect{};

    // Output flags raised during Gameplay tick so host can trigger Audio SFX
    bool                 bMovedEvent       = false;
    bool                 bFiredEvent       = false;
    bool                 bBuiltEvent       = false;
    FRTSRenderPacket*    OutRenderPacket   = nullptr;
};

} // namespace ClassicRTS
