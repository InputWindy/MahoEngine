// Copyright (c) 2026 Maho Engine contributors.
#include <MahoPlugins.h>
#include <RenderScene/IRenderScene.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <numeric>
#include <optional>
#include <random>
#include <type_traits>
#include <variant>

#if __has_include(<GameplayFramework/GameplayFramework.h>) || __has_include(<ECS/IECS.h>) \
    || __has_include(<RenderComponent/RenderComponents.h>) || __has_include(<RenderFramework/RenderFramework.h>) \
    || __has_include(<RHI/IRHI.h>) || __has_include(<Runtime/EngineBase.h>)
#error A standalone render scene needs only Core and independent value types.
#endif

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using EKind = ERenderProxyKind;
constexpr std::size_t KindCount = std::variant_size_v<FRenderProxyPayload>;

#define CHECK(...) do { if (!(__VA_ARGS__)) { \
    std::fprintf(stderr, "RenderScene line %d: %s\n", __LINE__, #__VA_ARGS__); std::_Exit(EXIT_FAILURE); \
} } while (false)

FRenderProxy Make(std::size_t Index)
{
    FRenderProxy P{};
    P.Object = (Index / KindCount + 1) << 1;
    const FAssetGuid Id{1, Index + 1};
    const auto Kind = static_cast<EKind>(Index % KindCount);
    switch (Kind)
    {
    case EKind::Sprite: P.Payload = FSpriteProxy{Id}; break;
    case EKind::Billboard: P.Payload = FBillboardProxy{Id}; break;
    case EKind::StaticMesh: P.Payload = FStaticMeshProxy{Id}; break;
    case EKind::SkeletalMesh: P.Payload = FSkeletalMeshProxy{Id}; break;
    case EKind::Light: P.Payload = FLightProxy{}; break;
    case EKind::Camera: P.Payload = FCameraProxy{}; break;
    case EKind::Decal: P.Payload = FDecalProxy{Id}; break;
    case EKind::Landscape:
    {
        auto& Terrain = P.Payload.emplace<FLandscapeProxy>();
        Terrain.Heightmap = Id;
        Terrain.Material = {2, 1};
        Terrain.QuadsX = 64;
        Terrain.QuadsY = 32;
        break;
    }
    case EKind::Foliage:
    {
        auto& Batch = P.Payload.emplace<FFoliageProxy>();
        Batch.Mesh = Id;
        // The largest representable instance index is inclusive.
        Batch.Instances = {{2, 2}, std::numeric_limits<std::uint32_t>::max() - 3, 4, 1};
        break;
    }
    case EKind::HLOD:
    {
        auto& Group = P.Payload.emplace<FHLODProxy>();
        Group.Mesh = Id;
        Group.Cluster = P.Object;
        Group.Layer = 2;
        break;
    }
    case EKind::InstancedStaticMesh:
    {
        auto& Batch = P.Payload.emplace<FInstancedStaticMeshProxy>();
        Batch.Mesh = Id;
        Batch.Instances = {{2, 3}, 7, 32, 1};
        break;
    }
    case EKind::DynamicMesh:
    {
        auto& Dynamic = P.Payload.emplace<FDynamicMeshProxy>();
        Dynamic.Mesh = Id;
        Dynamic.GeometryRevision = 1;
        break;
    }
    case EKind::SplineMesh:
    {
        auto& Spline = P.Payload.emplace<FSplineMeshProxy>();
        Spline.Mesh = Id;
        break;
    }
    }
    CHECK(P.Key().Kind == Kind);
    return P;
}

void CheckRejection(IRenderScene& Scene)
{
    const auto Old = Scene.Snapshot();
    const auto Good = Make(0);
    const auto Existing = Good.Key();
    const auto Missing = Make(2 * KindCount).Key();
    const FRenderProxyKey Duplicate[]{Existing, Existing};
    CHECK(!Scene.Apply({{}, {}, Duplicate}));
    CHECK(!Scene.Apply({{}, {}, {&Missing, 1}}));
    CHECK(!Scene.Apply({{}, {&Good, 1}, {&Existing, 1}}));
    CHECK(!Scene.Apply({{0, 0, std::numeric_limits<double>::infinity()}, {}, {}}));
    FRenderProxy Values[]{Make(1), Make(2 * KindCount), {}};
    Values[0].SortingLayer = 77;
    // The freshly inserted item takes a slot vacated by this same batch.
    const auto Reject = [&](const FRenderProxy& Bad)
    {
        Values[2] = Bad;
        CHECK(!Scene.Apply({{}, Values, {&Existing, 1}}) && Scene.Snapshot() == Old);
        CHECK(Scene.Apply({{}, {&Good, 1}, {}}) && Scene.Snapshot() == Old);
    };
    Reject(Values[1]);
    // Give each invalid payload a distinct key from the other writes, so a
    // duplicate-key check alone cannot make a validation test pass.
    const auto Fresh = [](EKind Kind) { return Make(KindCount + static_cast<std::size_t>(Kind)); };
    auto P = Fresh(EKind::StaticMesh);
    P.Object = 0;
    Reject(P);
    P = Fresh(EKind::StaticMesh);
    P.VisibilityMask = 0;
    Reject(P);
    P = Fresh(EKind::StaticMesh);
    P.Intent.Flags |= 0x80000000u;
    Reject(P);
    P = Fresh(EKind::StaticMesh);
    P.RelativePosition.Z = std::numeric_limits<float>::quiet_NaN();
    Reject(P);
    P = Fresh(EKind::StaticMesh);
    P.RelativeWorldAabb = FAabb3::Empty();
    Reject(P);
    P = Fresh(EKind::StaticMesh);
    P.Rotation = {0, 0, 0, 0};
    Reject(P);
    const auto RejectField = [&]<class T, class U>(EKind Kind, U T::* Field, std::type_identity_t<U> Bad)
    {
        auto Invalid = Fresh(Kind);
        std::get<T>(Invalid.Payload).*Field = Bad;
        Reject(Invalid);
    };
    RejectField(EKind::Sprite, &FSpriteProxy::Texture, {});
    RejectField(EKind::SkeletalMesh, &FSkeletalMeshProxy::PoseRevision, 7);
    RejectField(EKind::Light, &FLightProxy::Intensity, -1);
    RejectField(EKind::Camera, &FCameraProxy::FarPlane, 0);
    RejectField(EKind::Decal, &FDecalProxy::Opacity, 2);
    RejectField(EKind::Landscape, &FLandscapeProxy::Heightmap, {});
    RejectField(EKind::Landscape, &FLandscapeProxy::Material, {});
    RejectField(EKind::Landscape, &FLandscapeProxy::QuadsX, 0);
    RejectField(EKind::Landscape, &FLandscapeProxy::QuadsY, 0);
    RejectField(EKind::HLOD, &FHLODProxy::Cluster, 0);
    RejectField(EKind::DynamicMesh, &FDynamicMeshProxy::GeometryRevision, 0);
    for (auto Field : {&FSplineMeshSegment::Start, &FSplineMeshSegment::End,
                       &FSplineMeshSegment::StartTangent, &FSplineMeshSegment::EndTangent})
    {
        FSplineMeshSegment Segment{};
        (Segment.*Field).Z = std::numeric_limits<float>::quiet_NaN();
        RejectField(EKind::SplineMesh, &FSplineMeshProxy::Segment, Segment);
    }
    for (auto Field : {&FSplineMeshSegment::StartRollRad, &FSplineMeshSegment::EndRollRad})
    {
        FSplineMeshSegment Segment{};
        Segment.*Field = std::numeric_limits<float>::infinity();
        RejectField(EKind::SplineMesh, &FSplineMeshProxy::Segment, Segment);
    }
    FSplineMeshSegment Point{};
    Point.End = Point.Start;
    Point.StartTangent = Point.EndTangent = FVec3{};
    RejectField(EKind::SplineMesh, &FSplineMeshProxy::Segment, Point);
    FSplineMeshSegment BadAxis{};
    BadAxis.ForwardAxis = static_cast<ESplineMeshAxis>(3);
    RejectField(EKind::SplineMesh, &FSplineMeshProxy::Segment, BadAxis);
    for (std::size_t I = 0; I < KindCount; ++I)
    {
        P = Fresh(static_cast<EKind>(I));
        std::visit([&](auto& V)
        {
            if constexpr (requires { V.Mesh; })
            {
                const auto Mesh = V.Mesh;
                V.Mesh = {};
                Reject(P);
                V.Mesh = Mesh;
            }
            if constexpr (requires { V.Instances; })
            {
                const auto Range = V.Instances;
                V.Instances = {{}, 7, 4, 1};
                Reject(P);
                V.Instances = {{2, 3}, 7, 0, 1};
                Reject(P);
                V.Instances = {{2, 3}, std::numeric_limits<std::uint32_t>::max() - 3, 5, 1};
                Reject(P);
                V.Instances = Range;
            }
            if constexpr (requires { V.Lod; })
            {
                V.Lod.Min = 2;
                V.Lod.Max = 1;
                Reject(P);
            }
        }, P.Payload);
    }

    struct FBad { operator FSpriteProxy() const { throw 1; } };
    try { P.Payload.emplace<FSpriteProxy>(FBad{}); }
    catch (int) {}
    // The standard permits either keeping the old value or becoming valueless.
    if (P.Payload.valueless_by_exception()) { Reject(P); }
}

// Independent oracle. Scan both immutable packets by logical identity, not
// by the provider's update order or its internal packing strategy.
void CheckChanges(const FRenderSceneSnapshot& Before, const FRenderSceneSnapshot& After, std::size_t Capacity)
{
    CHECK(!After->ChangesSince({}));
    const auto Same = After->ChangesSince(After);
    CHECK(Same && Same->empty());
    if (!Before) { return; }
    const auto Delta = After->ChangesSince(Before);
    CHECK(Delta);
    const auto Index = [](FRenderProxyKey Key)
    {
        return (Key.Object / 2 - 1) * KindCount + static_cast<unsigned>(Key.Kind);
    };
    std::vector<FRenderProxyChange> Expected(Capacity);
    for (std::size_t I = 0; I < Before->Size(); ++I)
    {
        const auto Key = (*Before)[I].Key();
        CHECK(Index(Key) < Capacity);
        Expected[Index(Key)].Before = I;
    }
    for (std::size_t I = 0; I < After->Size(); ++I)
    {
        const auto Key = (*After)[I].Key();
        CHECK(Index(Key) < Capacity);
        Expected[Index(Key)].After = I;
    }
    std::size_t Count = 0;
    for (const auto& Item : Expected)
    {
        if (Item.Before != Item.After || (!Item.IsAddition() && (*Before)[Item.Before] != (*After)[Item.After]))
        {
            ++Count;
        }
    }
    CHECK(Delta->size() == Count);
    for (const auto& Row : *Delta)
    {
        CHECK(Index(Row.Key) < Capacity);
        auto& Ref = Expected[Index(Row.Key)];
        CHECK(Ref.Before == Row.Before && Ref.After == Row.After);
        CHECK(!Row.IsAddition() || !Row.IsRemoval());
        if (!Row.IsAddition()) { CHECK((*Before)[Row.Before].Key() == Row.Key); }
        if (!Row.IsRemoval()) { CHECK((*After)[Row.After].Key() == Row.Key); }
        CHECK(Row.Before != Row.After || (*Before)[Row.Before] != (*After)[Row.After]);
        Ref = {}; // A duplicate entry can no longer match.
    }
}

// A new row takes a tail hole and moves twice. A modified row also moves.
// Both must be described once in terms of their final indices.
void CheckCompaction(IRenderScene& Scene)
{
    std::array<FRenderProxy, 10> Values;
    for (std::size_t I = 0; I < Values.size(); ++I) { Values[I] = Make(I * KindCount); }
    CHECK(Scene.Apply({{}, Values, {}}));
    const auto First = Scene.Snapshot();
    auto Edited = Values[8];
    Edited.VisibilityMask = 8;
    Edited.RelativePosition.X = 7;
    Edited.RelativeWorldAabb = {{6, -1, -1}, {8, 1, 1}};
    const FRenderProxyKey Removes[]{Values[1].Key(), Values[2].Key(), Values[7].Key(), Values[9].Key()};
    const FRenderProxy Writes[]{Edited, Make(10 * KindCount)};
    CHECK(Scene.Apply({{}, Writes, Removes}));
    const auto Second = Scene.Snapshot();
    CheckChanges(First, Second, 11 * KindCount);
    CHECK(Scene.Apply({{10, 20, 30}, {}, {}}));
    const auto Last = Scene.Snapshot();
    CHECK(Last->Origin != Second->Origin);
    const auto MovedOrigin = Last->ChangesSince(Second);
    CHECK(MovedOrigin && MovedOrigin->empty());
    CHECK(!Last->ChangesSince(First) && !First->ChangesSince(Last));
    CHECK(!FRenderScenePacket(*Second).ChangesSince(First));
    CHECK(!Last->ChangesSince(std::make_shared<FRenderScenePacket>(*Second)));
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
                const auto Id = (P.Object / 2 - 1) * KindCount + static_cast<unsigned>(P.Key().Kind);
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
                Entry->Intent.Flags = static_cast<std::uint32_t>(Step + Index) & FRenderIntent::AllFlags;
                std::visit([Step](auto& V)
                {
                    if constexpr (requires { V.Lod; })
                    {
                        V.Lod.Min = static_cast<std::uint8_t>(Step % 4);
                        V.Lod.Max = 3;
                        V.Lod.Bias = static_cast<std::int16_t>(static_cast<int>(Step % 5) - 2);
                    }
                    if constexpr (requires { V.Instances; }) { V.Instances.Revision = Step; }
                    if constexpr (requires { V.GeometryRevision; }) { V.GeometryRevision = Step; }
                    if constexpr (requires { V.Segment; }) { V.Segment.EndRollRad = 0.01f * static_cast<float>(Step); }
                }, Entry->Payload);
                Writes.push_back(*Entry);
            }
        }
        const auto Before = Scene.Snapshot();
        CHECK(Scene.Apply({{}, Writes, Deletes}));
        auto Packet = Scene.Snapshot();
        CHECK(Packet && Packet->Dimension == ESpaceDimType::Space3D && Packet->Revision == Step);
        Check(*Packet, Model);
        CheckChanges(Before, Packet, N);
        CHECK(Scene.Apply({{}, Writes, {}}) && Scene.Snapshot() == Packet);
        if (Held) { Check(*Held, Prior); }
        if (Step % 100 == 1) { Held = Packet; Prior = Model; }
    }
    CHECK(Scene.Snapshot()->Size() == 0);
    CHECK(Scene.Apply({{1, 2, 3}, {}, {}}));
    CHECK(Scene.Snapshot()->Revision == 1001 && Scene.Snapshot()->Origin == FVec3d{1, 2, 3});
}

void CheckIntent()
{
    using E = ERenderParticipation;
    constexpr E Bits[]{E::MainView, E::Capture, E::CastShadow, E::ReceiveShadow, E::ContributeGI,
                       E::VertexDisplacement};
    CHECK(FRenderIntent{}.Flags == 63u);
    // Every possible choice of inherit, exclude or include against all batch values.
    for (std::uint32_t Code = 0; Code < 729; ++Code)
    {
        FRenderIntentOverrides Intent;
        std::uint32_t Digits = Code;
        for (const auto Bit : Bits)
        {
            if (Digits % 3 != 0)
            {
                Intent.Set(Bit, Digits % 3 == 1);
                Intent.Set(Bit, Digits % 3 == 2); // Replacing an earlier decision must work both ways.
            }
            Digits /= 3;
        }
        CHECK(Intent.IsValid());
        for (std::uint32_t Flags = 0; Flags < 64; ++Flags)
        {
            const FRenderIntent Parent{Flags};
            const auto Result = Intent.Resolve(Parent);
            CHECK(Result.IsValid());
            Digits = Code;
            for (const auto Bit : Bits)
            {
                CHECK(Result.Allows(Bit) == (Digits % 3 ? Digits % 3 == 2 : Parent.Allows(Bit)));
                Digits /= 3;
            }
        }
    }
}

// Change only the geometry data, leaving the mesh, ordering and LOD untouched.
// A backend comparing just the common fields would keep publishing the old row.
void CheckGeometryChanges(IRenderScene& Scene)
{
    for (auto Kind : {EKind::Foliage, EKind::InstancedStaticMesh, EKind::DynamicMesh, EKind::SplineMesh})
    {
        auto Value = Make(static_cast<std::size_t>(Kind));
        const auto First = Value;
        const auto Key = Value.Key();
        CHECK(Scene.Apply({{}, {&Value, 1}, {}}));
        auto Held = Scene.Snapshot();
        CHECK(Held && Held->Size() == 1 && (*Held)[0] == First);
        std::visit([](auto& V)
        {
            if constexpr (requires { V.Instances; }) { ++V.Instances.Revision; }
            if constexpr (requires { V.GeometryRevision; }) { ++V.GeometryRevision; }
            if constexpr (requires { V.Segment; }) { V.Segment.StartRollRad = 0.5f; }
        }, Value.Payload);
        CHECK(Scene.Apply({{}, {&Value, 1}, {}}));
        auto Updated = Scene.Snapshot();
        CHECK(Updated && Updated != Held && Updated->Size() == 1 && (*Updated)[0] == Value);
        CheckChanges(Held, Updated, KindCount);
        CHECK(Scene.Apply({{}, {}, {&Key, 1}}));
        CheckChanges(Updated, Scene.Snapshot(), KindCount);
        CHECK((*Held)[0] == First && (*Updated)[0] == Value);
    }
}
} // namespace

int main()
{
    CheckIntent();
    FServiceRegistry Registry;
    FModuleManager Manager(Registry);
    const auto Directory = std::filesystem::current_path();
    CHECK(Manager.InstallBatch(Plugins, Directory));
    auto Service = Registry.Acquire<IRenderSceneService>();
    CHECK(Service && !Service->CreateScene(static_cast<ESpaceDimType>(99)));
    auto* A = Service->CreateScene(ESpaceDimType::Space2D);
    auto* B = Service->CreateScene(ESpaceDimType::Space3D);
    CHECK(A && B && A != B && !A->Snapshot() && !B->Snapshot());
    std::array<FRenderProxy, KindCount> Values{};
    for (std::size_t I = 0; I < Values.size(); ++I) { Values[I] = Make(I); }
    auto& Mesh = std::get<FStaticMeshProxy>(Values[1].Payload);
    auto& Skin = std::get<FSkeletalMeshProxy>(Values[2].Payload);
    auto& Foliage = std::get<FFoliageProxy>(Values[static_cast<std::size_t>(EKind::Foliage)].Payload);
    auto& Group = std::get<FHLODProxy>(Values[static_cast<std::size_t>(EKind::HLOD)].Payload);
    CHECK(Mesh.OverrideMaterials.SetMaterial(2, {3, 4}));
    Skin.OverrideMaterials = Mesh.OverrideMaterials;
    CHECK(Skin.OverrideMaterials.SetMaterial(0, {3, 6}));
    CHECK(Foliage.OverrideMaterials.SetMaterial(1, {3, 7}));
    CHECK(Group.OverrideMaterials.SetMaterial(3, {3, 8}));
    CHECK(A->Apply({{}, Values, {}}));
    auto Saved = A->Snapshot();
    CHECK(Saved && Saved->Size() == KindCount && Saved->Revision == 1 && Saved->Dimension == ESpaceDimType::Space2D);
    std::weak_ptr<const FRenderScenePacket> Weak = Saved;
    std::weak_ptr<const FRenderProxyPage> Page = Saved->Pages.front();
    CheckRejection(*A);
    CheckBatches(*B);
    CheckGeometryChanges(*B);
    CHECK(A->Snapshot() == Saved && B->Snapshot()->Size() == 0);
    auto* Other = Service->CreateScene(ESpaceDimType::Space2D);
    CHECK(Other);
    CheckCompaction(*Other);
    Service->DestroyScene(Other);
    Other = Service->CreateScene(ESpaceDimType::Space2D);
    CHECK(Other && Other->Apply({{}, Values, {}}));
    const auto Foreign = Other->Snapshot();
    CHECK(Foreign->Revision == Saved->Revision);
    Service->DestroyScene(Other);
    auto Next = Values;
    Next[2].Intent.Set(ERenderParticipation::CastShadow, false);
    CHECK(A->Apply({{}, Next, {}}));
    auto Published = A->Snapshot();
    CHECK(!Published->ChangesSince(Foreign));
    CheckChanges(Saved, Published, KindCount);
    CheckRejection(*A);
    CHECK(Published == A->Snapshot());
    CheckChanges(Saved, Published, KindCount);

    Mesh.OverrideMaterials = {};
    Skin.OverrideMaterials = {};
    Foliage.OverrideMaterials = {};
    Group.OverrideMaterials = {};
    CHECK(Manager.BeginUninstall("RenderScene").IsPending());
    CHECK(!Registry.Acquire<IRenderSceneService>() && !Service->CreateScene(ESpaceDimType::Space2D));
    CHECK(!A->Apply({}) && A->Snapshot() == Published);
    Service->DestroyScene(B);
    Service->DestroyScene(A);
    CHECK(Manager.Poll().IsPending());
    Service.Reset();
    CHECK(Manager.Wait() && !Manager.InstalledCount() && !Registry.Count());

    CHECK(Saved->Size() == KindCount && Weak.lock() == Saved && Page.lock() == Saved->Pages.front());
    CheckChanges(Saved, Published, KindCount);
    // The old controls now exist only in pages whose provider has unloaded.
    CHECK(Mesh.OverrideMaterials.SetMaterial(2, {3, 4}));
    Skin.OverrideMaterials = Mesh.OverrideMaterials;
    CHECK(Skin.OverrideMaterials.SetMaterial(0, {3, 6}));
    CHECK(Foliage.OverrideMaterials.SetMaterial(1, {3, 7}));
    CHECK(Group.OverrideMaterials.SetMaterial(3, {3, 8}));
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
