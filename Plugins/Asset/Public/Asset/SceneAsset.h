// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Asset/AssetTypes.h>

#include <array>
#include <cstdint>
#include <string>
#include <variant>
#include <vector>

namespace Maho
{
// A scene and a prefab are the same reusable definition. A mount owns one
// instance of another definition. Keys are persistent within a definition.
using FScenePath = std::vector<std::uint64_t>; // mount keys, then local node key
using FSceneValue = std::variant<bool, std::int64_t, double, std::string, FAssetGuid>;

struct FSceneField
{
    std::string Name;
    FSceneValue Value;
    bool operator==(const FSceneField&) const = default;
};

struct FSceneComponent
{
    std::string Type;
    std::uint32_t Version = 1;
    std::vector<FSceneField> Fields;
    bool operator==(const FSceneComponent&) const = default;
};

struct FSceneRole
{
    std::string Name;
    std::string TargetType; // optional required component on the target
    bool Required = true;
    bool operator==(const FSceneRole&) const = default;
};

struct FScenePose
{
    std::array<double, 3> Position{};
    std::array<float, 4> Rotation{0, 0, 0, 1}; // XYZW, unit quaternion
    std::array<float, 3> Scale{1, 1, 1};
    std::int32_t Floor = 0;
    bool operator==(const FScenePose&) const = default;
};

struct FSceneNode
{
    std::uint64_t Key = 0;
    std::uint64_t Parent = 0; // local key, 0 denotes a root
    FScenePose Local;
    std::array<float, 3> HalfExtents{.5f, .5f, .5f};
    std::vector<FSceneComponent> Components;
    std::vector<FSceneRole> Roles;
    FAssetGuid Prefab{}; // optional mount. Nested roots attach to this node.
    bool operator==(const FSceneNode&) const = default;
};

struct FSceneBinding
{
    FScenePath Source;
    std::string Role;
    FScenePath Target;
    bool operator==(const FSceneBinding&) const = default;
};

struct FSceneOverride
{
    FScenePath Target;
    std::string Type;
    FSceneField Field;
    bool operator==(const FSceneOverride&) const = default;
};

struct FSceneAsset
{
    FAssetGuid Guid;
    std::vector<FSceneNode> Nodes;
    std::vector<FSceneBinding> Bindings;
    std::vector<FSceneOverride> Overrides;
    bool operator==(const FSceneAsset&) const = default;
};
} // namespace Maho
