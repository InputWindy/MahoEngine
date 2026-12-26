// Copyright (c) 2026 Maho Engine contributors.
#include <MahoPlugins.h>
#include <RenderScene/IRenderScene.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <numeric>
#include <optional>
#include <random>

#if __has_include(<GameplayFramework/GameplayFramework.h>) || __has_include(<ECS/IECS.h>) \
    || __has_include(<RenderComponent/RenderComponents.h>) || __has_include(<RenderFramework/RenderFramework.h>) \
    || __has_include(<RHI/IRHI.h>) || __has_include(<Runtime/EngineBase.h>)
#error A standalone render scene needs only Core and independent value types.
#endif

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;

#define CHECK(...) do { if (!(__VA_ARGS__)) { \
    std::fprintf(stderr, "RenderScene line %d: %s\n", __LINE__, #__VA_ARGS__); std::_Exit(EXIT_FAILURE); \
} } while (false)

FRenderProxy Make(std::size_t Index)
{
    FRenderProxy P{};
    P.Object = (Index / 6 + 1) << 1;
    const FAssetGuid Id{1, Index + 1};
    switch (Index % 6)
    {
    case 0: P.Payload = FSpriteProxy{Id}; break;
    case 1: P.Payload = FStaticMeshProxy{Id}; break;
    case 2: P.Payload = FSkeletalMeshProxy{Id}; break;
    case 3: P.Payload = FLightProxy{}; break;
    case 4: P.Payload = FCameraProxy{}; break;
    case 5: P.Payload = FDecalProxy{Id}; break;
    }
    CHECK(P.Key().Kind == static_cast<ERenderProxyKind>(Index % 6));
    return P;
}

void CheckRejection(IRenderScene& Scene)
{
    const auto Old = Scene.Snapshot();
    const auto Good = Make(0);
    const auto Existing = Good.Key();
    const auto Missing = Make(12).Key();
    const FRenderProxyKey Duplicate[]{Existing, Existing};
    CHECK(!Scene.Apply({{}, {}, Duplicate}));
    CHECK(!Scene.Apply({{}, {}, {&Missing, 1}}));
    CHECK(!Scene.Apply({{}, {&Good, 1}, {&Existing, 1}}));
    CHECK(!Scene.Apply({{0, 0, std::numeric_limits<double>::infinity()}, {}, {}}));
    FRenderProxy Values[]{Make(1), Make(12), Make(12)};
    Values[0].SortingLayer = 77;
    // The freshly inserted item takes a slot vacated by this same batch.
    const auto Reject = [&](const FRenderProxy& Bad)
    {
        Values[2] = Bad;
        CHECK(!Scene.Apply({{}, Values, {&Existing, 1}}) && Scene.Snapshot() == Old);
        CHECK(Scene.Apply({{}, {&Good, 1}, {}}) && Scene.Snapshot() == Old);
    };
    Reject(Values[1]);
    auto P = Make(13);
    P.Object = 0;
    Reject(P);
    P = Make(13);
    P.VisibilityMask = 0;
    Reject(P);
    P = Make(13);
    P.RelativePosition.Z = std::numeric_limits<float>::quiet_NaN();
    Reject(P);
    P = Make(13);
    P.RelativeWorldAabb = FAabb3::Empty();
    Reject(P);
    P = Make(13);
    P.Rotation = {0, 0, 0, 0};
    Reject(P);
    P = Make(18);
    std::get<FSpriteProxy>(P.Payload).Texture = {};
    Reject(P);
    P = Make(13);
    std::get<FStaticMeshProxy>(P.Payload).Mesh = {};
    Reject(P);
    P = Make(14);
    std::get<FSkeletalMeshProxy>(P.Payload).PoseRevision = 7;
    Reject(P);
    P = Make(15);
    std::get<FLightProxy>(P.Payload).Intensity = -1;
    Reject(P);
    P = Make(16);
    std::get<FCameraProxy>(P.Payload).FarPlane = 0;
    Reject(P);
    P = Make(17);
    std::get<FDecalProxy>(P.Payload).Opacity = 2;
    Reject(P);

    struct FBad { operator FSpriteProxy() const { throw 1; } };
    try { P.Payload.emplace<FSpriteProxy>(FBad{}); }
    catch (int) {}
    // The standard permits either keeping the old value or becoming valueless.
    if (P.Payload.valueless_by_exception()) { Reject(P); }
}

// Keep a separate, flat reference model. Mix shape changes, removals at the
// head and tail, arbitrary input ordering and repeated reads of held revisions.
void CheckBatches(IRenderScene& Scene)
{
    constexpr std::size_t N = FRenderProxyPage::Capacity * 7 + 19;
    std::mt19937 Random(1337);
    std::vector<std::optional<FRenderProxy>> Model(N);
    std::vector<std::size_t> Order(N);
    std::iota(Order.begin(), Order.end(), 0);
    FRenderSceneSnapshot Held;
    std::vector<std::optional<FRenderProxy>> Prior;
    auto Check = [](const FRenderScenePacket& Packet, const auto& Expected)
    {
        std::vector<bool> Seen(Expected.size());
        std::size_t I = 0;
        for (const auto& Page : Packet.Pages)
        {
            CHECK(Page && !Page->Proxies.empty() && Page->Proxies.size() <= FRenderProxyPage::Capacity);
            for (const auto& P : Page->Proxies)
            {
                const auto Id = (P.Object / 2 - 1) * 6 + static_cast<unsigned>(P.Key().Kind);
                CHECK(Id < Expected.size() && !Seen[Id] && Expected[Id] && *Expected[Id] == P);
                CHECK(&Packet[I] == &P);
                Seen[Id] = true;
                ++I;
            }
        }
        CHECK(Packet.Size() == I);
        for (std::size_t J = 0; J < Expected.size(); ++J) { CHECK(Seen[J] == Expected[J].has_value()); }
    };

    for (std::uint32_t Step = 1; Step <= 1000; ++Step)
    {
        std::shuffle(Order.begin(), Order.end(), Random);
        std::vector<FRenderProxy> Writes;
        std::vector<FRenderProxyKey> Deletes;
        const auto Changes = Step == 1 || Step == 1000 ? N : 1 + Random() % 110;
        for (std::size_t J = 0; J < Changes; ++J)
        {
            const auto Index = Order[J];
            auto& Entry = Model[Index];
            if (Entry && (Step == 1000 || Random() % 3 != 0))
            {
                Deletes.push_back(Entry->Key());
                Entry.reset();
            }
            else if (Step != 1000)
            {
                Entry = Make(Index);
                Entry->OrderInLayer = static_cast<std::int32_t>(Step);
                Writes.push_back(*Entry);
            }
        }
        CHECK(Scene.Apply({{}, Writes, Deletes}));
        auto Packet = Scene.Snapshot();
        CHECK(Packet && Packet->Dimension == ESpaceDimType::Space3D && Packet->Revision == Step);
        Check(*Packet, Model);
        CHECK(Scene.Apply({{}, Writes, {}}) && Scene.Snapshot() == Packet);
        if (Held) { Check(*Held, Prior); }
        if (Step % 100 == 1) { Held = Packet; Prior = Model; }
    }
    CHECK(Scene.Snapshot()->Size() == 0);
    CHECK(Scene.Apply({{1, 2, 3}, {}, {}}));
    CHECK(Scene.Snapshot()->Revision == 1001 && Scene.Snapshot()->Origin == FVec3d{1, 2, 3});
}
} // namespace

int main()
{
    FServiceRegistry Registry;
    FModuleManager Manager(Registry);
    const auto Directory = std::filesystem::current_path();
    CHECK(Manager.InstallBatch(Plugins, Directory));
    auto Service = Registry.Acquire<IRenderSceneService>();
    CHECK(Service && !Service->CreateScene(static_cast<ESpaceDimType>(99)));
    auto* A = Service->CreateScene(ESpaceDimType::Space2D);
    auto* B = Service->CreateScene(ESpaceDimType::Space3D);
    CHECK(A && B && A != B && !A->Snapshot() && !B->Snapshot());
    const FRenderProxy Values[]{Make(0), Make(1), Make(2), Make(3), Make(4), Make(5)};
    CHECK(A->Apply({{}, Values, {}}));
    auto Saved = A->Snapshot();
    CHECK(Saved && Saved->Size() == 6 && Saved->Revision == 1 && Saved->Dimension == ESpaceDimType::Space2D);
    std::weak_ptr<const FRenderScenePacket> Weak = Saved;
    std::weak_ptr<const FRenderProxyPage> Page = Saved->Pages.front();
    CheckRejection(*A);
    CheckBatches(*B);
    CHECK(A->Snapshot() == Saved && B->Snapshot()->Size() == 0);

    CHECK(Manager.BeginUninstall("RenderScene").IsPending());
    CHECK(!Registry.Acquire<IRenderSceneService>() && !Service->CreateScene(ESpaceDimType::Space2D));
    CHECK(!A->Apply({}) && A->Snapshot() == Saved);
    Service->DestroyScene(B);
    Service->DestroyScene(A);
    CHECK(Manager.Poll().IsPending());
    Service.Reset();
    CHECK(Manager.Wait() && !Manager.InstalledCount() && !Registry.Count());

    CHECK(Saved->Size() == 6 && Weak.lock() == Saved && Page.lock() == Saved->Pages.front());
    for (const auto& Value : Values)
    {
        const auto& Rows = Saved->Pages.front()->Proxies;
        CHECK(std::find(Rows.begin(), Rows.end(), Value) != Rows.end());
    }
    Saved.reset();
    CHECK(Weak.expired() && Page.expired());
    Weak.reset();
    Page.reset();
    CHECK(Manager.InstallBatch(Plugins, Directory));
    CHECK(Manager.UninstallAll() && !Registry.Count());
    return 0;
}
