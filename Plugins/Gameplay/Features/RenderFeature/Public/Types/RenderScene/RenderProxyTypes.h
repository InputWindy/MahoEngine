// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Asset/AssetTypes.h>
#include <Math/SpaceTraits.h>
#include <RenderScene/MeshInstances.h>
#include <RenderScene/MeshMaterials.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

namespace Maho::Gameplay
{
// Geometry constraints, never a cached view decision. Zero is the finest
// level. A positive bias selects coarser geometry. Min == Max pins a level.
struct FRenderLod
{
    std::uint8_t Min = 0;
    std::uint8_t Max = 255;
    std::int16_t Bias = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return Min <= Max; }
    [[nodiscard]] constexpr bool Contains(std::uint32_t Level) const noexcept
    {
        return Level >= Min && Level <= Max;
    }
    bool operator==(const FRenderLod&) const noexcept = default;
};

// Logical inputs only. Material may be omitted by sprite and mesh producers.
// Texture coordinates are in atlas space. The project defines the frame numbering.
struct FSpriteProxy
{
    FAssetGuid Texture{};
    FAssetGuid Material{};
    FVec4 UV{0, 0, 1, 1};
    FVec4 Tint{1, 1, 1, 1};
    std::uint32_t Frame = 0;
    bool operator==(const FSpriteProxy&) const noexcept = default;
};

enum class EBillboardFacing : std::uint8_t { ViewPlane, Camera, LockedAxis };
enum class EBillboardSize : std::uint8_t { World, Pixels };

// The anchor is the entity position. Pivot is normalized from the top left.
// World sizes use entity XY scale. Pixel sizes stay constant on the scene grid.
// The locked axis is in world space and remains vertical on the quad.
struct FBillboardProxy
{
    FAssetGuid Texture{};
    FVec2 Size{1, 1};
    FVec2 Pivot{.5f, .5f};
    FVec4 UV{0, 0, 1, 1};
    FVec4 Tint{1, 1, 1, 1};
    FVec3 Axis{0, 1, 0};
    EBillboardFacing Facing = EBillboardFacing::ViewPlane;
    EBillboardSize Units = EBillboardSize::World;

    [[nodiscard]] bool IsValid() const noexcept
    {
        return Texture.IsValid() && Size.IsFinite() && Size.X > 0 && Size.Y > 0
            && Pivot.X >= 0 && Pivot.X <= 1 && Pivot.Y >= 0 && Pivot.Y <= 1
            && UV.IsFinite() && Tint.IsFinite() && Tint.W >= 0 && Tint.W <= 1
            && Tint.X >= 0 && Tint.Y >= 0 && Tint.Z >= 0
            && Tint.X <= 65504 && Tint.Y <= 65504 && Tint.Z <= 65504
            && Facing <= EBillboardFacing::LockedAxis && Units <= EBillboardSize::Pixels
            && (Units != EBillboardSize::Pixels || Facing == EBillboardFacing::ViewPlane)
            && Axis.IsFinite() && (Facing != EBillboardFacing::LockedAxis
                || (std::isfinite(Axis.LengthSq()) && Axis.LengthSq() > KMathEpsilonSq));
    }
    bool operator==(const FBillboardProxy&) const noexcept = default;
};

struct FStaticMeshProxy
{
    FAssetGuid Mesh{};
    FMeshMaterialOverrides OverrideMaterials{};
    FRenderLod Lod{};
    [[nodiscard]] bool IsValid() const noexcept { return Mesh.IsValid() && Lod.IsValid(); }
    bool operator==(const FStaticMeshProxy&) const noexcept = default;
};

// Owned by an immutable render publication. Matrices are column-major,
// model * inverse bind in skeleton order, before the object transform.
struct FSkinPalette
{
    FAssetGuid Pose{};
    std::uint64_t Revision = 0;
    FAssetGuid Skeleton{};
    std::vector<std::array<float, 16>> Bones;
};

struct FSkeletalMeshProxy
{
    FAssetGuid Mesh{};
    FMeshMaterialOverrides OverrideMaterials{};
    // Empty for bind pose. Otherwise the producer freezes the referenced palette
    // alongside the scene. No pointers back into an animation world.
    FAssetGuid Pose{};
    std::uint64_t PoseRevision = 0;
    FRenderLod Lod{};
    // Optional. External pose sources retain their existing ID-only path.
    std::shared_ptr<const FSkinPalette> Palette{};
    [[nodiscard]] bool IsValid() const noexcept
    {
        return Mesh.IsValid() && Lod.IsValid() && (Pose.IsValid() || PoseRevision == 0)
            && (!Palette || (Pose.IsValid() && PoseRevision && Palette->Pose == Pose
                && Palette->Revision == PoseRevision && Palette->Skeleton.IsValid() && !Palette->Bones.empty()));
    }
    bool operator==(const FSkeletalMeshProxy&) const noexcept = default;
};

// One heightfield tile. Its local grid spans [0, QuadsX] x [0, QuadsY].
// The caller supplies world bounds for the full height range. An empty
// weightmap denotes a single layer.
struct FLandscapeProxy
{
    FAssetGuid Heightmap{};
    FAssetGuid Material{};
    FAssetGuid Weightmap{};
    std::uint32_t QuadsX = 0;
    std::uint32_t QuadsY = 0;
    FRenderLod Lod{};
    [[nodiscard]] bool IsValid() const noexcept
    {
        return Heightmap.IsValid() && Material.IsValid() && QuadsX && QuadsY && Lod.IsValid();
    }
    bool operator==(const FLandscapeProxy&) const noexcept = default;
};

// One shared slot table and LOD range per batch. The renderer can select
// different levels for individual instances in each view.
struct FInstancedStaticMeshProxy
{
    FAssetGuid Mesh{};
    FMeshMaterialOverrides OverrideMaterials{};
    FMeshInstanceRange Instances{};
    FRenderLod Lod{};

    [[nodiscard]] bool IsValid() const noexcept
    {
        return Mesh.IsValid() && Lod.IsValid() && Instances.IsValid();
    }
    bool operator==(const FInstancedStaticMeshProxy&) const noexcept = default;
};

// Distinct scene key and render policy, identical instance contract.
struct FFoliageProxy : FInstancedStaticMeshProxy
{
    bool operator==(const FFoliageProxy&) const noexcept = default;
};

// Mesh identifies runtime geometry. The producer keeps metadata, vertices
// and indices of this exact revision alive for all consuming graphs.
struct FDynamicMeshProxy
{
    FAssetGuid Mesh{};
    FMeshMaterialOverrides OverrideMaterials{};
    std::uint64_t GeometryRevision = 0;
    FRenderLod Lod{};

    [[nodiscard]] bool IsValid() const noexcept { return Mesh.IsValid() && GeometryRevision && Lod.IsValid(); }
    bool operator==(const FDynamicMeshProxy&) const noexcept = default;
};

enum class ESplineMeshAxis : std::uint8_t { X, Y, Z };

// One local-space cubic Hermite segment. Tangents are derivatives with
// respect to t in [0, 1]. ForwardAxis refers to the undeformed source mesh.
struct FSplineMeshSegment
{
    FVec3 Start{};
    FVec3 End{1, 0, 0};
    FVec3 StartTangent{1, 0, 0};
    FVec3 EndTangent{1, 0, 0};
    float StartRollRad = 0;
    float EndRollRad = 0;
    ESplineMeshAxis ForwardAxis = ESplineMeshAxis::X;

    [[nodiscard]] bool IsValid() const noexcept
    {
        return ForwardAxis <= ESplineMeshAxis::Z && Start.IsFinite() && End.IsFinite()
            && StartTangent.IsFinite() && EndTangent.IsFinite()
            && std::isfinite(StartRollRad) && std::isfinite(EndRollRad)
            && (Start != End || StartTangent != FVec3{} || EndTangent != FVec3{});
    }
    bool operator==(const FSplineMeshSegment&) const noexcept = default;
};

struct FSplineMeshProxy
{
    FAssetGuid Mesh{};
    FMeshMaterialOverrides OverrideMaterials{};
    FSplineMeshSegment Segment{};
    FRenderLod Lod{};

    [[nodiscard]] bool IsValid() const noexcept
    {
        return Mesh.IsValid() && Segment.IsValid() && Lod.IsValid();
    }
    bool operator==(const FSplineMeshProxy&) const noexcept = default;
};

// WorldPartition controls activation. Cluster identifies the source group in
// this world. Layer is the hierarchy layer, independent of the mesh's own Lod.
struct FHLODProxy
{
    FAssetGuid Mesh{};
    FMeshMaterialOverrides OverrideMaterials{};
    std::uint64_t Cluster = 0;
    std::uint32_t Layer = 0;
    FRenderLod Lod{};
    [[nodiscard]] bool IsValid() const noexcept { return Mesh.IsValid() && Cluster && Lod.IsValid(); }
    bool operator==(const FHLODProxy&) const noexcept = default;
};

enum class ELightKind : std::uint8_t { Directional, Point, Spot };

struct FLightProxy
{
    ELightKind Kind = ELightKind::Point;
    FVec3 Color{1, 1, 1};
    float Intensity = 1;
    float Range = 10;
    float OuterConeRad = KPi / 4;
    bool operator==(const FLightProxy&) const noexcept = default;
};

enum class ECameraProjection : std::uint8_t { Orthographic, Perspective };

struct FCameraProxy
{
    ECameraProjection Projection = ECameraProjection::Orthographic;
    float NearPlane = 0.1f;
    float FarPlane = 1000;
    float VerticalFovRad = KPi / 3;
    float OrthoHeight = 10;
    std::uint32_t ViewMask = ~0u;
    bool operator==(const FCameraProxy&) const noexcept = default;
};

struct FDecalProxy
{
    FAssetGuid Material{};
    FVec3 HalfExtents{1, 1, 1};
    float Opacity = 1;
    bool operator==(const FDecalProxy&) const noexcept = default;
};
} // namespace Maho::Gameplay
