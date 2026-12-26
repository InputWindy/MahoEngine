// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Asset/AssetTypes.h>
#include <Math/SpaceTraits.h>

#include <cstdint>

namespace Maho::Gameplay
{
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

struct FStaticMeshProxy
{
    FAssetGuid Mesh{};
    FAssetGuid Material{};
    std::uint32_t Section = 0;
    bool operator==(const FStaticMeshProxy&) const noexcept = default;
};

struct FSkeletalMeshProxy
{
    FAssetGuid Mesh{};
    FAssetGuid Material{};
    // Empty for bind pose. Otherwise the producer freezes the referenced palette
    // alongside the scene. No pointers back into an animation world.
    FAssetGuid Pose{};
    std::uint64_t PoseRevision = 0;
    std::uint32_t Section = 0;
    bool operator==(const FSkeletalMeshProxy&) const noexcept = default;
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
