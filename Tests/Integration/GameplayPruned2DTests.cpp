// Copyright (c) 2026 Maho Engine contributors.
// Build-time pruning verification test:
//   - Links ONLY `ECS`, `Scene`, `SpatialAccel` (ZERO `WorldPartition`, ZERO `SpatialLease`!).
//   - Instantiates `FGameplayFramework<ESpaceDimType::Space2D, EGameType::FPS>`,
//     `FGameplayFramework<ESpaceDimType::Space2_5D, EGameType::MOBA>`, and a project-defined
//     custom enum archetype `EMyProjectGameType::CardRoguelike` (without touching engine headers).
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <Runtime/Async/AsyncHost.h>
#include <Runtime/EngineBase.h>

#include <cmath>
#include <cstdio>
#include <vector>

namespace
{

enum class EMyProjectGameType : std::uint8_t
{
    CardRoguelike = 1,
};

struct FVelocity2D
{
    float Vx = 0.0f;
    float Vy = 0.0f;
};

} // namespace

// Project-side specialization without modifying any engine header!
template <>
struct Maho::TGameplayTraits<Maho::ESpaceDimType::Space2D, EMyProjectGameType::CardRoguelike>
{
    static constexpr Maho::ESpaceDimType           Dimension          = Maho::ESpaceDimType::Space2D;
    static constexpr bool                          bUseScene          = true;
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

    // 1. Canonical (2D, FPS) preset: ECS + Scene(2D) + SpatialAccel(2D) + FixedSimulation
    {
        FGameplayFramework<ESpaceDimType::Space2D, EGameType::FPS> Game;
        FGameplayFrameworkDesc Desc{};
        Desc.WorldName = "Arena2DFPS";
        CHECK(Game.Initialize(Desc));
        CHECK(Game.GetScene() != nullptr);
        CHECK(Game.GetSpatialIndex() != nullptr);
        CHECK(Game.GetPartition() == nullptr);
        CHECK(Game.GetStreamingBridge() == nullptr);

        std::uint32_t FixedTicks = 0;
        Game.AddStageHook(EGameplayStage::FixedSimulation, [&](const FGameplayStageContext& Ctx)
        {
            ++FixedTicks;
            Ctx.Registry->Query().ForEach([&](FLocalTransform2DComponent& Loc, const FVelocity2D& Vel)
            {
                Loc.Value.Position.X += static_cast<double>(Vel.Vx) * Ctx.Clock->FixedDeltaTime;
                Loc.Value.Position.Y += static_cast<double>(Vel.Vy) * Ctx.Clock->FixedDeltaTime;
            });
        });

        constexpr std::uint64_t KWallLayer    = 1ull << 1;
        constexpr std::uint64_t KTriggerLayer = 1ull << 2;

        const FEntity Wall = Game.GetScene()->SpawnNode2D(
            FEntityGuid::FromName("Wall"), FTransform2D{ { 10.0, 0.0 }, 0.0f, { 1.0f, 1.0f } }, { 1.0f, 2.0f });
        CHECK(Game.GetRegistry().AddComponent(Wall, FSpatialLayerComponent{ KWallLayer }));

        const FEntity Trigger = Game.GetScene()->SpawnNode2D(
            FEntityGuid::FromName("Trigger"), FTransform2D{ { 5.0, 0.0 }, 0.0f, { 1.0f, 1.0f } }, { 1.0f, 2.0f });
        CHECK(Game.GetRegistry().AddComponent(Trigger, FSpatialLayerComponent{ KTriggerLayer }));

        const FEntity Bullet = Game.GetScene()->SpawnNode2D(
            FEntityGuid::FromName("Bullet"), FTransform2D{ { 0.0, 0.0 }, 0.0f, { 1.0f, 1.0f } }, { 0.2f, 0.2f });
        CHECK(Game.GetRegistry().AddComponent(Bullet, FVelocity2D{ 60.0f, 0.0f }));

        FGameplayFrameParams Params{};
        Params.FrameNumber = 1;
        Params.DeltaTime   = 2.0 / 60.0; // Should run 2 fixed steps -> Bullet X = 2.0
        Game.Tick(Params);

        CHECK(FixedTicks == 2u);
        const auto* BW = Game.GetRegistry().GetComponentConst<FWorldTransform2DComponent>(Bullet);
        CHECK(BW != nullptr && Near(static_cast<float>(BW->Absolute.Position.X), 2.0f, 1e-2f));

        // Raycast filtering: hitting ONLY KWallLayer ignores closer Trigger!
        FSpatialHit Hit{};
        CHECK(Game.GetSpatialIndex()->QueryRay2D(FRay2{ { 0.0f, 0.0f }, { 1.0f, 0.0f }, 0.0f, 50.0f }, Hit, KWallLayer));
        CHECK(FEntity::Unpack(Hit.UserData) == Wall);

        // Destroying Trigger via ECS directly -> Bridge automatically reclaims spatial proxy via tombstone!
        CHECK(Game.GetRegistry().DestroyEntity(Trigger));
        Params.FrameNumber = 2;
        Params.DeltaTime   = 0.0;
        Game.Tick(Params);
        CHECK(Game.GetSpatialBridge().GetTrackedProxyCount() == 2u);
        CHECK(!Game.GetSpatialIndex()->QueryRay2D(FRay2{ { 0.0f, 0.0f }, { 1.0f, 0.0f }, 0.0f, 50.0f }, Hit, KTriggerLayer));

        Game.Shutdown();
        CHECK(!Game.IsInitialized());
    }

    // 2. Canonical (2.5D, MOBA) preset: 30 Hz fixed step + multi-floor elevation
    {
        FGameplayFramework<ESpaceDimType::Space2_5D, EGameType::MOBA> Moba;
        CHECK(Moba.Initialize({ "MobaMap" }));
        CHECK(Moba.GetScene()->GetDimension() == ESpaceDimType::Space2_5D);
        CHECK(Moba.GetPartition() == nullptr);

        const FEntity Tower = Moba.GetScene()->SpawnNode2_5D(
            FEntityGuid::FromName("MidTower"),
            FTransform2_5D{ { 50.0, 50.0 }, 4.0, KPi * 0.25f, { 1.0f, 1.0f, 1.0f }, 1 },
            { 2.0f, 2.0f, 3.0f });
        CHECK(Tower.IsValid());

        std::uint32_t MobaSteps = 0;
        Moba.AddStageHook(EGameplayStage::FixedSimulation, [&](const FGameplayStageContext&) { ++MobaSteps; });

        FGameplayFrameParams Params{};
        Params.FrameNumber = 1;
        Params.DeltaTime   = 1.0 / 15.0; // 2x 30Hz ticks
        Moba.Tick(Params);
        CHECK(MobaSteps == 2u);

        std::vector<FSceneSnapshotItem> Snap;
        Moba.ExtractSnapshotInBox(FAabb3{ { 45.0f, 45.0f, 0.0f }, { 55.0f, 55.0f, 10.0f } }, Snap);
        CHECK(Snap.size() == 1u && Snap[0].Entity == Tower && Snap[0].SortingLayer == 1);
        Moba.Shutdown();
    }

    // 3. Project-defined custom archetype <Space2D, EMyProjectGameType::CardRoguelike> (NO SpatialAccel!)
    {
        FGameplayFramework<ESpaceDimType::Space2D, EMyProjectGameType::CardRoguelike> Roguelike;
        CHECK(Roguelike.Initialize({ "CardRun" }));
        CHECK(Roguelike.GetScene() != nullptr);
        CHECK(Roguelike.GetSpatialIndex() == nullptr);
        CHECK(Roguelike.GetPartition() == nullptr);

        const FEntity Card = Roguelike.GetScene()->SpawnNode2D(
            FEntityGuid::FromName("Card.Fireball"), FTransform2D{ { 10.0, 5.0 }, 0.0f, { 1.0f, 1.0f } }, { 1.0f, 1.5f });
        CHECK(Card.IsValid());
        CHECK(Roguelike.GetRegistry().AddComponent(Card, FRenderSortComponent{ 2, 10 }));

        FGameplayFrameParams Params{};
        Params.FrameNumber = 1;
        Params.DeltaTime   = 1.0 / 60.0;
        Roguelike.Tick(Params);

        // ExtractSnapshotInBox works cleanly even with bUseSpatialAccel == false!
        std::vector<FSceneSnapshotItem> Snap;
        Roguelike.ExtractSnapshotInBox(FAabb3{ { 0.0f, 0.0f, -1.0f }, { 20.0f, 20.0f, 1.0f } }, Snap);
        CHECK(Snap.size() == 1u && Snap[0].Entity == Card && Snap[0].SortingLayer == 2 && Snap[0].OrderInLayer == 10);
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
