// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Asset/SceneAsset.h>
#include <ECS/EntityGuid.h>

#include <functional>
#include <memory>
#include <span>
#include <unordered_map>

namespace Maho
{
// Pure input. Returned definitions must stay immutable and alive throughout
// composition. No provider or asset pointers escape into the plan.
using FSceneAssetResolver = std::function<const FSceneAsset*(FAssetGuid)>;

struct FSceneCompositionLimits
{
    std::size_t MaxNodes = 1'000'000;
    std::size_t MaxDepth = 128;
    std::size_t MaxItems = 4'000'000; // expanded fields, components, roles, bindings and overrides
    std::size_t MaxBytes = 256u << 20; // expanded strings
};

struct FSceneRoleTarget
{
    std::string Role;
    FEntityGuid Target;
    bool operator==(const FSceneRoleTarget&) const = default;
};

struct FScenePlanNode
{
    FEntityGuid Guid;
    FEntityGuid Parent;
    FAssetGuid Definition;
    std::uint64_t Key = 0;
    FScenePose Local;
    std::array<float, 3> HalfExtents{};
    std::vector<FSceneComponent> Components;
    std::vector<FSceneRoleTarget> Bindings;
    [[nodiscard]] FEntityGuid Target(std::string_view Role) const noexcept
    {
        for (const auto& Binding : Bindings)
            if (Binding.Role == Role) { return Binding.Target; }
        return {};
    }
    bool operator==(const FScenePlanNode&) const = default;
};

// The instance namespace and the full stable path determine identity.
// No identity is derived from display names, array order or transforms.
[[nodiscard]] FEntityGuid SceneNodeGuid(FEntityGuid Instance, std::span<const std::uint64_t> Path) noexcept;

class FScenePlan
{
public:
    [[nodiscard]] FEntityGuid Instance() const noexcept { return Data ? Data->Root : FEntityGuid{}; }
    [[nodiscard]] std::span<const FScenePlanNode> Nodes() const noexcept
    {
        return Data ? std::span<const FScenePlanNode>(Data->Rows) : std::span<const FScenePlanNode>{};
    }
    [[nodiscard]] const FScenePlanNode* Find(FEntityGuid Guid) const noexcept
    {
        if (!Data) { return nullptr; }
        const auto It = Data->Index.find(Guid);
        return It == Data->Index.end() ? nullptr : &Data->Rows[It->second];
    }
private:
    friend bool ComposeScene(const FSceneAsset&, FEntityGuid, const FSceneAssetResolver&,
        FScenePlan&, std::string&, FSceneCompositionLimits);
    struct FData
    {
        FEntityGuid Root{};
        std::vector<FScenePlanNode> Rows;
        std::unordered_map<FEntityGuid, std::size_t, FEntityGuidHasher> Index;
    };
    // Assembly pins the exact immutable input. Copying a plan cannot duplicate
    // large component payloads or invalidate a previous revision.
    std::shared_ptr<const FData> Data;
};

// Parent-first deterministic order. Ancestors override nested defaults.
// Duplicate assignments within one definition are ambiguous and rejected.
// Failure preserves Out. Exceptions from the resolver are reported as failures.
[[nodiscard]] bool ComposeScene(const FSceneAsset& Asset, FEntityGuid Instance,
    const FSceneAssetResolver& Resolve, FScenePlan& Out, std::string& Error,
    FSceneCompositionLimits Limits = {});
} // namespace Maho
