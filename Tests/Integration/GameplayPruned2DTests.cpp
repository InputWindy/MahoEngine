// Copyright (c) 2026 Maho Engine contributors.
// Build-time pruning & symmetric IGameplayFeature + FTaskSystem DAG verification test:
//   - Links ONLY `ECS` + `SpatialAccel` (ZERO `WorldPartition`, ZERO `SpatialLease`, ZERO `Scene`!).
//   - Proves engine GameplayFramework owns ZERO hard-coded ECS components and ZERO fixed EGameplayStage enum:
//     every component below is defined purely on the project side and wired via `IGameplayFeature` +
//     `FTaskSystem` (`FMemoryAccessLedger` automatic RAW/WAW/WAR dependency derivation) + `TSpatialSyncBridge`.
//   - Instantiates `TGameplayFramework<ESpaceDimType::Space2D, EGameType::FPS>`,
//     `TGameplayFramework<ESpaceDimType::Space2_5D, EGameType::MOBA>`, and a project-defined
//     custom enum archetype `EMyProjectGameType::CardRoguelike` (without touching engine headers).
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <Runtime/Async/AsyncHost.h>
#include <Runtime/EngineBase.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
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

struct FHealthComp
{
    int Hp = 100;
};

struct FSummaryComp
{
    float Score = 0.0f;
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

// Project-defined IGameplayFeature: deterministic fixed-step 2D kinematics.
class FArenaPhysicsFeature final : public Maho::IGameplayFeature
{
public:
    explicit FArenaPhysicsFeature(std::vector<std::string>& InEventLog) : EventLog(InEventLog) {}

    std::string_view GetName() const noexcept override { return "ArenaPhysics"; }
    std::int32_t     GetOrder() const noexcept override { return 10; }

    bool OnAttach(const Maho::FGameplayContext&) override
    {
        EventLog.push_back("Attach:ArenaPhysics");
        return true;
    }

    void OnFixedTick(const Maho::FGameplayTickContext& Ctx) override
    {
        ++FixedTicks;
        Ctx.Registry->Query().ForEach([&](FPos2D& Pos, const FVel2D& Vel, FProjectBounds& B)
        {
            Pos.X += static_cast<double>(Vel.Vx) * Ctx.StepDeltaTime;
            Pos.Y += static_cast<double>(Vel.Vy) * Ctx.StepDeltaTime;
            const Maho::FVec3 C{ static_cast<float>(Pos.X), static_cast<float>(Pos.Y), 0.0f };
            const Maho::FVec3 H{ 0.2f, 0.2f, 0.2f };
            B.WorldAabb = Maho::FAabb3{ C - H, C + H };
        });
    }

    void OnDetach(const Maho::FGameplayContext&) noexcept override
    {
        EventLog.push_back("Detach:ArenaPhysics");
    }

    std::uint32_t             FixedTicks = 0;
    std::vector<std::string>& EventLog;
};

// Project-defined IGameplayFeature: syncs project-owned FProjectBounds into engine SpatialAccel.
class FArenaSpatialSyncFeature final : public Maho::IGameplayFeature
{
public:
    explicit FArenaSpatialSyncFeature(std::vector<std::string>& InEventLog) : EventLog(InEventLog) {}

    std::string_view GetName() const noexcept override { return "ArenaSpatialSync"; }
    std::int32_t     GetOrder() const noexcept override { return 20; }

    bool OnAttach(const Maho::FGameplayContext& Ctx) override
    {
        EventLog.push_back("Attach:ArenaSpatialSync");
        Bridge.Bind(*Ctx.Registry, *Ctx.SpatialIndex);
        return true;
    }

    void OnTick(const Maho::FGameplayTickContext&) override
    {
        Bridge.SyncFromRegistry(
            [](const FProjectBounds& B) noexcept { return B.WorldAabb; },
            [](const Maho::IECSRegistry& Reg, Maho::FEntity E, const FProjectBounds&) noexcept -> std::uint64_t
            {
                if (const auto* L = Reg.GetComponentConst<FProjectLayer>(E)) { return L->LayerBits; }
                return 1ull;
            });
    }

    void OnDetach(const Maho::FGameplayContext&) noexcept override
    {
        Bridge.Unbind();
        EventLog.push_back("Detach:ArenaSpatialSync");
    }

    std::size_t GetTrackedProxyCount() const noexcept { return Bridge.GetTrackedProxyCount(); }
    std::size_t GetLastVisitedEntityCount() const noexcept { return Bridge.GetLastVisitedEntityCount(); }
    bool        WasLastSyncSparse() const noexcept { return Bridge.WasLastSyncSparse(); }

private:
    Maho::TSpatialSyncBridge<FProjectBounds> Bridge;
    std::vector<std::string>&                EventLog;
};

// Project-defined IGameplayFeature for MOBA fixed step + spatial sync.
class FMobaTickFeature final : public Maho::IGameplayFeature
{
public:
    std::string_view GetName() const noexcept override { return "MobaTick"; }
    std::int32_t     GetOrder() const noexcept override { return 0; }

    bool OnAttach(const Maho::FGameplayContext& Ctx) override
    {
        Bridge.Bind(*Ctx.Registry, *Ctx.SpatialIndex);
        return true;
    }

    void OnFixedTick(const Maho::FGameplayTickContext&) override { ++Steps; }

    void OnTick(const Maho::FGameplayTickContext&) override
    {
        Bridge.SyncFromRegistry([](const FProjectBounds& B) noexcept { return B.WorldAabb; });
    }

    void OnDetach(const Maho::FGameplayContext&) noexcept override { Bridge.Unbind(); }

    std::uint32_t                            Steps = 0;
    Maho::TSpatialSyncBridge<FProjectBounds> Bridge;
};

// Three features demonstrating automatic FTaskSystem + FMemoryAccessLedger DAG derivation:
//   - Feature A (Order 10) writes FPos2D (via ScheduleParallel)
//   - Feature B (Order 20) writes FHealthComp (disjoint component -> runs concurrently with A!)
//   - Feature C (Order 30) reads BOTH FPos2D & FHealthComp and writes FSummaryComp ->
//     AccessLedger automatically inserts RAW edges from A and B before C executes!
class FParallelMoveFeature final : public Maho::IGameplayFeature
{
public:
    std::string_view GetName() const noexcept override { return "ParallelMove"; }
    std::int32_t     GetOrder() const noexcept override { return 10; }

    void OnTick(const Maho::FGameplayTickContext& Ctx) override
    {
        if (Ctx.Tasks != nullptr)
        {
            (void)Ctx.Registry->Query().ScheduleParallel(*Ctx.Tasks, "MovePos2D",
                [](FPos2D& Pos, const FVel2D& Vel)
                {
                    Pos.X += static_cast<double>(Vel.Vx);
                    Pos.Y += static_cast<double>(Vel.Vy);
                });
        }
    }
};

class FParallelHealthFeature final : public Maho::IGameplayFeature
{
public:
    std::string_view GetName() const noexcept override { return "ParallelHealth"; }
    std::int32_t     GetOrder() const noexcept override { return 20; }

    void OnTick(const Maho::FGameplayTickContext& Ctx) override
    {
        if (Ctx.Tasks != nullptr)
        {
            (void)Ctx.Registry->Query().ScheduleParallel(*Ctx.Tasks, "RegenHealth",
                [](FHealthComp& H)
                {
                    H.Hp += 5;
                });
        }
    }
};

class FParallelSummaryFeature final : public Maho::IGameplayFeature
{
public:
    std::string_view GetName() const noexcept override { return "ParallelSummary"; }
    std::int32_t     GetOrder() const noexcept override { return 30; }

    void OnTick(const Maho::FGameplayTickContext& Ctx) override
    {
        if (Ctx.Tasks != nullptr)
        {
            (void)Ctx.Registry->Query().ScheduleParallel(*Ctx.Tasks, "ComputeSummary",
                [](const FPos2D& Pos, const FHealthComp& H, FSummaryComp& Out)
                {
                    Out.Score = static_cast<float>(Pos.X) + static_cast<float>(H.Hp);
                });
        }
    }
};

bool RunPrunedTests(Maho::FTaskSystem& Tasks)
{
    using namespace Maho;

    // Verify WorldPartition & SpatialLease are NOT installed in this binary at all!
    CHECK(!GetWorldPartitionFactory());
    CHECK(!GetSpatialLeaseService());

    // 1. Canonical (2D, FPS) preset: ECS + SpatialAccel(2D) + FixedStep + reverse-order IGameplayFeature lifecycle
    {
        std::vector<std::string> EventLog;
        TGameplayFramework<ESpaceDimType::Space2D, EGameType::FPS> Game;

        // Register intentionally out of order (Order 20 before Order 10) to verify deterministic GetOrder() sorting.
        auto* SyncFeat = Game.AddFeature<FArenaSpatialSyncFeature>(EventLog);
        auto* PhysFeat = Game.AddFeature<FArenaPhysicsFeature>(EventLog);
        CHECK(SyncFeat != nullptr && PhysFeat != nullptr);
        CHECK(Game.GetFeatureCount() == 2u);

        FGameplayFrameworkDesc Desc{};
        Desc.WorldName = "Arena2DFPS";
        CHECK(Game.Initialize(Desc));
        CHECK(Game.GetSpatialIndex() != nullptr);
        CHECK(Game.GetPartition() == nullptr);
        CHECK(Game.GetStreamingBridge() == nullptr);

        // Verify ascending Order attach sequence: ArenaPhysics (10) -> ArenaSpatialSync (20)
        CHECK(EventLog.size() == 2u);
        CHECK(EventLog[0] == "Attach:ArenaPhysics");
        CHECK(EventLog[1] == "Attach:ArenaSpatialSync");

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

        CHECK(PhysFeat->FixedTicks == 2u);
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
        CHECK(SyncFeat->GetTrackedProxyCount() == 2u);
        CHECK(!Game.GetSpatialIndex()->QueryRay2D(FRay2{ { 0.0f, 0.0f }, { 1.0f, 0.0f }, 0.0f, 50.0f }, Hit, KTriggerLayer));

        // 3b. Verify TSpatialSyncBridge sparse WithChanged<TBoundsComp> scanning & static/dynamic separation:
        //     Create 60 static buildings (separate archetype without FVel2D) and 1 moving unit.
        //     Frame 1 syncs all entities; Frame 2 modifies ONLY the moving unit -> sparse sync MUST skip static chunks!
        {
            struct FStaticBuildingTag {};
            std::vector<FEntity> StaticBuildings;
            for (int B = 0; B < 60; ++B)
            {
                const float X = 100.0f + static_cast<float>(B) * 5.0f;
                const FEntity E = Game.GetRegistry().CreateEntity(
                    FPos2D{ static_cast<double>(X), 50.0 },
                    FProjectBounds{ FAabb3{ { X - 1.0f, 49.0f, -0.5f }, { X + 1.0f, 51.0f, 0.5f } } },
                    FStaticBuildingTag{});
                CHECK(E.IsValid());
                StaticBuildings.push_back(E);
            }

            // Frame 3: full/dirty catch-up picks up newly created static buildings + existing moving bullet.
            Params.FrameNumber = 3;
            Params.DeltaTime   = 1.0 / 60.0;
            Game.Tick(Params);
            CHECK(SyncFeat->GetTrackedProxyCount() == 62u);

            // Frame 4: ONLY Bullet moves (1 fixed step); static building archetype chunk is NEVER written!
            Params.FrameNumber = 4;
            Params.DeltaTime   = 1.0 / 60.0;
            Game.Tick(Params);
            CHECK(SyncFeat->WasLastSyncSparse());
            // Static building chunk (60 entities) was completely skipped; only the dynamic archetype chunk was visited!
            CHECK(SyncFeat->GetLastVisitedEntityCount() < 10u);

            // Frame 5: zero movement (DeltaTime = 0) -> zero bounds chunks dirty -> visited count == 0!
            Params.FrameNumber = 5;
            Params.DeltaTime   = 0.0;
            Game.Tick(Params);
            CHECK(SyncFeat->WasLastSyncSparse());
            CHECK(SyncFeat->GetLastVisitedEntityCount() == 0u);

            // Verify static buildings are still spatially queryable despite 0 visits on Frame 5!
            std::vector<std::uint64_t> StaticHits;
            Game.GetSpatialIndex()->QueryAabb(FAabb3{ { 98.0f, 48.0f, -1.0f }, { 102.0f, 52.0f, 1.0f } }, StaticHits);
            CHECK(StaticHits.size() == 1u && FEntity::Unpack(StaticHits[0]) == StaticBuildings[0]);
        }

        Game.Shutdown();
        CHECK(!Game.IsInitialized());

        // Verify exact reverse-order detach: ArenaSpatialSync (20) -> ArenaPhysics (10)
        CHECK(EventLog.size() == 4u);
        CHECK(EventLog[2] == "Detach:ArenaSpatialSync");
        CHECK(EventLog[3] == "Detach:ArenaPhysics");
    }

    // 1b. World-Scoped Lazy Submodule Host (Zero static globals, lazy materialization, cycle detection,
    //     multi-world isolation, and strict reverse teardown: Features detach -> Submodules shutdown -> Services release)
    {
        struct IMapStateSubmodule : public IGameplaySubmodule
        {
            virtual int  GetSeed() const noexcept = 0;
            virtual void SetSeed(int InSeed) noexcept = 0;
        };

        struct IEconomySubmodule : public IGameplaySubmodule
        {
            virtual int  GetCredits() const noexcept = 0;
            virtual void AddCredits(int Delta) noexcept = 0;
        };

        struct IUnusedAISubmodule : public IGameplaySubmodule
        {
            virtual int GetDifficulty() const noexcept = 0;
        };

        struct ICyclicASubmodule : public IGameplaySubmodule {};
        struct ICyclicBSubmodule : public IGameplaySubmodule {};

        class FMapStateSubmodule final : public IMapStateSubmodule
        {
        public:
            FMapStateSubmodule(int InSeed, std::vector<std::string>& InLog)
                : Seed(InSeed), Log(InLog) {}

            std::string_view GetName() const noexcept override { return "MapState"; }
            bool OnInit(const FGameplayContext& Ctx) override
            {
                bRegistryAliveAtInit = (Ctx.Registry != nullptr);
                Log.push_back("Init:MapState");
                return bRegistryAliveAtInit;
            }
            void OnShutdown(const FGameplayContext& Ctx) noexcept override
            {
                bRegistryAliveAtShutdown = (Ctx.Registry != nullptr);
                Log.push_back("Shutdown:MapState");
            }
            int  GetSeed() const noexcept override { return Seed; }
            void SetSeed(int InSeed) noexcept override { Seed = InSeed; }

            bool bRegistryAliveAtInit     = false;
            bool bRegistryAliveAtShutdown = false;

        private:
            int                       Seed = 0;
            std::vector<std::string>& Log;
        };

        class FEconomySubmodule final : public IEconomySubmodule
        {
        public:
            explicit FEconomySubmodule(std::vector<std::string>& InLog) : Log(InLog) {}

            std::string_view GetName() const noexcept override { return "Economy"; }
            bool OnInit(const FGameplayContext& Ctx) override
            {
                // Transitive lazy dependency: Economy requires MapState -> MapState MUST initialize first!
                auto* Map = Ctx.Require<IMapStateSubmodule>();
                if (Map == nullptr) { return false; }
                Credits = Map->GetSeed() * 100;
                Log.push_back("Init:Economy");
                return true;
            }
            void OnShutdown(const FGameplayContext&) noexcept override
            {
                Log.push_back("Shutdown:Economy");
            }
            int  GetCredits() const noexcept override { return Credits; }
            void AddCredits(int Delta) noexcept override { Credits += Delta; }

        private:
            int                       Credits = 0;
            std::vector<std::string>& Log;
        };

        class FUnusedAISubmodule final : public IUnusedAISubmodule
        {
        public:
            explicit FUnusedAISubmodule(std::atomic<int>& InCtorCount) : CtorCount(InCtorCount)
            {
                CtorCount.fetch_add(1, std::memory_order_relaxed);
            }
            std::string_view GetName() const noexcept override { return "UnusedAI"; }
            int GetDifficulty() const noexcept override { return 3; }

        private:
            std::atomic<int>& CtorCount;
        };

        class FCyclicASubmodule final : public ICyclicASubmodule
        {
        public:
            std::string_view GetName() const noexcept override { return "CyclicA"; }
            bool OnInit(const FGameplayContext& Ctx) override
            {
                return Ctx.Require<ICyclicBSubmodule>() != nullptr;
            }
        };

        class FCyclicBSubmodule final : public ICyclicBSubmodule
        {
        public:
            std::string_view GetName() const noexcept override { return "CyclicB"; }
            bool OnInit(const FGameplayContext& Ctx) override
            {
                return Ctx.Require<ICyclicASubmodule>() != nullptr;
            }
        };

        class FEconomyConsumerFeature final : public IGameplayFeature
        {
        public:
            explicit FEconomyConsumerFeature(std::vector<std::string>& InLog) : Log(InLog) {}

            std::string_view GetName() const noexcept override { return "EconomyConsumer"; }
            std::int32_t     GetOrder() const noexcept override { return 10; }

            bool OnAttach(const FGameplayContext& Ctx) override
            {
                Log.push_back("Attach:EconomyConsumer");
                // Trigger lazy construction of Economy -> transitively constructs MapState first!
                auto* Econ = Ctx.Require<IEconomySubmodule>();
                return Econ != nullptr && Econ->GetCredits() == 700;
            }
            void OnTick(const FGameplayTickContext& Ctx) override
            {
                if (auto* Econ = Ctx.TryGet<IEconomySubmodule>())
                {
                    Econ->AddCredits(50);
                }
            }
            void OnDetach(const FGameplayContext& Ctx) noexcept override
            {
                // Submodules MUST still be alive during feature OnDetach!
                bSubmoduleAliveOnDetach = (Ctx.TryGet<IEconomySubmodule>() != nullptr);
                Log.push_back("Detach:EconomyConsumer");
            }

            bool bSubmoduleAliveOnDetach = false;

        private:
            std::vector<std::string>& Log;
        };

        std::vector<std::string> LogA;
        std::vector<std::string> LogB;
        std::atomic<int> UnusedAICtorCount{ 0 };

        // Two completely independent GameplayFramework instances running concurrently in same process!
        TGameplayFramework<ESpaceDimType::Space2D, EMyProjectGameType::CardRoguelike> WorldA;
        TGameplayFramework<ESpaceDimType::Space2D, EMyProjectGameType::CardRoguelike> WorldB;

        CHECK(WorldA.RegisterLazySubmodule<IMapStateSubmodule>([&]() { return std::make_unique<FMapStateSubmodule>(7, LogA); }));
        CHECK(!WorldA.RegisterLazySubmodule<IMapStateSubmodule>([&]() { return std::make_unique<FMapStateSubmodule>(99, LogA); })); // Duplicate rejected
        CHECK(WorldA.RegisterLazySubmodule<IEconomySubmodule>([&]() { return std::make_unique<FEconomySubmodule>(LogA); }));
        CHECK(WorldA.RegisterLazySubmodule<IUnusedAISubmodule>([&]() { return std::make_unique<FUnusedAISubmodule>(UnusedAICtorCount); }));
        CHECK((WorldA.RegisterLazySubmoduleType<ICyclicASubmodule, FCyclicASubmodule>()));
        CHECK((WorldA.RegisterLazySubmoduleType<ICyclicBSubmodule, FCyclicBSubmodule>()));

        CHECK(WorldB.RegisterLazySubmodule<IMapStateSubmodule>([&]() { return std::make_unique<FMapStateSubmodule>(12, LogB); }));
        CHECK(WorldB.RegisterLazySubmodule<IEconomySubmodule>([&]() { return std::make_unique<FEconomySubmodule>(LogB); }));

        // Before Initialize / Require: ZERO submodules constructed!
        CHECK(WorldA.GetSubmodules().GetRegisteredCount() == 5u);
        CHECK(WorldA.GetSubmodules().GetMaterializedCount() == 0u);
        CHECK(WorldA.TryGetSubmodule<IMapStateSubmodule>() == nullptr);
        CHECK(UnusedAICtorCount.load() == 0);

        auto* FeatA = WorldA.AddFeature<FEconomyConsumerFeature>(LogA);
        CHECK(FeatA != nullptr);
        CHECK(WorldA.Initialize({ "WorldA" }));
        CHECK(WorldB.Initialize({ "WorldB" }));

        // UnusedAI was never Require'd -> 0 constructions, 0 memory!
        CHECK(UnusedAICtorCount.load() == 0);
        CHECK(!WorldA.GetSubmodules().IsMaterialized<IUnusedAISubmodule>());
        CHECK(WorldA.GetSubmodules().GetMaterializedCount() == 2u); // MapState + Economy

        // Cyclic OnInit detection fails cleanly without stack overflow or dangling instances!
        CHECK(WorldA.RequireSubmodule<ICyclicASubmodule>() == nullptr);
        CHECK(!WorldA.GetSubmodules().IsMaterialized<ICyclicASubmodule>());
        CHECK(!WorldA.GetSubmodules().IsMaterialized<ICyclicBSubmodule>());

        // Multi-world isolation: WorldA (seed=7 -> credits=700) vs WorldB (seed=12 -> credits=1200)
        auto* EconA = WorldA.TryGetSubmodule<IEconomySubmodule>();
        auto* EconB = WorldB.RequireSubmodule<IEconomySubmodule>();
        CHECK(EconA != nullptr && EconB != nullptr && EconA != EconB);
        CHECK(EconA->GetCredits() == 700);
        CHECK(EconB->GetCredits() == 1200);

        FGameplayFrameParams TickA{};
        TickA.FrameNumber = 1;
        TickA.DeltaTime   = 1.0 / 60.0;
        WorldA.Tick(TickA);
        CHECK(EconA->GetCredits() == 750);
        CHECK(EconB->GetCredits() == 1200); // Completely isolated!

        WorldA.Shutdown();
        CHECK(FeatA->bSubmoduleAliveOnDetach);
        CHECK(WorldA.GetSubmodules().GetMaterializedCount() == 0u);
        CHECK(UnusedAICtorCount.load() == 0);

        // Exact lifecycle sequence:
        // Attach:EconomyConsumer -> Init:MapState -> Init:Economy -> Detach:EconomyConsumer -> Shutdown:Economy -> Shutdown:MapState
        CHECK(LogA.size() == 6u);
        CHECK(LogA[0] == "Attach:EconomyConsumer");
        CHECK(LogA[1] == "Init:MapState");
        CHECK(LogA[2] == "Init:Economy");
        CHECK(LogA[3] == "Detach:EconomyConsumer");
        CHECK(LogA[4] == "Shutdown:Economy");
        CHECK(LogA[5] == "Shutdown:MapState");

        WorldB.Shutdown();
        CHECK(LogB.size() == 4u);
        CHECK(LogB[0] == "Init:MapState");
        CHECK(LogB[1] == "Init:Economy");
        CHECK(LogB[2] == "Shutdown:Economy");
        CHECK(LogB[3] == "Shutdown:MapState");
    }

    // 2. Canonical (2.5D, MOBA) preset: 30 Hz fixed step + SpatialAccel(2.5D) + external feature attachment
    {
        TGameplayFramework<ESpaceDimType::Space2_5D, EGameType::MOBA> Moba;
        CHECK(Moba.Initialize({ "MobaMap" }));
        CHECK(Moba.GetSpatialIndex() != nullptr);
        CHECK(Moba.GetSpatialIndex()->GetDimension() == ESpaceDimType::Space2_5D);
        CHECK(Moba.GetPartition() == nullptr);

        FMobaTickFeature MobaFeature;
        CHECK(Moba.AttachExternalFeature(&MobaFeature));

        const FEntity Tower = Moba.GetRegistry().CreateEntity(
            FProjectBounds{ FAabb3{ { 48.0f, 48.0f, 1.0f }, { 52.0f, 52.0f, 7.0f } } });
        CHECK(Tower.IsValid());

        FGameplayFrameParams Params{};
        Params.FrameNumber = 1;
        Params.DeltaTime   = 1.0 / 15.0; // 2x 30Hz ticks
        Moba.Tick(Params);
        CHECK(MobaFeature.Steps == 2u);

        std::vector<std::uint64_t> Hits;
        Moba.GetSpatialIndex()->QueryAabb(FAabb3{ { 45.0f, 45.0f, 0.0f }, { 55.0f, 55.0f, 10.0f } }, Hits);
        CHECK(Hits.size() == 1u && FEntity::Unpack(Hits[0]) == Tower);

        CHECK(Moba.DetachExternalFeature(&MobaFeature));
        Moba.Shutdown();
    }

    // 3. Project-defined custom archetype <Space2D, EMyProjectGameType::CardRoguelike> (ECS-only, NO SpatialAccel!)
    //    + FTaskSystem & FMemoryAccessLedger automatic DAG derivation across 3 IGameplayFeatures!
    {
        TGameplayFramework<ESpaceDimType::Space2D, EMyProjectGameType::CardRoguelike> Roguelike;
        // Register out of order (30, 20, 10) to prove deterministic submission ordering + automatic RAW edges.
        CHECK(Roguelike.AddFeature<FParallelSummaryFeature>() != nullptr);
        CHECK(Roguelike.AddFeature<FParallelHealthFeature>() != nullptr);
        CHECK(Roguelike.AddFeature<FParallelMoveFeature>() != nullptr);
        CHECK(Roguelike.Initialize({ "CardRun" }));
        CHECK(Roguelike.GetSpatialIndex() == nullptr);
        CHECK(Roguelike.GetPartition() == nullptr);

        std::vector<FEntity> Units;
        Units.reserve(128);
        for (int I = 0; I < 128; ++I)
        {
            const FEntity U = Roguelike.GetRegistry().CreateEntity(
                FPos2D{ static_cast<double>(I), 0.0 },
                FVel2D{ 3.0f, 0.0f },
                FHealthComp{ 100 },
                FSummaryComp{ 0.0f },
                FCardSort{ 2, I });
            CHECK(U.IsValid());
            Units.push_back(U);
        }

        // Run 4 frames through FTaskSystem:
        // MovePos2D (+3) & RegenHealth (+5) execute independently, ComputeSummary waits via AccessLedger RAW edges!
        for (std::uint64_t Frame = 1; Frame <= 4; ++Frame)
        {
            Tasks.Advance(Frame);
            FGameplayFrameParams Params{};
            Params.FrameNumber          = Frame;
            Params.DeltaTime            = 1.0 / 60.0;
            Params.Tasks                = &Tasks;
            Params.bWaitTasksAtFrameEnd = true;
            Roguelike.Tick(Params);
        }

        for (int I = 0; I < 128; ++I)
        {
            const auto* Pos  = Roguelike.GetRegistry().GetComponentConst<FPos2D>(Units[static_cast<std::size_t>(I)]);
            const auto* Hp   = Roguelike.GetRegistry().GetComponentConst<FHealthComp>(Units[static_cast<std::size_t>(I)]);
            const auto* Sum  = Roguelike.GetRegistry().GetComponentConst<FSummaryComp>(Units[static_cast<std::size_t>(I)]);
            const auto* Sort = Roguelike.GetRegistry().GetComponentConst<FCardSort>(Units[static_cast<std::size_t>(I)]);
            CHECK(Pos != nullptr && Hp != nullptr && Sum != nullptr && Sort != nullptr);
            CHECK(Near(static_cast<float>(Pos->X), static_cast<float>(I + 12), 1e-3f));
            CHECK(Hp->Hp == 120);
            CHECK(Near(Sum->Score, static_cast<float>(I + 12 + 120), 1e-3f));
            CHECK(Sort->SortingLayer == 2 && Sort->OrderInLayer == I);
        }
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
        return RunPrunedTests(TaskSystem()) ? 0 : 1;
    }
};

} // namespace

MAHO_IMPLEMENT_ENGINE(FPrunedTestApp)
