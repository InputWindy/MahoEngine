// Copyright (c) 2026 Maho Engine contributors.
#include <SceneFeature/SceneComposition.h>

#include <algorithm>
#include <cmath>
#include <exception>
#include <stdexcept>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace Maho
{
namespace
{
// TSceneFeature permits 128 edges below a root. Every mount consumes an
// edge, even when the nested root has no explicit local transform parent.
constexpr std::size_t KMaxDepth = 128;
constexpr std::size_t KUnplaced = static_cast<std::size_t>(-1);

struct FRoleSlot
{
    const FSceneRole* Declaration;
    FEntityGuid Target{};
};

// Sorted by local key. Children here denote composition ownership only.
// The transform hierarchy has a separate parent-first order in the result.
struct FSlot
{
    const FSceneNode* Node = nullptr;
    std::size_t Row = KUnplaced;
    std::size_t Depth = 0;
    bool Visiting = false;
    std::vector<FSlot> Children;
    std::vector<FRoleSlot> Roles;
};
using FScope = std::vector<FSlot>;

constexpr auto NodeKey = [](const FSlot& Slot) { return Slot.Node->Key; };
constexpr auto RoleName = [](const FRoleSlot& Role) -> const std::string& { return Role.Declaration->Name; };

template<class T, class F>
void Canonicalize(std::vector<T>& Values, F Key, const char* Duplicate)
{
    std::ranges::sort(Values, {}, Key);
    if (std::ranges::adjacent_find(Values, {}, Key) != Values.end()) { throw std::invalid_argument(Duplicate); }
}

template<class T, class K, class F>
T& Require(std::vector<T>& Values, const K& Key, F Projection, const char* Missing)
{
    auto It = std::ranges::lower_bound(Values, Key, {}, Projection);
    if (It == Values.end() || std::invoke(Projection, *It) != Key) { throw std::invalid_argument(Missing); }
    return *It;
}

FSlot& Follow(FScope& Scope, const FScenePath& Path)
{
    if (Path.empty() || Path.size() > KMaxDepth + 1) { throw std::invalid_argument("invalid node path length"); }
    auto* Level = &Scope;
    FSlot* Slot = nullptr;
    for (const auto Key : Path)
    {
        Slot = &Require(*Level, Key, NodeKey, "missing node in scene path");
        Level = &Slot->Children;
    }
    return *Slot;
}

void Consume(std::size_t& Remaining, std::size_t Count, const char* Error)
{
    if (Count > Remaining) { throw std::length_error(Error); }
    Remaining -= Count;
}

struct FComposer
{
    FEntityGuid Instance;
    const FSceneAssetResolver& Resolve;
    FSceneCompositionLimits Budget;
    std::vector<FScenePlanNode>& Rows;
    std::unordered_map<FEntityGuid, std::size_t, FEntityGuidHasher>& Index;
    std::unordered_map<FAssetGuid, const FSceneAsset*, FAssetGuidHasher> Definitions{};
    std::vector<FAssetGuid> Active{};
    FScenePath Path{};

    void Items(std::size_t Count)
    {
        Consume(Budget.MaxItems, Count, "scene item budget exceeded");
    }

    void Bytes(const std::string& Text)
    {
        Consume(Budget.MaxBytes, Text.size(), "scene string budget exceeded");
    }

    void CheckField(const FSceneField& Field)
    {
        Bytes(Field.Name);
        if (Field.Name.empty() || Field.Value.valueless_by_exception()) { throw std::invalid_argument("invalid field"); }
        if (const auto* Text = std::get_if<std::string>(&Field.Value)) { Bytes(*Text); }
        if (const auto* Number = std::get_if<double>(&Field.Value); Number && !std::isfinite(*Number))
        {
            throw std::invalid_argument("non-finite field " + Field.Name);
        }
    }

    void CopyInputs(FSlot& Slot, FScenePlanNode& Row)
    {
        const auto& Node = *Slot.Node;
        const auto Finite = [](auto Value) { return std::isfinite(Value); };
        double LengthSq = 0;
        for (double Value : Node.Local.Rotation) { LengthSq += Value * Value; }
        if (!std::ranges::all_of(Node.Local.Position, Finite) || !std::ranges::all_of(Node.Local.Scale, Finite)
            || !std::isfinite(LengthSq) || std::abs(LengthSq - 1.0) > 1e-4
            || !std::ranges::all_of(Node.HalfExtents, [](float V) { return std::isfinite(V) && V >= 0; }))
        {
            throw std::invalid_argument("invalid transform or extents at node " + std::to_string(Node.Key));
        }
        Row.Local = Node.Local;
        Row.HalfExtents = Node.HalfExtents;

        // Charge every expanded occurrence before copying variable-sized data.
        Items(Node.Components.size());
        Items(Node.Roles.size());
        for (const auto& Component : Node.Components)
        {
            Bytes(Component.Type);
            if (Component.Type.empty() || !Component.Version) { throw std::invalid_argument("invalid scene component"); }
            Items(Component.Fields.size());
            for (const auto& Field : Component.Fields) { CheckField(Field); }
        }
        Row.Components = Node.Components;
        Canonicalize(Row.Components, &FSceneComponent::Type, "duplicate component type");
        for (auto& Component : Row.Components)
        {
            Canonicalize(Component.Fields, &FSceneField::Name, "duplicate component field");
        }
        Slot.Roles.reserve(Node.Roles.size());
        for (const auto& Role : Node.Roles)
        {
            Bytes(Role.Name);
            Bytes(Role.TargetType);
            if (Role.Name.empty()) { throw std::invalid_argument("empty role name"); }
            Slot.Roles.push_back({ &Role });
        }
        Canonicalize(Slot.Roles, RoleName, "duplicate role");
    }

    void Emit(FScope& Scope, FSlot& Slot, const FSlot* Mount, std::size_t Ancestors)
    {
        if (Slot.Row != KUnplaced) { return; }
        if (Slot.Visiting) { throw std::invalid_argument("transform parent cycle"); }
        if (Ancestors > Budget.MaxDepth) { throw std::length_error("scene hierarchy too deep"); }
        Slot.Visiting = true;
        const auto& Node = *Slot.Node;
        const auto* Parent = Mount;
        if (Node.Parent)
        {
            auto& LocalParent = Require(Scope, Node.Parent, NodeKey, "missing transform parent");
            Emit(Scope, LocalParent, Mount, Ancestors + 1);
            Parent = &LocalParent;
        }
        Slot.Depth = Parent ? Parent->Depth + 1 : 0;
        if (Slot.Depth > Budget.MaxDepth) { throw std::length_error("scene hierarchy too deep"); }
        Slot.Row = Rows.size();
        Slot.Visiting = false;
        auto& Row = Rows.emplace_back();
        Row.Definition = Active.back();
        Row.Key = Node.Key;
        if (Parent) { Row.Parent = Rows[Parent->Row].Guid; }
        Path.push_back(Node.Key);
        Row.Guid = SceneNodeGuid(Instance, Path);
        Path.pop_back();
        if (!Row.Guid.IsValid() || !Index.emplace(Row.Guid, Slot.Row).second)
        {
            throw std::invalid_argument("invalid or colliding scene identity");
        }
        CopyInputs(Slot, Row);
    }

    void ApplyLayer(const FSceneAsset& Asset, FScope& Scope)
    {
        // No slots or fields move during this step. The address identifies a
        // destination only within this layer and never affects ordering.
        std::unordered_set<const void*> Written;
        for (const auto& Edit : Asset.Overrides)
        {
            Bytes(Edit.Type);
            CheckField(Edit.Field);
            auto& Row = Rows[Follow(Scope, Edit.Target).Row];
            auto& Component = Require(Row.Components, Edit.Type, &FSceneComponent::Type, "missing override component");
            auto& Field = Require(Component.Fields, Edit.Field.Name, &FSceneField::Name, "missing override field");
            if (Field.Value.index() != Edit.Field.Value.index()) { throw std::invalid_argument("override type mismatch"); }
            if (!Written.insert(&Field).second) { throw std::invalid_argument("duplicate override " + Edit.Field.Name); }
            Field.Value = Edit.Field.Value;
        }
        for (const auto& Binding : Asset.Bindings)
        {
            Bytes(Binding.Role);
            auto& Source = Follow(Scope, Binding.Source);
            auto& Role = Require(Source.Roles, Binding.Role, RoleName, "undeclared role");
            const auto& Target = Rows[Follow(Scope, Binding.Target).Row];
            const auto& Type = Role.Declaration->TargetType;
            if (!Type.empty() && !std::ranges::binary_search(Target.Components, Type, {}, &FSceneComponent::Type))
            {
                throw std::invalid_argument("missing target component " + Type + " for role " + Binding.Role);
            }
            if (!Written.insert(&Role).second) { throw std::invalid_argument("duplicate binding " + Binding.Role); }
            Role.Target = Target.Guid;
        }
    }

    const FSceneAsset& Lookup(FAssetGuid Guid)
    {
        if (std::ranges::find(Active, Guid) != Active.end())
        {
            throw std::invalid_argument("prefab reference cycle at " + Guid.ToString());
        }
        auto [It, New] = Definitions.try_emplace(Guid);
        if (New)
        {
            try { It->second = Resolve ? Resolve(Guid) : nullptr; }
            catch (...) { throw std::runtime_error("resolver failed for " + Guid.ToString()); }
            if (!It->second || It->second->Guid != Guid)
            {
                throw std::invalid_argument("missing or mismatched prefab " + Guid.ToString());
            }
        }
        return *It->second;
    }

    void Expand(const FSceneAsset& Asset, FScope& Scope, const FSlot* Mount)
    {
        Active.push_back(Asset.Guid);
        Consume(Budget.MaxNodes, Asset.Nodes.size(), "scene node budget exceeded");
        Items(Asset.Bindings.size());
        Items(Asset.Overrides.size());
        Scope.reserve(Asset.Nodes.size());
        for (const auto& Node : Asset.Nodes)
        {
            if (!Node.Key) { throw std::invalid_argument("zero scene node key"); }
            Scope.emplace_back().Node = &Node;
        }
        Canonicalize(Scope, NodeKey, "duplicate scene node key");
        for (auto& Slot : Scope) { Emit(Scope, Slot, Mount, 0); }
        for (auto& Slot : Scope)
        {
            if (!Slot.Node->Prefab.IsValid()) { continue; }
            Path.push_back(Slot.Node->Key);
            Expand(Lookup(Slot.Node->Prefab), Slot.Children, &Slot);
            Path.pop_back();
        }
        ApplyLayer(Asset, Scope);
        Active.pop_back();
    }

    void Finish(const FScope& Scope)
    {
        for (const auto& Slot : Scope)
        {
            auto& Row = Rows[Slot.Row];
            for (const auto& Role : Slot.Roles)
            {
                if (Role.Target.IsValid()) { Row.Bindings.push_back({ Role.Declaration->Name, Role.Target }); }
                else if (Role.Declaration->Required)
                {
                    throw std::invalid_argument("missing required role " + Role.Declaration->Name
                        + " on node " + std::to_string(Row.Key) + " (" + Row.Guid.ToString() + ")");
                }
            }
            if (!Slot.Children.empty()) { Finish(Slot.Children); }
        }
    }
};
} // namespace

FEntityGuid SceneNodeGuid(FEntityGuid Instance, std::span<const std::uint64_t> Path) noexcept
{
    if (!Instance.IsValid() || Path.empty() || Path.size() > KMaxDepth + 1) { return {}; }
    // Fixed-width little-endian words. Do not hash native object layout.
    std::array<char, (2 + KMaxDepth + 1) * 8> Data;
    std::size_t Size = 0;
    const auto Append = [&](std::uint64_t Value)
    {
        for (unsigned Shift = 0; Shift < 64; Shift += 8)
        {
            Data[Size++] = static_cast<char>((Value >> Shift) & 255);
        }
    };
    Append(Instance.High);
    Append(Instance.Low);
    for (auto Key : Path)
    {
        if (!Key) { return {}; }
        Append(Key);
    }
    return FEntityGuid::FromName(std::string_view(Data.data(), Size));
}

bool ComposeScene(const FSceneAsset& Asset, FEntityGuid Instance, const FSceneAssetResolver& Resolve,
    FScenePlan& Out, std::string& Error, FSceneCompositionLimits Limits)
{
    if (!Instance.IsValid() || !Asset.Guid.IsValid())
    {
        Error = "invalid scene instance or definition";
        return false;
    }
    Limits.MaxDepth = std::min(Limits.MaxDepth, KMaxDepth);
    try
    {
        auto Candidate = std::make_shared<FScenePlan::FData>();
        Candidate->Root = Instance;
        FComposer Composer{ Instance, Resolve, Limits, Candidate->Rows, Candidate->Index };
        FScope Scope;
        try
        {
            Composer.Expand(Asset, Scope, nullptr);
            Composer.Finish(Scope);
        }
        catch (const std::exception& Failure)
        {
            Error = Failure.what();
            if (!Composer.Active.empty()) { Error += " in " + Composer.Active.back().ToString(); }
            return false;
        }
        Out.Data = std::move(Candidate);
    }
    catch (const std::exception& Failure) { Error = Failure.what(); return false; }
    catch (...) { Error = "Scene composition failed"; return false; }
    Error.clear();
    return true;
}
} // namespace Maho
