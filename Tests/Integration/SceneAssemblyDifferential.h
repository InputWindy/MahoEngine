// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GameplayFramework/GameplayFramework.h>
#include <SceneFeature/SceneAssembly.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace MahoSceneDifferential
{
using namespace Maho;
inline constexpr auto Dimension = ESpaceDimType::Space3D;
inline constexpr unsigned Seed = 0x1ac735u;

struct FWeight { std::int64_t Value; };
struct FTint { std::int64_t Value; };

inline bool Bind(const FScenePlanNode& Node, FSceneRow& Row)
{
    for (const auto& C : Node.Components)
    {
        if (C.Fields.size() != 1 || C.Fields[0].Name != "Value") { return false; }
        const auto* V = std::get_if<std::int64_t>(&C.Fields[0].Value);
        if (!V) { return false; }
        if (C.Type == "Weight") { if (!Row.Set(FWeight{ *V })) { return false; } }
        else if (C.Type == "Tint") { if (!Row.Set(FTint{ *V })) { return false; } }
        else { return false; }
    }
    return true;
}

struct FForest
{
    std::mt19937 Random{ Seed };
    std::vector<FSceneNode> Nodes;
    std::uint64_t Serial = 0;

    // Draw from the specified engine directly so the same seed also reproduces
    // the sequence across standard libraries with different shuffle algorithms.
    std::size_t Pick(std::size_t Count) { return Random() % Count; }
    FSceneNode& Any() { return Nodes[Pick(Nodes.size())]; }

    void ChangeColumn(FSceneNode& Node)
    {
        auto& Columns = Node.Components;
        const std::string Type = Pick(2) ? "Tint" : "Weight";
        const auto It = std::ranges::find(Columns, Type, &FSceneComponent::Type);
        const auto Value = static_cast<std::int64_t>(Random());
        if (It == Columns.end()) { Columns.push_back({ Type, 1, { { "Value", Value } } }); }
        else if (Pick(2)) { Columns.erase(It); }
        else { It->Fields[0].Value = Value; }
    }

    void Move(FSceneNode& Node)
    {
        // Binary fractions and exact unit quaternions allow exact comparisons.
        auto& Local = Node.Local;
        Local.Position[Pick(3)] += .25 * static_cast<double>(1 + Pick(16));
        if (Pick(2)) { Local.Rotation = { .5f, .5f, .5f, .5f }; }
        else { Local.Rotation = { 0, 0, 1, 0 }; }
        Local.Scale[Pick(3)] = Pick(2) ? .5f : 2.f;
        Node.HalfExtents[Pick(3)] = .25f * static_cast<float>(1 + Pick(8));
    }

    void Add()
    {
        if (Nodes.size() >= 144) { return; }
        FSceneNode Node;
        // The low word is unique. Sorting by key differs from creation order.
        Node.Key = (static_cast<std::uint64_t>(Random()) << 32) | ++Serial;
        if (!Nodes.empty() && Pick(5)) { Node.Parent = Any().Key; }
        Move(Node);
        if (Pick(3)) { ChangeColumn(Node); }
        Nodes.push_back(std::move(Node));
    }

    void Remove()
    {
        if (Nodes.size() <= 40) { return; }
        const auto& Victim = Any();
        for (auto& N : Nodes) { if (N.Parent == Victim.Key) { N.Parent = Victim.Parent; } }
        Nodes.erase(Nodes.begin() + (&Victim - Nodes.data()));
    }

    void Reparent()
    {
        // Earlier insertion ranks always precede children, independent of
        // keys and of the actual order presented to the scene compiler.
        const auto I = 1 + Pick(Nodes.size() - 1);
        const auto Parent = Nodes[Pick(I)].Key;
        Nodes[I].Parent = Nodes[I].Parent == Parent ? 0 : Parent;
    }

    FSceneAsset Revision(std::size_t Round)
    {
        if (!Round) { while (Nodes.size() < 80) { Add(); } }
        switch (Round % 8)
        {
        case 0: break; // reorder only
        case 1: ChangeColumn(Any()); break;
        case 2: Move(Any()); break;
        case 3: Reparent(); break;
        case 4: for (auto N = 1 + Pick(7); N; --N) { Remove(); } break;
        case 5: for (auto N = 1 + Pick(7); N; --N) { Add(); } break;
        case 6: Remove(); Add(); break; // replace without growing
        case 7:
            for (auto N = 4 + Pick(20); N; --N)
            {
                switch (Pick(5))
                {
                case 0: Add(); break;
                case 1: Remove(); break;
                case 2: Reparent(); break;
                case 3: ChangeColumn(Any()); break;
                default: Move(Any()); break;
                }
            }
            break;
        }
        FSceneAsset Asset;
        Asset.Guid = { 909, 10 };
        Asset.Nodes = Nodes;
        for (auto I = Asset.Nodes.size(); I > 1; --I) { std::swap(Asset.Nodes[I - 1], Asset.Nodes[Pick(I)]); }
        return Asset;
    }
};

struct FObserved
{
    FEntityGuid Guid, Parent;
    std::uint32_t Depth{};
    FTransform3D Local, World;
    FVec3 Relative, Extents;
    FAabb3 Bounds;
    std::optional<std::int64_t> Weight, Tint;
    bool operator==(const FObserved&) const = default;
};

struct FSnapshot
{
    std::vector<FObserved> Rows;
    std::vector<FEntity> Handles; // compare handles only within one world
    bool operator==(const FSnapshot&) const = default;
};

struct FWorld
{
    TGameplayFramework<Dimension> Game;
    TSceneFeature<Dimension>* Scene = Game.AddFeature<TSceneFeature<Dimension>>();
    TSceneAssembly<Dimension> Assembly;

    bool Read(const FScenePlan& Plan, FSnapshot& Out) const
    {
        const auto& R = Game.GetRegistry();
        const auto Count = Plan.Nodes().size();
        const auto Stats = Scene->GetStats();
        if (Count != R.GetEntityCount() || Stats.TrackedNodeCount != Count || Stats.TrackedGuidCount != Count)
            return false;
        Out.Rows.clear();
        Out.Handles.clear();
        for (const auto& Node : Plan.Nodes())
        {
            const auto E = Scene->FindEntityByGuid(Node.Guid);
            const auto* Id = R.GetComponentConst<FEntityGuidComponent>(E);
            const auto* H = R.GetComponentConst<FHierarchyComponent>(E);
            const auto* L = R.GetComponentConst<FLocalTransform3DComponent>(E);
            const auto* W = R.GetComponentConst<FWorldTransform3DComponent>(E);
            const auto* B = R.GetComponentConst<FSceneBoundsComponent>(E);
            if (!Id || Id->Guid != Node.Guid || !H || !L || !W || !B || H->Parent != Scene->GetParent(E))
                return false;
            Out.Handles.push_back(E);
            auto& Row = Out.Rows.emplace_back();
            Row.Guid = Id->Guid;
            Row.Depth = H->Depth;
            if (H->Parent.IsValid())
            {
                const auto* Parent = R.GetComponentConst<FEntityGuidComponent>(H->Parent);
                const auto* Link = R.GetComponentConst<FHierarchyComponent>(H->Parent);
                if (!Parent || !Link || Row.Depth != Link->Depth + 1) { return false; }
                Row.Parent = Parent->Guid;
            }
            else if (Row.Depth) { return false; }
            if (Row.Parent != Node.Parent) { return false; }
            Row.Local = L->Value;
            Row.World = W->Absolute;
            Row.Relative = W->RelativePosition;
            Row.Extents = B->LocalHalfExtents;
            Row.Bounds = B->RelativeWorldAabb;
            if (const auto* V = R.GetComponentConst<FWeight>(E)) { Row.Weight = V->Value; }
            if (const auto* V = R.GetComponentConst<FTint>(E)) { Row.Tint = V->Value; }
        }
        return true;
    }
};

inline bool Run()
{
    constexpr std::size_t Rounds = 320;
    FForest Forest;
    FWorld Live;
    FScenePlan Previous;
    FSnapshot Before, Actual, Expected;
    std::string Error;
    std::size_t Round = 0, Retries = 0;
    const auto Fail = [&](const char* What)
    {
        std::fprintf(stderr, "Scene differential seed=%u round=%zu %s %s\n", Seed, Round, What, Error.c_str());
        return false;
    };
    if (!Live.Scene || !Live.Game.Initialize()) { return Fail("initialize"); }
    for (; Round < Rounds; ++Round)
    {
        FScenePlan Plan;
        if (!ComposeScene(Forest.Revision(Round), { 911, 8 }, {}, Plan, Error)) { return Fail("compose"); }
        const auto& R = Live.Game.GetRegistry();
        if (Round % 11 == 3)
        {
            // Reject the last changed row, after earlier edits have been staged.
            FEntityGuid Fault;
            for (const auto& Node : Plan.Nodes())
            {
                const auto* Old = Previous.Find(Node.Guid);
                if (!Old || *Old != Node) { Fault = Node.Guid; }
            }
            if (Fault.IsValid())
            {
                ++Retries;
                const auto Writes = R.GetWriteVersion();
                const auto Events = R.GetLifecycleEventSequence();
                bool Hit = false;
                const auto Reject = [&](const FScenePlanNode& Node, FSceneRow& Row)
                {
                    if (Node.Guid == Fault) { Hit = true; return false; }
                    return Bind(Node, Row);
                };
                if (Live.Assembly.Apply(*Live.Scene, Plan, Reject, Error) || !Hit || Error.empty()
                    || Writes != R.GetWriteVersion() || Events != R.GetLifecycleEventSequence()
                    || !Live.Read(Previous, Actual) || Actual != Before) { return Fail("rollback"); }
            }
        }

        FWorld Fresh;
        if (!Live.Assembly.Apply(*Live.Scene, Plan, Bind, Error)) { return Fail("apply"); }
        if (!Fresh.Scene || !Fresh.Game.Initialize() ||
            !Fresh.Assembly.Apply(*Fresh.Scene, Plan, Bind, Error)) { return Fail("rebuild"); }
        const auto Match = [&]
        {
            return Live.Read(Plan, Actual) && Fresh.Read(Plan, Expected) && Actual.Rows == Expected.Rows;
        };
        if (!Match()) { return Fail("published values"); }
        if (Round && Round % 8 == 0 && Live.Assembly.Stats().Edits) { return Fail("reorder wrote rows"); }
        for (std::size_t I = 0; I < Before.Rows.size(); ++I)
        {
            const auto Guid = Before.Rows[I].Guid;
            const auto Old = Before.Handles[I];
            if (Plan.Find(Guid) ? Live.Scene->FindEntityByGuid(Guid) != Old : R.IsAlive(Old))
                return Fail("entity lifetime");
        }
        if (Live.Game.Tick({}) != EGameplayTickResult::Success ||
            Fresh.Game.Tick({}) != EGameplayTickResult::Success || !Match()) { return Fail("tick"); }
        if (!Fresh.Assembly.Unload(*Fresh.Scene, Error)) { return Fail("unload reference"); }
        std::swap(Actual, Before);
        Previous = std::move(Plan);
    }
    if (!Live.Assembly.Unload(*Live.Scene, Error) || Live.Game.GetRegistry().GetEntityCount())
        return Fail("unload");
    std::printf("Scene differential seed=%u rounds=%zu retries=%zu\n", Seed, Rounds, Retries);
    return Retries > 0;
}
} // namespace MahoSceneDifferential
