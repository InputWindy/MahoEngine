// Copyright (c) 2026 Maho Engine contributors.
// Build-time pruning verification test:
//   - Links ONLY `ECS` + `SpatialAccel` (ZERO `WorldPartition`, ZERO `SpatialLease`, ZERO `Scene`!).
//   - Proves engine GameplayFramework owns ZERO hard-coded ECS components: every component below
//     (`FPos2D`, `FVel2D`, `FBoundsComp`, `FLayerComp`, `FTower2_5D`, `FCardComp`) is defined
//     purely on the project side and wired via `AddStageHook` + generic `TSpatialSyncBridge`.
//   - Instantiates `FGameplayFramework<ESpaceDimType::Space2D, EGameType::FPS>`,
//     `FGameplayFramework<ESpaceDimType::Space2_5D, EGameType::MOBA>`, and a project-defined
//     custom enum archetype `EMyProjectGameType::CardRoguelike` (without touching engine headers).
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <Runtime/Async/AsyncHost.h>
#include <Runtime/EngineBase.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace
{

enum class EMyProjectGameType : std::uint8_t
{
    CardRoguelike = 1,
};

// Project-owned ECS components (engine never hard-codes these!).
struct FPos2D
{
    double X = 0.0;
    double Y = 0.0;
};

struct FVel2D
{
    float Vx = 0.0f;
    float Vy = 0.0f;
};

struct FProjectBounds
{
    Maho::FAabb3 WorldAabb{};
};

struct FProjectLayer
{
    std::uint64_t LayerBits = 1ull;
};

struct FCardSort
{
    std::int32_t SortingLayer = 0;
    std::int32_t OrderInLayer = 0;
};

} // namespace

// Project-side specialization without modifying any engine header!
template <>
struct Maho::TGameplayTraits<Maho::ESpaceDimType::Space2D, EMyProjectGameType::CardRoguelike>
{
    static constexpr Maho::ESpaceDimType           Dimension          = Maho::ESpaceDimType::Space2D;
    static constexpr bool                          bUseSpatialAccel   = false; // Even SpatialAccel pruned!
    static constexpr bool                          bUseWorldPartition = false;
    static constexpr bool                          bUseSpatialLease   = false;
    static constexpr bool                          bUsePhysics        = false;
    static constexpr bool                          bUseNavigation     = false;
    static constexpr bool                          bUseAI             = false;
    static constexpr bool                          bUseAnimation      = false;
    static constexpr Maho::ELwcPolicyType          DefaultLwcPolicy   = Maho::ELwcPolicyType::Disabled;
    static constexpr Maho::ERebaseAxisMaskType     DefaultRebaseAxes  = Maho::ERebaseAxisMaskType::None;
    static constexpr Maho::EPartitionAxisPlaneType DefaultAxisPlane   = Maho::EPartitionAxisPlaneType::XY_2D;
    static constexpr double                        DefaultFixedDt     = 1.0 / 60.0;
    static constexpr bool                          bUseFixedStep      = false;
};

namespace
{

#define CHECK(Expr)                                                                                    \
    do                                                                                                 \
    {                                                                                                  \
        if (!(Expr))                                                                                   \
        {                                                                                              \
            std::fprintf(stderr, "GameplayPruned2DTests FAILED at line %d: %s\n", __LINE__, #Expr);    \
            return false;                                                                              \
        }                                                                                              \
    } while (false)

bool Near(float A, float B, float Eps = 1e-3f) noexcept { return std::abs(A - B) <= Eps; }

bool RunPrunedTests()
{
    using namespace Maho;

    // Verify WorldPartition & SpatialLease are NOT installed in this binary at all!
    CHECK(!GetWorldPartitionFactory());
    CHECK(!GetSpatialLeaseService());

    // 1. Canonical (2D, FPS) preset: ECS + SpatialAccel(2D) + FixedSimulation + project-owned components
    {
        FGameplayFramework<ESpaceDimType::Space2D, EGameType::FPS> Game;
        FGameplayFrameworkDesc Desc{};
        Desc.WorldName = "Arena2DFPS";
        CHECK(Game.Initialize(Desc));
        CHECK(Game.GetSpatialIndex() != nullptr);
        CHECK(Game.GetPartition() == nullptr);
        CHECK(Game.GetStreamingBridge() == nullptr);

        TSpatialSyncBridge<FProjectBounds> SpatialBridge;
        SpatialBridge.Bind(Game.GetRegistry(), *Game.GetSpatialIndex());

        std::uint32_t FixedTicks = 0;
        Game.AddStageHook(EGameplayStage::FixedSimulation, [&](const FGameplayStageContext& Ctx)
        {
            ++FixedTicks;
            Ctx.Registry->Query().ForEach([&](FPos2D& Pos, const FVel2D& Vel, FProjectBounds& B)
            {
                Pos.X += static_cast<double>(Vel.Vx) * Ctx.Clock->FixedDeltaTime;
                Pos.Y += static_cast<double>(Vel.Vy) * Ctx.Clock->FixedDeltaTime;
                const FVec3 C{ static_cast<float>(Pos.X), static_cast<float>(Pos.Y), 0.0f };
                const FVec3 H{ 0.2f, 0.2f, 0.2f };
                B.WorldAabb = FAabb3{ C - H, C + H };
            });
        });

        Game.AddStageHook(EGameplayStage::PostSimulation, [&](const FGameplayStageContext&)
        {
            SpatialBridge.SyncFromRegistry(
                [](const FProjectBounds& B) noexcept { return B.WorldAabb; },
                [](const IECSRegistry& Reg, FEntity E, const FProjectBounds&) noexcept -> std::uint64_t
                {
                    if (const auto* L = Reg.GetComponentConst<FProjectLayer>(E)) { return L->LayerBits; }
                    return 1ull;
                });
        });

        constexpr std::uint64_t KWallLayer    = 1ull << 1;
        constexpr std::uint64_t KTriggerLayer = 1ull << 2;

        const FEntity Wall = Game.GetRegistry().CreateEntity(
            FPos2D{ 10.0, 0.0 },
            FProjectBounds{ FAabb3{ { 9.0f, -2.0f, -0.5f }, { 11.0f, 2.0f, 0.5f } } },
            FProjectLayer{ KWallLayer });
        const FEntity Trigger = Game.GetRegistry().CreateEntity(
            FPos2D{ 5.0, 0.0 },
            FProjectBounds{ FAabb3{ { 4.0f, -2.0f, -0.5f }, { 6.0f, 2.0f, 0.5f } } },
            FProjectLayer{ KTriggerLayer });
        const FEntity Bullet = Game.GetRegistry().CreateEntity(
            FPos2D{ 0.0, 0.0 },
            FVel2D{ 60.0f, 0.0f },
            FProjectBounds{ FAabb3{ { -0.2f, -0.2f, -0.2f }, { 0.2f, 0.2f, 0.2f } } });
        CHECK(Wall.IsValid() && Trigger.IsValid() && Bullet.IsValid());

        FGameplayFrameParams Params{};
        Params.FrameNumber = 1;
        Params.DeltaTime   = 2.0 / 60.0; // Should run 2 fixed steps -> Bullet X = 2.0
        Game.Tick(Params);

        CHECK(FixedTicks == 2u);
        const auto* BP = Game.GetRegistry().GetComponentConst<FPos2D>(Bullet);
        CHECK(BP != nullptr && Near(static_cast<float>(BP->X), 2.0f, 1e-2f));

        // Raycast filtering: hitting ONLY KWallLayer ignores closer Trigger!
        FSpatialHit Hit{};
        CHECK(Game.GetSpatialIndex()->QueryRay2D(FRay2{ { 0.0f, 0.0f }, { 1.0f, 0.0f }, 0.0f, 50.0f }, Hit, KWallLayer));
        CHECK(FEntity::Unpack(Hit.UserData) == Wall);

        // Destroying Trigger via ECS directly -> Generic TSpatialSyncBridge reclaims spatial proxy via tombstone!
        CHECK(Game.GetRegistry().DestroyEntity(Trigger));
        Params.FrameNumber = 2;
        Params.DeltaTime   = 0.0;
        Game.Tick(Params);
        CHECK(SpatialBridge.GetTrackedProxyCount() == 2u);
        CHECK(!Game.GetSpatialIndex()->QueryRay2D(FRay2{ { 0.0f, 0.0f }, { 1.0f, 0.0f }, 0.0f, 50.0f }, Hit, KTriggerLayer));

        SpatialBridge.Unbind();
        Game.Shutdown();
        CHECK(!Game.IsInitialized());
    }

    // 2. Canonical (2.5D, MOBA) preset: 30 Hz fixed step + SpatialAccel(2.5D)
    {
        FGameplayFramework<ESpaceDimType::Space2_5D, EGameType::MOBA> Moba;
        CHECK(Moba.Initialize({ "MobaMap" }));
        CHECK(Moba.GetSpatialIndex() != nullptr);
        CHECK(Moba.GetSpatialIndex()->GetDimension() == ESpaceDimType::Space2_5D);
        CHECK(Moba.GetPartition() == nullptr);

        const FEntity Tower = Moba.GetRegistry().CreateEntity(
            FProjectBounds{ FAabb3{ { 48.0f, 48.0f, 1.0f }, { 52.0f, 52.0f, 7.0f } } });
        CHECK(Tower.IsValid());

        TSpatialSyncBridge<FProjectBounds> MobaBridge;
        MobaBridge.Bind(Moba.GetRegistry(), *Moba.GetSpatialIndex());

        std::uint32_t MobaSteps = 0;
        Moba.AddStageHook(EGameplayStage::FixedSimulation, [&](const FGameplayStageContext&) { ++MobaSteps; });
        Moba.AddStageHook(EGameplayStage::PostSimulation, [&](const FGameplayStageContext&)
        {
            MobaBridge.SyncFromRegistry([](const FProjectBounds& B) noexcept { return B.WorldAabb; });
        });

        FGameplayFrameParams Params{};
        Params.FrameNumber = 1;
        Params.DeltaTime   = 1.0 / 15.0; // 2x 30Hz ticks
        Moba.Tick(Params);
        CHECK(MobaSteps == 2u);

        std::vector<std::uint64_t> Hits;
        Moba.GetSpatialIndex()->QueryAabb(FAabb3{ { 45.0f, 45.0f, 0.0f }, { 55.0f, 55.0f, 10.0f } }, Hits);
        CHECK(Hits.size() == 1u && FEntity::Unpack(Hits[0]) == Tower);

        MobaBridge.Unbind();
        Moba.Shutdown();
    }

    // 3. Project-defined custom archetype <Space2D, EMyProjectGameType::CardRoguelike> (ECS-only, NO SpatialAccel!)
    {
        FGameplayFramework<ESpaceDimType::Space2D, EMyProjectGameType::CardRoguelike> Roguelike;
        CHECK(Roguelike.Initialize({ "CardRun" }));
        CHECK(Roguelike.GetSpatialIndex() == nullptr);
        CHECK(Roguelike.GetPartition() == nullptr);

        const FEntity Card = Roguelike.GetRegistry().CreateEntity(
            FPos2D{ 10.0, 5.0 },
            FCardSort{ 2, 10 });
        CHECK(Card.IsValid());

        FGameplayFrameParams Params{};
        Params.FrameNumber = 1;
        Params.DeltaTime   = 1.0 / 60.0;
        Roguelike.Tick(Params);

        const auto* Sort = Roguelike.GetRegistry().GetComponentConst<FCardSort>(Card);
        CHECK(Sort != nullptr && Sort->SortingLayer == 2 && Sort->OrderInLayer == 10);
        Roguelike.Shutdown();
    }

    std::printf("MahoGameplayPruned2DTests: ALL PASSED\n");
    return true;
}

class FPrunedTestApp final : public Maho::FEngineBase
{
protected:
    int OnRun() override
    {
        return RunPrunedTests() ? 0 : 1;
    }
};

} // namespace

MAHO_IMPLEMENT_ENGINE(FPrunedTestApp)
