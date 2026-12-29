// Copyright (c) 2026 Maho Engine contributors.
#include <GPUDriven/Backend.h>
#include <GPUDriven/VirtualGeometry.h>
#include <HZBRenderFeature/History.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <limits>
#include <memory>
#include <random>
#include <source_location>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using namespace Maho::GPUDriven;

#define CHECK(...) do { if (!(__VA_ARGS__)) { \
    std::fprintf(stderr, "GPUDrivenBackend line %d: %s\n", __LINE__, #__VA_ARGS__); \
    throw std::runtime_error("backend check failed"); \
} } while (false)

#include "GPUDrivenQuantizedCodecTests.h"

constexpr FAssetGuid Mesh{1, 1}, Character{1, 2}, Skeleton{1, 3}, Pose{1, 4}, InstanceStreamId{1, 5}, Atlas{1, 6};
constexpr FAssetGuid Base{2, 1}, Trim{2, 2}, Paint{2, 3}, Detail{2, 4};
constexpr FRenderLod Finest{0, 0, 0};
constexpr float Invalid = std::numeric_limits<float>::quiet_NaN();

FRenderProxy Place(FRenderProxyPayload Payload, std::uint32_t Mask = 1)
{
    FRenderProxy P;
    P.Object = 1; // Different kinds may share an entity.
    P.RelativePosition = {5, 6, 7};
    P.RelativeWorldAabb = FAabb3::FromCenterExtent(P.RelativePosition, {8, 9, 10});
    P.Payload = std::move(Payload);
    P.VisibilityMask = Mask;
    return P;
}

std::shared_ptr<FRenderScenePacket> Packet(std::initializer_list<FRenderProxy> Proxies)
{
    auto Result = std::make_shared<FRenderScenePacket>();
    Result->Origin = {1.e10, 2.e10, -3.e10};
    Result->Revision = 7;
    if (Proxies.size())
    {
        auto Page = std::make_shared<FRenderProxyPage>();
        Page->Proxies = Proxies;
        Result->Pages.push_back(std::move(Page));
    }
    return Result;
}

// The two sections deliberately reference slots in reverse order. The Y
// coordinate identifies the selected LOD independently of the pool offsets.
template<class Payload>
Payload Geometry(float Y, bool TwoSections)
{
    Payload Lod;
    Lod.Vertices.resize(TwoSections ? 4 : 3);
    for (std::size_t I = 0; I < Lod.Vertices.size(); ++I)
    {
        auto& P = Lod.Vertices[I].Position;
        P[0] = (I & 1) ? 1.f : -1.f;
        P[1] = Y;
        P[2] = (I & 2) ? 1.f : -1.f;
    }
    Lod.Indices = {0, 2, 1};
    if (TwoSections) Lod.Indices.insert(Lod.Indices.end(), {1, 2, 3});
    return Lod;
}

struct FData
{
    FMeshAssetMeta Meta, SkinMeta;
    std::array<FStaticMeshLodPayload, 3> Rigid{
        Geometry<FStaticMeshLodPayload>(0, true), Geometry<FStaticMeshLodPayload>(.25f, false),
        Geometry<FStaticMeshLodPayload>(.5f, false)};
    std::array<FStaticMeshLodPayload, 3> Dynamic = Rigid;
    std::array<FSkinnedMeshLodPayload, 1> Skin{Geometry<FSkinnedMeshLodPayload>(0, true)};
    std::array<FMeshSource, 3> Meshes;
    std::array<FMeshInstance, 3> Items{};
    FMeshInstanceStreamView Instances{InstanceStreamId, 8, Items};
    FShaderMatrix4 Bones = FVertexObjectData::Identity, Previous = FVertexObjectData::Identity;
    FPoseSource Palette{Pose, 3, Skeleton, {&Bones, 1}};
    std::array<float, 2> Hints{1.f, .5f};
    FHeightSource Height{Atlas, 16, 12, 3, 2, {2, 1}, 3, -1, Hints};
    std::array<FAssetGuid, 4> Materials{Detail, Trim, Paint, Base};

    FData()
    {
        for (int I = 0; I < 3; ++I) { Meta.BoundsMin[I] = -1; Meta.BoundsMax[I] = 1; }
        Meta.BoundingRadius = 2;
        Meta.MaterialSlots = {{"Base", Base}, {"Trim", Trim}};
        Meta.Lods = {{0, 4, 6, 0, 1.f, {{0, 3, 1}, {3, 3, 0}}},
                     {1, 3, 3, 0, .5f, {{0, 3, 1}}}, {2, 3, 3, 0, .25f, {{0, 3, 0}}}};
        SkinMeta = Meta;
        SkinMeta.bIsSkinned = true;
        SkinMeta.SkeletonGuid = Skeleton;
        SkinMeta.Lods.resize(1);
        Dynamic[0].Vertices[0].Position[1] = -.5f;
        Meshes[0] = {Mesh, 0, &Meta, Rigid, {}};
        Meshes[1] = {Mesh, 42, &Meta, Dynamic, {}};
        Meshes[2] = {Character, 0, &SkinMeta, {}, Skin};
        Bones[12] = 12;
        Previous[12] = 4;
    }
    FData(const FData&) = delete;
    FData& operator=(const FData&) = delete;

    FSceneInput Input(FRenderSceneSnapshot Snapshot) const
    {
        return {std::move(Snapshot), Meshes, {&Instances, 1}, {&Palette, 1}, {&Height, 1}, Materials};
    }
};

using FResult = std::shared_ptr<const FScene>;

FResult Build(const IBackend& Backend, const FSceneInput& In)
{
    std::string Error;
    auto Out = Backend.Build(In, Error);
    if (!Out) throw std::runtime_error(Error);
    CHECK(Out->Snapshot == In.Snapshot && std::ranges::equal(Out->Materials, In.Materials));
    std::size_t Cursor = 0;
    for (std::size_t I = 0; I < Out->Batches.size(); ++I)
    {
        const auto& Batch = Out->Batches[I];
        CHECK(Batch.First == Cursor && Batch.Count && Batch.Count <= Out->Candidates.size() - Cursor);
        for (std::uint32_t J = 0; J < Batch.Count; ++J)
        {
            const auto& C = Out->Candidates[Cursor++];
            CHECK(C.Batch == I && C.Draw.ObjectIndex < Out->Objects.size() && C.Draw.MaterialIndex < Out->Materials.size());
            CHECK(C.IndexCount && C.IndexCount % 3 == 0 && C.Draw.IndexOffset <= Out->Indices.size()
                && C.IndexCount <= Out->Indices.size() - C.Draw.IndexOffset);
            CHECK(C.Center[3] < C.HalfSize[3] && C.VisibilityMask);
            if (Batch.Geometry != EGeometry::Rigid) CHECK(C.Draw.ObjectIndex == Batch.ObjectIndex);
        }
    }
    CHECK(Cursor == Out->Candidates.size());
    return Out;
}

void Reject(const IBackend& Backend, const FSceneInput& In,
            const std::source_location Where = std::source_location::current())
{
    std::string Error;
    if (Backend.Build(In, Error) || Error.empty())
    {
        std::fprintf(stderr, "Expected rejection with a diagnostic at line %u\n", static_cast<unsigned>(Where.line()));
        throw std::runtime_error("bad input accepted or missing diagnostic");
    }
}

void DecodedEndpoint(const IBackend& Backend)
{
    FData Data;
    Data.Meta.BoundsMin[0] = -1000000.f;
    Data.Meta.BoundsMax[0] = .01f;
    Data.Meta.BoundingRadius = 1000001.f;
    for (auto& Lod : Data.Rigid)
        for (auto& V : Lod.Vertices)
            V.Position[0] = V.Position[0] < 0 ? -1000000.f : .01f;
    auto Proxy = Place(FStaticMeshProxy{Mesh});
    Proxy.RelativePosition = {};
    Proxy.RelativeWorldAabb = {{-1000000.f, -1, -1}, {.01f, 1, 1}};
    auto Input = Data.Input(Packet({Proxy}));
    Input.Meshes = Input.Meshes.first(1);
    const auto Source = Build(Backend, Input);
    const auto& Box = Source->QuantizationBounds.at(0);
    FQuantizedPosition Packed;
    CHECK(QuantizePosition(Data.Rigid[0].Vertices[1].Position, Box, Packed));
    const float Endpoint = DecodeQuantizedPosition(Packed, Box)[0];
    CHECK(Endpoint == .0625f);
    for (const auto& C : Source->Candidates)
    {
        CHECK(C.Center[0] + C.HalfSize[0] == Endpoint && C.Center[0] - C.HalfSize[0] <= -1000000.f);
        CHECK(C.HalfSize[1] == 1 && C.HalfSize[2] == 1);
    }
    FVirtualTree Tree;
    FVirtualGeometry Cut;
    std::string Error;
    CHECK(BuildVirtualTree(*Source, Tree, Error));
    CHECK(PrepareVirtualGeometry(*Source, Tree, {}, 1, Cut, Error));
    CHECK(Cut.Scene && !Cut.Scene->Candidates.empty());
    for (const auto& C : Cut.Scene->Candidates)
        CHECK(C.Center[0] + C.HalfSize[0] >= Endpoint && C.Center[0] - C.HalfSize[0] <= -1000000.f);
}

void Levels(const IBackend& Backend)
{
    FData Data;
    FStaticMeshProxy Static{Mesh};
    CHECK(Static.OverrideMaterials.SetMaterial(1, Paint));
    constexpr float Max = std::numeric_limits<float>::max();
    const std::array Screens{Max, std::nextafter(.5f, 1.f), .5f, std::nextafter(.25f, 1.f), .25f, 0.f};
    constexpr std::array Raw{0, 0, 1, 1, 2, 2};
    for (const auto Lod : {FRenderLod{}, FRenderLod{0, 2, 1}, FRenderLod{0, 2, -1},
                           FRenderLod{1, 1, 0}, FRenderLod{1, 2, -32768}, FRenderLod{0, 1, 32767}})
    {
        Static.Lod = Lod;
        const auto S = Build(Backend, Data.Input(Packet({Place(Static)})));
        CHECK(S->Objects.size() == 1 && S->Batches.size() == 1);
        for (std::size_t I = 0; I < Screens.size(); ++I)
        {
            const int Expected = std::clamp<int>(Raw[I] + Lod.Bias, Lod.Min, std::min<int>(2, Lod.Max));
            unsigned Hits = 0;
            for (const auto& C : S->Candidates)
            {
                if (!(Screens[I] > C.Center[3] && Screens[I] <= C.HalfSize[3])) continue;
                CHECK(C.Center[0] == 5 && C.HalfSize[2] == 10 && C.IndexCount == 3);
                CHECK(S->Vertices.at(C.Draw.VertexOffset).Position[1] == .25f * static_cast<float>(Expected));
                const auto First = S->Indices.at(C.Draw.IndexOffset);
                const auto Slot = Expected == 0 ? (First == 0 ? 1 : 0) : (Expected == 1 ? 1 : 0);
                CHECK(S->Materials[C.Draw.MaterialIndex] == (Slot ? Paint : Base));
                CHECK(!(Hits & (1u << Slot)));
                Hits |= 1u << Slot;
            }
            CHECK(Hits == (Expected == 0 ? 3u : Expected == 1 ? 2u : 1u));
        }
    }
}

const FBatch& BatchOf(const FScene& Scene, EGeometry Kind)
{
    const auto It = std::ranges::find(Scene.Batches, Kind, &FBatch::Geometry);
    CHECK(It != Scene.Batches.end());
    return *It;
}

void Mixed(const IBackend& Backend)
{
    FData Data;
    FInstancedStaticMeshProxy Instanced{Mesh, {}, {InstanceStreamId, 1, 2, 8}, Finest};
    CHECK(Instanced.OverrideMaterials.SetMaterial(1, Paint));
    CHECK(Data.Items[1].OverrideMaterials.SetMaterial(1, Detail));
    Data.Items[1].LocalTransform.Position = {2, 3, 4};
    Data.Items[1].LocalTransform.Rotation = FQuat::FromAxisAngle({0, 0, 1}, KPi / 4);
    Data.Items[2].LocalTransform.Position = {-1, 0, 0};
    auto Group = Place(Instanced, 0x80000001u);
    Group.Scale = {2, 3, 4};
    FFoliageProxy Leaves;
    Leaves.Mesh = Mesh;
    Leaves.Instances = {InstanceStreamId, 1, 1, 8};
    Leaves.Lod = Finest;
    FSplineMeshProxy Spline{Mesh, {}, {}, Finest};
    Spline.Segment.StartRollRad = .2f;
    Spline.Segment.EndRollRad = .6f;
    const auto Snapshot = Packet({
        Place(FStaticMeshProxy{Mesh, {}, Finest}, 1),
        Place(FSkeletalMeshProxy{Character, {}, Pose, 3, Finest}, 2),
        Place(FDynamicMeshProxy{Mesh, {}, 42, Finest}, 4),
        Place(FHLODProxy{Mesh, {}, 17, 2, Finest}, 8),
        Place(Spline, 16), Group, Place(Leaves, 32),
        Place(FLandscapeProxy{Atlas, Paint, {}, 5, 3}, 64),
        Place(FBillboardProxy{Atlas}),
        Place(FCameraProxy{}), Place(FLightProxy{}), Place(FSpriteProxy{Atlas}), Place(FDecalProxy{Base})});
    const auto S = Build(Backend, Data.Input(Snapshot));
    CHECK(S->Objects.size() == 9 && S->Batches.size() == 4 && S->Candidates.size() == 18);
    CHECK(BatchOf(*S, EGeometry::Rigid).Count == 12);
    for (const auto& Obj : S->Objects) CHECK(Obj.World == Obj.PreviousWorld);
    const auto& Skin = BatchOf(*S, EGeometry::Skin);
    CHECK(Skin.Count == 2 && S->SkinVertices.size() == 4 && Skin.Bones.at(0) == Data.Bones);
    const auto& Curve = BatchOf(*S, EGeometry::Spline).Spline;
    CHECK(Curve.Current.Min == -1 && Curve.Current.InverseLength == .5f
        && Curve.Current.StartRollRad == .2f && Curve.Previous.EndRollRad == .6f);
    const auto& Land = BatchOf(*S, EGeometry::Landscape);
    CHECK(Land.Heightmap == Atlas && Land.Count == 2 && Land.Tile.OffsetX == 3 && Land.Tile.OffsetY == 2
        && Land.Width == 16 && Land.Height == 12 && Land.Tile.Spacing == Data.Height.Spacing);

    unsigned Seen = 0;
    for (const auto& C : S->Candidates)
    {
        const auto Row = S->Materials[C.Draw.MaterialIndex];
        const auto& World = S->Objects[C.Draw.ObjectIndex].World;
        if (C.VisibilityMask == 64)
        {
            // Both levels must retain the final row and column of an odd-sized tile.
            CHECK(Row == Paint && C.IndexCount == (C.Center[3] == .5f ? 90u : 36u));
            const auto Indices = std::span(S->Indices).subspan(C.Draw.IndexOffset, C.IndexCount);
            CHECK(std::ranges::max(Indices) == 23);
            continue;
        }
        CHECK(C.IndexCount == 3);
        const bool IsTrim = S->Indices.at(C.Draw.IndexOffset) == 0;
        auto Expected = IsTrim ? Trim : Base;
        if (C.VisibilityMask == Group.VisibilityMask)
        {
            // A rotated instance under non-uniform parent scale has shear.
            for (unsigned Axis = 0; Axis < 3; ++Axis)
                CHECK(std::abs(C.Center[Axis] - World[12 + Axis]) < 1.e-5f);
            if (World[12] == 9)
            {
                const auto R = std::sqrt(.5f);
                CHECK(World[13] == 15 && World[14] == 23);
                CHECK(std::abs(World[1] - 3*R) < 1.e-5f && std::abs(World[4] + 2*R) < 1.e-5f);
                CHECK(std::abs(C.HalfSize[0] - 4*R) < 1.e-5f && std::abs(C.HalfSize[1] - 6*R) < 1.e-5f);
                if (IsTrim) { Expected = Detail; Seen |= 1; }
            }
            else
            {
                CHECK(World[12] == 3 && C.HalfSize[2] == 4);
                if (IsTrim) { Expected = Paint; Seen |= 2; }
            }
        }
        else if (C.VisibilityMask == 32)
        {
            CHECK(World[12] == 7);
            if (IsTrim) { Expected = Detail; Seen |= 4; }
        }
        else
        {
            CHECK(C.VisibilityMask == 1 || C.VisibilityMask == 2 || C.VisibilityMask == 4
                || C.VisibilityMask == 8 || C.VisibilityMask == 16);
            if (C.VisibilityMask == 1 || C.VisibilityMask == 4)
            {
                const bool Dynamic = C.VisibilityMask == 4;
                CHECK(S->Vertices.at(C.Draw.VertexOffset).Position[1] == (Dynamic ? -.5f : 0.f));
                Seen |= Dynamic ? 8u : 16u;
            }
        }
        CHECK(Row == Expected);
    }
    CHECK(Seen == 31);
    const auto Bind = Build(Backend, Data.Input(Packet({Place(FSkeletalMeshProxy{Character})})));
    CHECK(BatchOf(*Bind, EGeometry::Skin).Bones.at(0) == FVertexObjectData::Identity);

    // Earlier scenes retain their palette, row mapping and geometry after reuse and failure.
    Data.Bones[12] = -18;
    Data.Previous[12] = -3;
    Data.Skin[0].Vertices[0].Position[1] = .25f;
    Data.Materials[0] = {};
    Reject(Backend, Data.Input(Snapshot));
    CHECK(Skin.Bones.at(0)[12] == 12);
    CHECK(S->Materials.front() == Detail && S->SkinVertices.front().Position[1] == 0);
    CHECK(S->Snapshot->Size() == 13 && (*S->Snapshot)[5] == Group);
    CHECK(std::get<FBillboardProxy>((*S->Snapshot)[8].Payload).Texture == Atlas);
}

void SkinBlends(const IBackend& Backend)
{
    FData Data;
    auto HalfTurn = FVertexObjectData::Identity;
    HalfTurn[0] = HalfTurn[5] = -1;
    const std::array Opposed{FVertexObjectData::Identity, HalfTurn};
    const std::array Translated{Data.Bones, Data.Previous};
    Data.Palette.Bones = Opposed;
    auto& V = Data.Skin.front().Vertices.front();
    V.BoneIndices[1] = UINT16_MAX; // Inactive influences do not address the palette.
    V.BoneIndices[3] = 1;
    V.BoneWeights[0] = 49151;
    V.BoneWeights[3] = 16384;
    const auto Actor = Place(FSkeletalMeshProxy{Character, {}, Pose, 3, Finest});
    const auto Input = Data.Input(Packet({Actor}));
    const auto Valid = Build(Backend, Input);
    CHECK(Valid->Batches.front().Bones.at(1) == HalfTurn);

    // Both transforms are proper rotations. Equal normalized weights collapse
    // the XY plane even though each transform has determinant +1.
    V.BoneWeights[0] = V.BoneWeights[3] = 32768;
    Reject(Backend, Input);
    Data.Palette.Bones = Translated;
    CHECK(Build(Backend, Input)->Batches.front().Bones.at(1) == Data.Previous);
    CHECK(Valid->SkinVertices.front().BoneWeights[0] == 49151);

    // A shared pose can be used by objects with different LOD clamps. A
    // successful check of the finer LOD must not exempt the coarser one.
    Data.Palette.Bones = Opposed;
    std::array SkinLevels{Data.Skin.front(), Data.Skin.front()};
    SkinLevels[0].Vertices.front().BoneWeights[0] = 32767;
    Data.Meshes[2].Skinned = SkinLevels;
    auto Coarse = Data.SkinMeta.Lods.front();
    Coarse.LodIndex = 1;
    Coarse.ScreenSizeHint = .5f;
    Data.SkinMeta.Lods.push_back(Coarse);
    CHECK(Build(Backend, Input)->Candidates.size() == 2);
    auto Other = Place(FSkeletalMeshProxy{Character, {}, Pose, 3, {1, 1, 0}});
    Other.Object = Actor.Object + 1;
    Reject(Backend, Data.Input(Packet({Actor, Other})));
}

void SplineSweep(const IBackend& Backend)
{
    FData Data;
    FSplineMeshProxy Road{Mesh, {}, {}, Finest};
    // Centerline (t, t^2/2, 0) has unit speed and unit curvature at t=0.
    // Its reference up is transverse everywhere. The inside vertex at
    // radius one nevertheless has zero forward derivative at the start.
    Road.Segment.End = {1, .5f, 0};
    Road.Segment.EndTangent = {1, 1, 0};
    auto& Start = Data.Rigid.front().Vertices.front().Position;
    Start[1] = .75f;
    Start[2] = 0;
    CHECK(Build(Backend, Data.Input(Packet({Place(Road)})))->Batches.size() == 1);
    Start[1] = 1.f;
    Reject(Backend, Data.Input(Packet({Place(Road)})));
    // Roll moves the same point away from the center of curvature.
    Road.Segment.StartRollRad = KPi / 2.f;
    CHECK(Build(Backend, Data.Input(Packet({Place(Road)})))->Candidates.size() == 2);
    Start[1] = 0;
    Start[2] = -1.f;
    Reject(Backend, Data.Input(Packet({Place(Road)})));
}

void BadInputs(const IBackend& Backend)
{
    FData Data;
    const auto CheckBad = [&](FRenderProxyPayload Payload, std::source_location Where = std::source_location::current())
    {
        Reject(Backend, Data.Input(Packet({Place(std::move(Payload))})), Where);
    };
    const auto One = Place(FStaticMeshProxy{Mesh});
    const auto Empty = Build(Backend, Data.Input(Packet({})));
    CHECK(Empty->Candidates.empty() && Empty->Objects.empty());
    Reject(Backend, Data.Input({}));
    Reject(Backend, Data.Input(Packet({One, One})));
    auto Malformed = Packet({One});
    Malformed->Pages.push_back(nullptr);
    Reject(Backend, Data.Input(Malformed));
    Malformed = Packet({One});
    Malformed->Dimension = ESpaceDimType::Space2D;
    Reject(Backend, Data.Input(Malformed));
    auto Bad = One;
    Bad.VisibilityMask = 0;
    Reject(Backend, Data.Input(Packet({Bad})));
    Bad = One;
    Bad.Scale.Z = 0;
    Reject(Backend, Data.Input(Packet({Bad})));

    CheckBad(FStaticMeshProxy{Mesh, {}, {3, 4, 0}});
    CheckBad(FDynamicMeshProxy{Mesh, {}, 41});
    CheckBad(FHLODProxy{Mesh, {}, 0});
    CheckBad(FInstancedStaticMeshProxy{Mesh, {}, {InstanceStreamId, 0, 1, 7}});
    FFoliageProxy Leaves;
    Leaves.Mesh = Mesh;
    Leaves.Instances = {InstanceStreamId, 1, 3, 8};
    CheckBad(Leaves);
    Leaves.Instances.Count = 1;
    Data.Items[1].LocalTransform.Position.X = Invalid;
    CheckBad(Leaves);
    Data.Items[1] = {};
    CHECK(Data.Items[1].OverrideMaterials.SetMaterial(2, Paint));
    CheckBad(Leaves);
    Data.Items[1] = {};
    FSplineMeshProxy Spline{Mesh};
    Spline.Segment.StartTangent = {};
    CheckBad(Spline);
    CheckBad(FLandscapeProxy{Atlas, Paint, {}, 13, 2}); // One sample past the edge.
    CheckBad(FLandscapeProxy{Atlas, Paint, Trim, 4, 2});
    CheckBad(FSkeletalMeshProxy{Character, {}, Pose, 2});
    CheckBad(FSkeletalMeshProxy{Mesh});
    const FSkeletalMeshProxy Skinned{Character, {}, Pose, 3};
    Data.Palette.Skeleton = Mesh;
    CheckBad(Skinned);
    Data.Palette.Skeleton = Skeleton;
    Data.Skin.front().Vertices.front().BoneIndices[0] = 1;
    CheckBad(Skinned);
    Data.Skin.front().Vertices.front().BoneIndices[0] = 0;
    Data.Bones[12] = Invalid;
    CheckBad(Skinned);
    Data.Bones[12] = 12;

    FStaticMeshProxy Static{Mesh};
    CHECK(Static.OverrideMaterials.SetMaterial(2, Trim));
    CheckBad(Static);
    Static.OverrideMaterials = {};
    Data.Meshes[1].Revision = 0;
    CheckBad(Static);
    Data.Meshes[1].Revision = 42;
    Data.Rigid.back().Vertices.front().Position[0] = Invalid;
    CheckBad(Static);
    Data.Rigid.back().Vertices.front().Position[0] = -1;
    Data.Meta.Lods[2].ScreenSizeHint = .5f;
    CheckBad(Static);
    Data.Meta.Lods[2].ScreenSizeHint = .25f;
    Data.Rigid.front().Indices.front() = 4;
    CheckBad(Static);
    Data.Rigid.front().Indices.front() = 0;
    Data.Meta.Lods.front().Submeshes.back().IndexOffset = 2;
    CheckBad(Static);
    Data.Meta.Lods.front().Submeshes.back().IndexOffset = 3;
    Data.Materials[3] = Trim;
    CheckBad(Static);
    Data.Materials[3] = Atlas;
    CheckBad(Static);
    Data.Materials[3] = Base;
    CHECK(Build(Backend, Data.Input(Packet({One})))->Candidates.size() == 4);
}

// Publish independent packets in one lineage without requiring an ECS, an
// installed render service or a graphics device in this backend-only test.
FRenderSceneSnapshot PublishNext(const FRenderSceneSnapshot& BasePacket, std::initializer_list<FRenderProxy> Proxies)
{
    auto Next = Packet(Proxies);
    Next->Revision = BasePacket->Revision+1;
    std::vector<FRenderProxyChange> Changes;
    for (std::size_t I=0; I<Next->Size(); ++I)
    {
        const auto Key = (*Next)[I].Key();
        std::size_t Before = FRenderProxyChange::Missing;
        for (std::size_t J=0; J<BasePacket->Size(); ++J)
            if ((*BasePacket)[J].Key()==Key) { Before=J; break; }
        Changes.push_back({Key, Before, I});
    }
    FRenderScenePacket::SetChanges(BasePacket, Next, std::move(Changes));
    return Next;
}

void IdentityHistory(const IBackend& Backend)
{
    FData Data;
    using E = ERenderParticipation;
    constexpr auto AllViews = static_cast<unsigned>(E::MainView) | static_cast<unsigned>(E::Capture)
        | static_cast<unsigned>(E::ContributeGI);
    constexpr auto MainOnly = static_cast<unsigned>(E::MainView);
    auto& A=Data.Items[0];
    auto& B=Data.Items[1];
    A.Identity={0,1};
    B.Identity={1,1};
    A.LocalTransform.Position.X=-1;
    B.LocalTransform.Position.X=1;
    A.Intent.Set(E::MainView,false);
    A.VisibilityMask=1;
    FInstancedStaticMeshProxy Group{Mesh, {}, {InstanceStreamId, 0, 2, 8}, Finest};
    FFoliageProxy Grass;
    static_cast<FInstancedStaticMeshProxy&>(Grass)=Group;
    const auto Initial=Packet({Place(Group,3),Place(Grass,3)});
    const auto Old=Build(Backend,Data.Input(Initial));
    CHECK(Old->Identities.size()==4); // same stream, distinct proxy kinds
    B.Identity=A.Identity;
    Reject(Backend,Data.Input(Initial));
    B.Identity={1,0};
    Reject(Backend,Data.Input(Initial));
    B.Identity={1,1};

    std::vector<FVertexObjectData> Rows;
    const auto Resolve=[&](const FResult& Now, const FResult& Prior)
    {
        CHECK(ResolveObjectHistory(*Now,Prior.get(),Rows));
    };
    Resolve(Old,{});
    CHECK(Rows.size()==4 && std::ranges::all_of(Rows,[&](const auto& V) {return V.Padding[2]==AllViews;}));
    Resolve(Old,Old);
    CHECK(Rows.empty());
    const auto Independent=Build(Backend,Data.Input(Packet({Place(Group,3),Place(Grass,3)})));
    Resolve(Independent,Old);
    CHECK(Rows.size()==4 && Rows.front().Padding[2]==AllViews);

    const auto Update=[&]
    {
        Group.Instances.Revision=Grass.Instances.Revision=++Data.Instances.Revision;
        return std::array{Place(Grass,3),Place(Group,3)};
    };
    // Delete the unsubmitted publication. The two survivors retain source
    // identity, but do not retain the intermediate, nor its object positions.
    A.LocalTransform.Position.X=94;
    auto Proxies=Update();
    auto Skipped=PublishNext(Initial,{Proxies[0],Proxies[1]});
    const std::weak_ptr<const FRenderScenePacket> Weak=Skipped;
    A.LocalTransform.Position.X=-1;
    std::swap(A,B);
    Proxies=Update();
    const auto Reordered=Build(Backend,Data.Input(PublishNext(Skipped,{Proxies[0],Proxies[1]})));
    Skipped.reset();
    CHECK(Weak.expired() && !Reordered->Snapshot->ChangesSince(Initial));
    Resolve(Reordered,Old);
    CHECK(Rows.empty());

    // The table index and explicit/default binding may change without
    // changing a single effective material. Permuting actual section
    // bindings invalidates only the affected instance in each proxy.
    std::swap(Data.Materials[0],Data.Materials[3]);
    CHECK(A.OverrideMaterials.SetMaterial(0,Base));
    Proxies=Update();
    const auto SameMaterials=Build(Backend,Data.Input(PublishNext(Reordered->Snapshot,{Proxies[0],Proxies[1]})));
    Resolve(SameMaterials,Reordered);
    CHECK(Rows.empty());
    CHECK(A.OverrideMaterials.SetMaterial(0,Trim) && A.OverrideMaterials.SetMaterial(1,Base));
    Proxies=Update();
    const auto Rebound=Build(Backend,Data.Input(PublishNext(SameMaterials->Snapshot,{Proxies[0],Proxies[1]})));
    Resolve(Rebound,SameMaterials);
    CHECK(Rows.size()==4 && Rows[0].Padding[2]==AllViews && !Rows[1].Padding[2]
        && Rows[2].Padding[2]==AllViews && !Rows[3].Padding[2]);
    A.OverrideMaterials={};

    B.Intent.Set(E::MainView,true);
    B.VisibilityMask=3;
    B.LocalTransform.Position.X=2;
    ++A.Identity.Generation;
    Proxies=Update();
    const auto Moved=Build(Backend,Data.Input(PublishNext(Reordered->Snapshot,{Proxies[0],Proxies[1]})));
    Resolve(Moved,Old);
    CHECK(Rows.size()==4);
    for (const unsigned J : {0u,2u})
    {
        CHECK(Rows[J].Padding[2]==AllViews && Rows[J].World==Rows[J].PreviousWorld);
        CHECK(Rows[J+1].Padding[2]==MainOnly && Rows[J+1].Padding[1]==~1u);
        CHECK(Rows[J+1].World[12]==7 && Rows[J+1].PreviousWorld[12]==4);
    }
    Resolve(Moved,Moved);
    CHECK(Rows.empty());
    B.Intent.Set(E::VertexDisplacement,false);
    A.Identity={};
    Proxies=Update();
    const auto Anonymous=Build(Backend,Data.Input(PublishNext(Moved->Snapshot,{Proxies[0],Proxies[1]})));
    Resolve(Anonymous,Moved);
    CHECK(Rows.size()==4 && Rows[0].Padding[2]==AllViews && Rows[1].Padding[2]==AllViews);
    B.Identity={0,1};
    A.Identity={1,2};
    Data.Instances.Stream=Grass.Instances.Stream=Group.Instances.Stream=Atlas;
    Proxies=Update();
    const auto Replaced=Build(Backend,Data.Input(PublishNext(Anonymous->Snapshot,{Proxies[0],Proxies[1]})));
    Resolve(Replaced,Anonymous);
    CHECK(Rows.size()==4 && Rows[1].Padding[2]==AllViews);
    auto Missing=std::make_shared<FScene>(*Moved);
    Missing->Identities.clear();
    Resolve(Moved,Missing);
    CHECK(Rows.size()==4 && Rows[0].Padding[2]==AllViews);
    Missing->Identities.resize(1);
    CHECK(!ResolveObjectHistory(*Moved,Missing.get(),Rows));
    Missing->Identities=Moved->Identities;
    Missing->Identities[1].Object=Missing->Identities[0].Object;
    CHECK(!ResolveObjectHistory(*Moved,Missing.get(),Rows));
    CHECK(!ResolveObjectHistory(*Missing,Moved.get(),Rows));
}

#include "GPUDrivenLandscapeBackendTests.h"

void DeformationHistory(const IBackend& Backend)
{
    FData Data;
    auto Skin=Place(FSkeletalMeshProxy{Character,{},Pose,3,Finest});
    auto Spline=Place(FSplineMeshProxy{Mesh,{}, {},Finest});
    auto Land=Place(FLandscapeProxy{Atlas,Paint,{},5,3});
    const auto BasePacket=Packet({Skin,Spline,Land});
    const auto Old=Build(Backend,Data.Input(BasePacket));
    std::get<FSkeletalMeshProxy>(Skin.Payload).PoseRevision=++Data.Palette.Revision;
    Data.Bones[12]=-4;
    std::get<FSplineMeshProxy>(Spline.Payload).Segment.StartRollRad=.45f;
    Skin.RelativePosition.X=12;
    const auto Next=Build(Backend,Data.Input(PublishNext(BasePacket,{Spline,Land,Skin})));
    std::vector<FVertexObjectData> Rows;
    std::vector<std::uint32_t> Prior;
    CHECK(ResolveObjectHistory(*Next,Old.get(),Rows,&Prior));
    CHECK(Prior.size()==3 && Prior[0]==1 && Prior[1]==UINT32_MAX && Prior[2]==0);
    CHECK(Old->Batches[Prior[2]].Bones.front()[12]==12 && Next->Batches[2].Bones.front()[12]==-4);
    CHECK(Old->Batches[Prior[0]].Spline.Current.StartRollRad==0 && Next->Batches[0].Spline.Current.StartRollRad==.45f);
    CHECK(Rows.size()==3 && Rows[2].World[12]==12 && Rows[2].PreviousWorld[12]==5);
    Skin.Object+=std::uint64_t{1}<<32;
    const auto Respawn=Build(Backend,Data.Input(PublishNext(Next->Snapshot,{Skin,Spline,Land})));
    CHECK(ResolveObjectHistory(*Respawn,Next.get(),Rows,&Prior));
    CHECK(Prior.size()==3 && Prior[0]==UINT32_MAX && Prior[1]==0);
    CHECK(Rows.size()==3 && Rows[0].Padding[2] && !Rows[1].Padding[2]);
    CHECK(ResolveObjectHistory(*Respawn,Respawn.get(),Rows,&Prior) && Rows.empty() && Prior.empty());
}

void HistoryStress(const IBackend& Backend)
{
    constexpr std::uint32_t Count=32768;
    FData Data;
    std::vector<FMeshInstance> Items(Count);
    for (std::uint32_t I=0; I<Count; ++I)
    {
        Items[I].Identity={I,1};
        Items[I].LocalTransform.Position.X=I;
    }
    Data.Instances.Items=Items;
    FInstancedStaticMeshProxy Group{Mesh,{}, {InstanceStreamId,0,Count,Data.Instances.Revision},Finest};
    const auto Old=Build(Backend,Data.Input(Packet({Place(Group)})));
    const auto Next=[&](const char* Mode)
    {
        Group.Instances.Revision=++Data.Instances.Revision;
        const auto Input=Data.Input(PublishNext(Old->Snapshot,{Place(Group)}));
        std::array<double,11> Times{};
        std::string Error;
        const auto Result=Build(Backend,Input);
        for (auto& Elapsed:Times)
        {
            const auto Start=std::chrono::steady_clock::now();
            const auto Packed=Backend.Build(Input,Error);
            Elapsed=std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-Start).count();
            CHECK(Packed && Packed->Identities.size()==Count);
        }
        std::ranges::sort(Times);
        std::printf("gpu_driven_pack mode=%s objects=%u p50_us=%.3f p95_us=%.3f identity_bytes=%zu\n",
            Mode,Count,Times[5],Times[10],Result->Identities.capacity()*sizeof(FObjectIdentity));
        return Result;
    };
    const auto Identical=Next("republish");
    constexpr auto Target=Count/3;
    Items[Target].LocalTransform.Position.X+=.5;
    const auto Sparse=Next("one_move");
    std::ranges::reverse(Items);
    const auto Reverse=Next("reverse_one_move");
    std::mt19937 Permutation{67194};
    std::ranges::shuffle(Items,Permutation);
    const auto Shuffled=Next("shuffle_one_move");
    std::vector<FVertexObjectData> Rows;
    const auto Measure=[&](const FResult& Now, const char* Mode, bool Changed)
    {
        std::array<double,21> Times{};
        CHECK(ResolveObjectHistory(*Now,Old.get(),Rows));
        for (auto& Elapsed:Times)
        {
            const auto Start=std::chrono::steady_clock::now();
            CHECK(ResolveObjectHistory(*Now,Old.get(),Rows));
            Elapsed=std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-Start).count();
        }
        CHECK(Rows.size()==(Changed ? Count : 0u));
        for (const auto& Row : Now->Identities)
        {
            const auto Id=Row.Instance.Index, I=Row.Object;
            CHECK(Id<Count && I<Count && Old->Objects[Id].World[12]==static_cast<float>(Id+5));
            if (!Changed) continue;
            CHECK(Rows[I].PreviousWorld==Old->Objects[Id].World && Rows[I].Padding[2]==0);
            CHECK(Rows[I].World[12]==Rows[I].PreviousWorld[12]+(Id==Target ? .5f : 0.f));
        }
        std::ranges::sort(Times);
        std::printf("gpu_driven_history mode=%s objects=%u p50_us=%.3f p95_us=%.3f rows=%zu\n",
            Mode,Count,Times[10],Times[19],Rows.size());
    };
    Measure(Old,"reuse",false);
    Measure(Identical,"republish",false);
    Measure(Sparse,"one_move",true);
    Measure(Reverse,"reverse_one_move",true);
    Measure(Shuffled,"shuffle_one_move",true);
}

void IncrementalTransforms(const IBackend& Backend, unsigned Count)
{
    const unsigned Target = Count/3;
    FData Data;
    const std::array<FShaderFloat2,4> UVs{{{0,0},{1,0},{1,1},{0,1}}};
    const std::array Fields{FVertexChannel::UV(1,UVs)};
    const std::array<FMeshChannels,3> Extras{{{Fields},{},{}}};
    Data.Meshes[0].Channels=Extras;
    std::vector<FMeshInstance> Items(Count);
    for (unsigned I=0; I<Count; ++I)
    {
        Items[I].Identity = {Count-I, 5};
        Items[I].LocalTransform.Position.X = I;
    }
    Data.Instances.Items = Items;
    FInstancedStaticMeshProxy Group{Mesh,{}, {InstanceStreamId,0,Count,Data.Instances.Revision},Finest};
    auto Proxy = Place(Group);
    Proxy.Scale = {2,3,1};
    Proxy.RelativeWorldAabb = {{-10,-10,-10},{250000,20,20}};
    const std::array Displacements{.25f,.125f,.5f,0.f};
    const auto Input = [&](const auto& Scene)
    {
        auto In = Data.Input(Scene);
        In.MaterialDisplacements = Displacements;
        return In;
    };
    const auto BasePacket = Packet({Proxy});
    const auto Original = Build(Backend,Input(BasePacket));
    const auto Publish = [&](const auto& Before)
    {
        Group.Instances.Revision = ++Data.Instances.Revision;
        Proxy.Payload = Group;
        return PublishNext(Before,{Proxy});
    };
    const auto FirstPacket = Publish(BasePacket);
    Items[Target].LocalTransform.Position.X += .25;
    FMeshInstanceTransformChange Move{Proxy.Key(), Items[Target].Identity, Items[Target].LocalTransform};
    std::string Error;
    const auto Apply = [&](const FResult& From, const auto& Snapshot)
    {
        return Backend.UpdateTransforms(*From,Snapshot,{&Move,1},Error);
    };
    const auto Next = Apply(Original,FirstPacket);
    CHECK(Next && Error.empty() && Next->SharesRigidLayout(*Original));
    CHECK(Next->Identities.data()==Original->Identities.data() && Next->Vertices.data()==Original->Vertices.data()
        && Next->Indices.data()==Original->Indices.data() && Next->VertexDomains.data()==Original->VertexDomains.data());
    const auto Words = Original->Channels.Words();
    CHECK(Words.size()==4 && Next->Channels.Words().data()==Words.data());
    auto Edited = Next->Channels;
    CHECK(Edited.AppendVertex(4,Next->Channels,0) && Edited.Words().data()!=Words.data());
    CHECK(Edited.Words().size()==5 && Next->Channels.Words().size()==4);
    Edited = Next->Channels;
    CHECK(Edited.Append(4,4,Fields) && Edited.Words().size()==8 && Next->Channels.Words().size()==4);
    const auto ChangedPages = [](const auto& A, const auto& B)
    {
        unsigned Result = 0;
        for (std::size_t I=0; I<A.PageCount(); ++I) Result += A.Page(I).data()!=B.Page(I).data();
        return Result;
    };
    CHECK(ChangedPages(Next->Objects,Original->Objects)==1 && ChangedPages(Next->Candidates,Original->Candidates)==1);
    TSceneRows<FVertexObjectData> Motion;
    std::uint64_t Compared = 0;
    std::array<double,21> Pack{}, History{};
    using FClock = std::chrono::steady_clock;
    using FUs = std::chrono::duration<double,std::micro>;
    for (std::size_t I=0; I<Pack.size(); ++I)
    {
        const auto Start = FClock::now();
        const auto Trial = Apply(Original,FirstPacket);
        const auto Packed = FClock::now();
        CHECK(Trial && ResolveObjectHistory(*Trial,Original.get(),Motion,nullptr,Compared));
        const auto End = FClock::now();
        CHECK(Compared==Motion.PageSize && ChangedPages(Motion,Original->Objects)==1);
        Pack[I] = FUs(Packed-Start).count();
        History[I] = FUs(End-Packed).count();
    }
    std::ranges::sort(Pack);
    std::ranges::sort(History);
    std::printf("gpu_driven_incremental mode=delta count=%u candidates=%zu pack_p50_us=%.3f pack_p95_us=%.3f "
        "history_p50_us=%.3f history_p95_us=%.3f history_rows=%zu\n",
        Count,Next->Candidates.size(),Pack[10],Pack[19],History[10],History[19],std::size_t(Compared));
    std::vector<FVertexObjectData> FullMotion;
    for (std::size_t I=0; I<Pack.size(); ++I)
    {
        const auto Start = FClock::now();
        const auto Trial = Backend.Build(Input(FirstPacket),Error);
        const auto Packed = FClock::now();
        CHECK(Trial && ResolveObjectHistory(*Trial,Original.get(),FullMotion));
        const auto End = FClock::now();
        CHECK(FullMotion.size()==Count);
        Pack[I] = FUs(Packed-Start).count();
        History[I] = FUs(End-Packed).count();
    }
    std::ranges::sort(Pack);
    std::ranges::sort(History);
    std::printf("gpu_driven_incremental mode=full count=%u candidates=%zu pack_p50_us=%.3f pack_p95_us=%.3f "
        "history_p50_us=%.3f history_p95_us=%.3f history_rows=%zu\n",
        Count,Next->Candidates.size(),Pack[10],Pack[19],History[10],History[19],FullMotion.size());

    const auto Compare = [&](const auto& Result)
    {
        const auto Full = Build(Backend,Input(Result->Snapshot));
        CHECK(!Result->SharesRigidLayout(*Full));
        const auto Equal = [](const auto& A, const auto& B)
        {
            return std::ranges::equal(A,B,[](const auto& Left, const auto& Right)
            {
                return std::ranges::equal(std::as_bytes(std::span(&Left,1)),std::as_bytes(std::span(&Right,1)));
            });
        };
        CHECK(Equal(Result->Objects,Full->Objects) && Equal(Result->Candidates,Full->Candidates));
        std::vector<FVertexObjectData> Expected;
        CHECK(ResolveObjectHistory(*Full,Original.get(),Expected));
        CHECK(ResolveObjectHistory(*Result,Original.get(),Motion,nullptr,Compared) && Equal(Motion,Expected));
    };
    Compare(Next);
    // Identical content, distinct storage. Change pages on either side of
    // a directory boundary, also hitting the first and last row.
    const auto Across = Publish(FirstPacket);
    std::vector<FMeshInstanceTransformChange> Batch;
    for (auto I : {0u, 8191u, 8192u, Count-1u})
    {
        auto Local = Items[I].LocalTransform;
        Local.Position.Y += 1;
        Batch.push_back({Proxy.Key(),Items[I].Identity,Local});
    }
    const auto Boundary = Backend.UpdateTransforms(*Next,Across,Batch,Error);
    CHECK(Boundary && Error.empty() && ChangedPages(Boundary->Objects,Next->Objects)==4);
    CHECK(ResolveObjectHistory(*Boundary,Next.get(),Motion,nullptr,Compared));
    CHECK(Compared==Motion.PageSize*3+Count%Motion.PageSize);
    for (auto I : {0u, 8191u, 8192u, Count-1u})
    {
        CHECK(Boundary->Objects[I].World != Next->Objects[I].World);
        CHECK(std::as_const(Motion)[I].PreviousWorld == Next->Objects[I].World);
    }
    CHECK(std::as_const(Motion)[Target].World == Next->Objects[Target].World);
    const auto SecondPacket = Publish(FirstPacket);
    Items.back().LocalTransform.Position.Z = -1;
    Move = {Proxy.Key(),Items.back().Identity,Items.back().LocalTransform};
    const auto Last = Apply(Next,SecondPacket);
    CHECK(Last && Last->SharesRigidLayout(*Original));
    Compare(Last); // skipped the first transition, including a short final page
    CHECK(Compared==Motion.PageSize+Count%Motion.PageSize);
    CHECK(Original->Objects[Target].World[12]+.5f==Next->Objects[Target].World[12]);
    CHECK(Next->Objects.back().World[14]==7 && Last->Objects.back().World[14]==6);
    CHECK(!Apply(Original,SecondPacket) && !Error.empty()); // missed publication
    CHECK(!Apply(Next,Packet({Proxy})) && !Error.empty()); // unrelated source
    CHECK(!Apply(std::make_shared<FScene>(*Next),SecondPacket)); // an editable clone has no proof
    const std::array Duplicate{Move,Move};
    CHECK(!Backend.UpdateTransforms(*Next,SecondPacket,Duplicate,Error));
    ++Move.Identity.Generation;
    CHECK(!Apply(Next,SecondPacket));
    --Move.Identity.Generation;
    Move.LocalTransform.Scale.X=0;
    CHECK(!Apply(Next,SecondPacket));
    Move.LocalTransform=Items.back().LocalTransform;
    auto Altered=Proxy;
    Altered.VisibilityMask=2;
    CHECK(!Apply(Next,PublishNext(FirstPacket,{Altered})));
    auto Omitted=Packet({Proxy});
    Omitted->Revision=SecondPacket->Revision;
    FRenderScenePacket::SetChanges(FirstPacket,Omitted,{});
    CHECK(!Backend.UpdateTransforms(*Next,Omitted,{},Error));
    auto Truncated=Packet({Proxy});
    Truncated->Revision=SecondPacket->Revision;
    Truncated->Pages[0].reset();
    FRenderScenePacket::SetChanges(FirstPacket,Truncated,{{Proxy.Key(),0,0}});
    CHECK(!Apply(Next,Truncated));
    CHECK(Apply(Next,SecondPacket) && Error.empty()); // failure did not mutate either packet
    auto Editable = Last->Objects;
    auto& Escaped = Editable.back();
    const auto Frozen = Editable;
    Escaped.World[14] = -10.f;
    CHECK(Frozen.back().World[14]==6 && Last->Objects.back().World[14]==6);
    // A moving camera can share the publication without participating in
    // the geometry. A new camera key would have required a full rebuild.
    if (Count==10000)
    {
        auto Camera = Place(FCameraProxy{});
        FFoliageProxy Grass;
        static_cast<FInstancedStaticMeshProxy&>(Grass)=Group;
        auto Foliage = Place(Grass);
        const auto Mixed = Build(Backend,Input(Packet({Proxy,Camera,Foliage})));
        CHECK(Mixed->Batches.size()==1 && Mixed->Objects.size()==Count*2);
        Group.Instances.Revision = ++Data.Instances.Revision;
        Proxy.Payload = Group;
        Camera.RelativePosition.X += .25f;
        Grass.Instances=Group.Instances;
        Foliage.Payload=Grass;
        Items.back().LocalTransform.Position.X+=.5;
        const std::array Moves{FMeshInstanceTransformChange{Proxy.Key(),Items.back().Identity,Items.back().LocalTransform},
                               FMeshInstanceTransformChange{Foliage.Key(),Items.back().Identity,Items.back().LocalTransform}};
        const auto MixedPacket = PublishNext(Mixed->Snapshot,{Proxy,Camera,Foliage});
        const auto MixedNext = Backend.UpdateTransforms(*Mixed,MixedPacket,Moves,Error);
        CHECK(MixedNext && MixedNext->SharesRigidLayout(*Mixed));
        const auto Full = Build(Backend,Input(MixedPacket));
        CHECK(MixedNext->Objects[Count-1].World==Full->Objects[Count-1].World
            && MixedNext->Objects.back().World==Full->Objects.back().World);
    }
}

void ManyInstances()
{
    constexpr std::uint32_t Count = 8192;
    FResult Result;
    {
        auto Backend = CreateBackend();
        CHECK(Backend);
        FData Data;
        std::vector<FMeshInstance> Items(Count);
        for (std::uint32_t I = 0; I < Count; ++I) Items[I].LocalTransform.Position.X = I;
        Data.Instances.Items = Items;
        const auto Group = Place(FInstancedStaticMeshProxy{Mesh, {}, {InstanceStreamId, 0, Count, 8}});
        const auto Input = Data.Input(Packet({Group}));
        const auto Begin = std::chrono::steady_clock::now();
        std::string Error;
        Result = Backend->Build(Input, Error);
        const auto End = std::chrono::steady_clock::now();
        if (!Result) throw std::runtime_error(Error);
        std::printf("gpu_driven instances=%u candidates=%zu build_ms=%.3f\n", Count, Result->Candidates.size(),
            std::chrono::duration<double, std::milli>(End - Begin).count());
    }
    // Backend, input snapshot reference and all source arrays have gone away.
    CHECK(Result->Snapshot && Result->Snapshot->Revision == 7 && Result->Objects.size() == Count);
    CHECK(Result->Batches.size() == 1 && Result->Candidates.size() == 4 * Count);
    CHECK(Result->Vertices.size() == 10 && Result->Indices.size() == 12);
    std::vector<unsigned> PerInstance(Count);
    for (const auto& C : Result->Candidates)
    {
        CHECK(C.Draw.VertexOffset < 10 && C.Draw.IndexOffset <= 9 && C.IndexCount == 3);
        const auto X = Result->Objects.at(C.Draw.ObjectIndex).World[12] - 5;
        CHECK(X >= 0 && X < Count && X == std::floor(X));
        ++PerInstance[static_cast<std::size_t>(X)];
    }
    CHECK(std::ranges::all_of(PerInstance, [](unsigned N) { return N == 4; }));
}
} // namespace

int main()
try
{
    // This CPU-only host links GPUDrivenBackend without the HZB compute
    // feature. Alternate producers still have access to the history contract.
    HZB::FHistory History;
    constexpr FRHIExtent2D Grid{257,39};
    CHECK(History.Describe(Grid).MipLevels == 9 && History.RequiredBytes(Grid) == 10927 * 4);
    const std::array Pair{FRHITextureHandle{1,1}, FRHITextureHandle{2,1}};
    CHECK(History.Prepare(Pair, Grid, 0) && History.Current() == Pair[0] && !History.Previous().IsValid());
    History.Reset();
    CHECK(!History.Current().IsValid() && History.Poll() == ERDGSubmitStatus::Invalid);
    const auto Backend = CreateBackend();
    CHECK(Backend);
    TestGPUDrivenQuantizedCodec();
    FQuantizedVertexLayout Layout{};
    std::uint64_t Bytes{};
    CHECK(!Layout.Make(0, 1, false, Layout, Bytes) && !Layout.Make(1, 0, true, Layout, Bytes));
    CHECK(!Layout.Make(UINT64_MAX, 1, true, Layout, Bytes) && !Layout.Make(UINT32_MAX, 1, false, Layout, Bytes));
    CHECK(!Layout.Make(1, 65537, true, Layout, Bytes));
    CHECK(Layout.Make(1, 65536, true, Layout, Bytes) && Bytes == 48 + 24 * 65536);
    CHECK(Layout.Make(10, 2, false, Layout, Bytes) && Bytes == 224 && !Layout.Tangents
          && Layout.Normals == 24 && Layout.UVs == 34 && Layout.Bounds == 44);
    Levels(*Backend);
    DecodedEndpoint(*Backend);
    Mixed(*Backend);
    SkinBlends(*Backend);
    SplineSweep(*Backend);
    BadInputs(*Backend);
    IdentityHistory(*Backend);
    DeformationHistory(*Backend);
    LandscapeBindings(*Backend);
    HistoryStress(*Backend);
    IncrementalTransforms(*Backend,10000);
    IncrementalTransforms(*Backend,100000);
    ManyInstances();
    return 0;
}
catch (const std::exception& E)
{
    std::fprintf(stderr, "GPUDrivenBackend: %s\n", E.what());
    return 1;
}
