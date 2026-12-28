// Copyright (c) 2026 Maho Engine contributors.
#include <SceneFeature/SceneComposition.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <limits>
#include <string_view>

namespace
{
using namespace Maho;

#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "SceneComposition line %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

constexpr FEntityGuid Instance{ 1, 2 };

FEntityGuid Id(const FScenePath& Path) { return SceneNodeGuid(Instance, Path); }

FSceneNode Node(std::uint64_t Key, std::uint64_t Parent = 0, FAssetGuid Prefab = {})
{
    FSceneNode Result;
    Result.Key = Key;
    Result.Parent = Parent;
    Result.Prefab = Prefab;
    return Result;
}

struct FFixture
{
    FSceneAsset Room, Door, Leaf;

    FFixture()
    {
        Room.Guid = { 9, 1 };
        Door.Guid = { 9, 2 };
        Leaf.Guid = { 9, 3 };
        auto Board = Node(4);
        Board.Components = { { "Panel", 1, { { "Wood", std::string("Pine") }, { "Tint", 0.5 } } },
                             { "Bounds", 2, {} } };
        Leaf.Nodes = { Board };

        auto Controller = Node(7);
        Controller.Roles = { { "Panel", "Panel" }, { "Optional", "", false }, { "Frame", "Frame" } };
        Door.Nodes = { Node(1, 7, Leaf.Guid), Controller };
        Door.Bindings = { { { 7 }, "Panel", { 1, 4 } } };
        Door.Overrides = { { { 1, 4 }, "Panel", { "Wood", std::string("Oak") } } };

        auto Frame = Node(9);
        Frame.Components = { { "Frame", 1, {} }, { "Panel", 1, {} } };
        Room.Nodes = { Node(3, 9, Door.Guid), Frame, Node(2, 9, Door.Guid) };
        Room.Nodes[0].Local.Position[0] = 4;
        Room.Nodes[2].Local.Position[0] = -4;
        Room.Bindings = { { { 2, 7 }, "Frame", { 9 } }, { { 3, 7 }, "Frame", { 9 } },
                          { { 3, 7 }, "Panel", { 9 } } };
        Room.Overrides = { { { 2, 1, 4 }, "Panel", { "Wood", std::string("Walnut") } },
                           { { 2, 1, 4 }, "Panel", { "Tint", 0.25 } } };
    }

    bool Build(FScenePlan& Plan, std::string& Error) const
    {
        return ComposeScene(Room, Instance, [&](FAssetGuid Key) -> const FSceneAsset*
        {
            if (Key == Door.Guid) { return &Door; }
            return Key == Leaf.Guid ? &Leaf : nullptr;
        }, Plan, Error);
    }
};

bool TestIdentityAndLayers()
{
    // Words encoded as consecutive bytes 1..32 lock down persistent IDs.
    const FScenePath Keys{ 0x1817161514131211ull, 0x201f1e1d1c1b1a19ull };
    constexpr FEntityGuid Stable{ 0x1ef2ed09a9f03749ull, 0xb90cb608c025c571ull };
    CHECK(SceneNodeGuid({ 0x0807060504030201ull, 0x100f0e0d0c0b0a09ull }, Keys) == Stable);
    CHECK(!SceneNodeGuid({}, Keys).IsValid() && !Id({}).IsValid() && !Id({ 1, 0 }).IsValid());
    CHECK(!Id(FScenePath(130, 1)).IsValid());
    CHECK(Id({ 1, 23 }) != Id({ 12, 3 }) && Id({ 1, 23 }) != Id({ 23, 1 }));

    FFixture Input;
    FScenePlan Plan;
    std::string Error = "previous failure";
    CHECK(Input.Build(Plan, Error) && Error.empty() && Plan.Nodes().size() == 9);
    CHECK(Plan.Instance() == Instance && !Plan.Find({}));
    for (const auto& Row : Plan.Nodes())
    {
        CHECK(Plan.Find(Row.Guid) == &Row);
        if (Row.Parent.IsValid())
        {
            const auto* Parent = Plan.Find(Row.Parent);
            CHECK(Parent && Parent < &Row);
        }
    }
    const auto* Left = Plan.Find(Id({ 2, 7 }));
    const auto* Right = Plan.Find(Id({ 3, 7 }));
    const auto* Board = Plan.Find(Id({ 2, 1, 4 }));
    const auto* Other = Plan.Find(Id({ 3, 1, 4 }));
    CHECK(Left && Right && Board && Other && Board != Other);
    CHECK(Board->Parent == Id({ 2, 1 }) && Board->Definition == Input.Leaf.Guid);
    CHECK(Left->Parent == Id({ 2 }) && Right->Parent == Id({ 3 }));
    CHECK(Left->Bindings.size() == 2 && Left->Bindings[0].Role == "Frame");
    CHECK(Left->Target("Panel") == Board->Guid && Right->Target("Panel") == Id({ 9 }));
    CHECK(!Left->Target("Optional").IsValid() && Right->Target("Frame") == Id({ 9 }));
    const FSceneComponent Expected{ "Panel", 1, { { "Tint", 0.25 }, { "Wood", std::string("Walnut") } } };
    CHECK(Board->Components.size() == 2 && Board->Components[1] == Expected);
    CHECK(Other->Components.size() == 2 && Other->Components[1].Fields.size() == 2);
    CHECK(Other->Components[1].Fields[1].Value == FSceneValue(std::string("Oak")));

    FScenePlan Reordered;
    for (auto* Asset : { &Input.Room, &Input.Door, &Input.Leaf })
    {
        std::ranges::reverse(Asset->Nodes);
        std::ranges::reverse(Asset->Overrides);
        std::ranges::reverse(Asset->Bindings);
        for (auto& N : Asset->Nodes)
        {
            std::ranges::reverse(N.Components);
            std::ranges::reverse(N.Roles);
            for (auto& C : N.Components) { std::ranges::reverse(C.Fields); }
        }
    }
    CHECK(Input.Build(Reordered, Error) && std::ranges::equal(Plan.Nodes(), Reordered.Nodes()));
    std::swap(Input.Room.Nodes.front().Local, Input.Room.Nodes.back().Local);
    Input.Room.Guid.Low += 10;
    Input.Leaf.Guid.Low += 10;
    Input.Door.Nodes.back().Prefab = Input.Leaf.Guid;
    CHECK(Input.Build(Reordered, Error));
    for (const auto& Row : Plan.Nodes()) { CHECK(Reordered.Find(Row.Guid)); }
    CHECK(Reordered.Find(Id({ 2 }))->Local.Position[0] == 4);
    CHECK(Reordered.Find(Board->Guid)->Definition == Input.Leaf.Guid);
    CHECK(Reordered.Find(Board->Guid)->Components == Board->Components);
    return true;
}

bool TestFailures()
{
    const FFixture Valid;
    FScenePlan Plan;
    std::string Error;
    CHECK(Valid.Build(Plan, Error));
    const auto Saved = Plan;
    const auto* Previous = Plan.Nodes().data();
    const auto Preserved = [&]
    {
        return !Error.empty() && Plan.Nodes().data() == Previous && Plan.Instance() == Saved.Instance()
            && std::ranges::equal(Plan.Nodes(), Saved.Nodes()) && Plan.Find(Saved.Nodes().front().Guid) == Previous;
    };
    const auto Reject = [&](auto Change)
    {
        auto Bad = Valid;
        Change(Bad);
        Error.clear();
        return !Bad.Build(Plan, Error) && Preserved();
    };
    CHECK(Reject([](auto& A) { A.Room.Guid = {}; }));
    CHECK(Reject([](auto& A) { A.Room.Nodes[0].Key = 0; }));
    CHECK(Reject([](auto& A) { A.Room.Nodes[0].Key = 2; }));
    CHECK(Reject([](auto& A) { A.Room.Nodes[1].Parent = 2; }));
    CHECK(Reject([](auto& A) { A.Door.Nodes[0].Parent = 9; }));
    CHECK(Reject([](auto& A) { A.Leaf.Nodes[0].Prefab = A.Room.Guid; }));
    CHECK(Reject([](auto& A) { A.Leaf.Nodes[0].Prefab = A.Door.Guid; }));
    CHECK(Reject([](auto& A) { A.Leaf.Nodes[0].Prefab = A.Leaf.Guid; }));
    CHECK(Reject([](auto& A) { A.Room.Nodes[0].Local.Position[1] = std::numeric_limits<double>::infinity(); }));
    CHECK(Reject([](auto& A) { A.Room.Nodes[0].Local.Rotation = {}; }));
    CHECK(Reject([](auto& A) { A.Room.Nodes[0].Local.Scale[2] = std::numeric_limits<float>::quiet_NaN(); }));
    CHECK(Reject([](auto& A) { A.Room.Nodes[1].HalfExtents[0] = -1; }));
    CHECK(Reject([](auto& A) { A.Door.Nodes[1].Roles[1].Required = true; }));
    CHECK(Reject([](auto& A) { A.Door.Nodes[1].Roles[0].Name = "Frame"; }));
    CHECK(Reject([](auto& A) { A.Door.Nodes[1].Roles[0].TargetType = "Frame"; }));
    CHECK(Reject([](auto& A) { A.Room.Bindings[0].Role = "Unknown"; }));
    CHECK(Reject([](auto& A) { A.Room.Bindings[0].Target = {}; }));
    CHECK(Reject([](auto& A) { A.Room.Bindings[0].Source = { 9, 2, 7 }; }));
    CHECK(Reject([](auto& A) { A.Room.Bindings.push_back(A.Room.Bindings[0]); }));
    CHECK(Reject([](auto& A) { A.Room.Bindings.push_back({ { 3, 7 }, "Panel", { 3, 1, 4 } }); }));
    CHECK(Reject([](auto& A) { A.Room.Overrides.push_back(A.Room.Overrides[0]); }));
    CHECK(Reject([](auto& A) { A.Room.Overrides[0].Target = { 1, 4 }; }));
    CHECK(Reject([](auto& A) { A.Room.Overrides[0].Type = "Missing"; }));
    CHECK(Reject([](auto& A) { A.Room.Overrides[0].Field.Name = "Missing"; }));
    CHECK(Reject([](auto& A) { A.Room.Overrides[0].Field.Value = true; }));
    CHECK(Reject([](auto& A) { A.Room.Overrides[1].Field.Value = std::numeric_limits<double>::quiet_NaN(); }));
    CHECK(Reject([](auto& A) { A.Leaf.Nodes[0].Components[1].Type = "Panel"; }));
    CHECK(Reject([](auto& A) { A.Leaf.Nodes[0].Components[1].Version = 0; }));
    CHECK(Reject([](auto& A) { A.Leaf.Nodes[0].Components[0].Fields[0].Name = "Tint"; }));

    CHECK(!ComposeScene(Valid.Room, {}, {}, Plan, Error) && Preserved());
    CHECK(!ComposeScene(Valid.Room, Instance, {}, Plan, Error) && Preserved());
    CHECK(!ComposeScene(Valid.Room, Instance, [&](FAssetGuid) { return &Valid.Leaf; }, Plan, Error) && Preserved());
    CHECK(!ComposeScene(Valid.Room, Instance, [](FAssetGuid) -> const FSceneAsset* { throw 42; }, Plan, Error));
    CHECK(Preserved() && Error.find(Valid.Door.Guid.ToString()) != std::string::npos);
    CHECK(Valid.Build(Plan, Error) && Error.empty() && std::ranges::equal(Plan.Nodes(), Saved.Nodes()));
    return true;
}

bool TestLimits()
{
    FScenePlan Plan;
    std::string Error;
    FSceneAsset Root;
    Root.Guid = { 1, 1 };
    CHECK(ComposeScene(Root, Instance, {}, Plan, Error, { 0, 0, 0, 0 }) && Plan.Nodes().empty());

    FSceneAsset Child;
    Child.Guid = { 2, 2 };
    Child.Nodes = { Node(1) };
    Child.Nodes[0].Components = { { "C", 1, { { "F", std::string("abc") } } } };
    Child.Nodes[0].Roles = { { "R", "C" } };
    Child.Bindings = { { { 1 }, "R", { 1 } } };
    Root.Nodes = { Node(1, 0, Child.Guid), Node(2, 0, Child.Guid) };
    Root.Overrides = { { { 2, 1 }, "C", { "F", std::string("ok") } } };
    const auto Resolve = [&](FAssetGuid) { return &Child; };
    // Two copies of component + field + role + binding, plus one outer edit.
    // Eight string bytes per nested instance plus four for the edit.
    CHECK(ComposeScene(Root, Instance, Resolve, Plan, Error, { 4, 1, 9, 20 }));
    CHECK(!ComposeScene(Root, Instance, Resolve, Plan, Error, { 3, 1, 9, 20 }));
    CHECK(!ComposeScene(Root, Instance, Resolve, Plan, Error, { 4, 0, 9, 20 }));
    CHECK(!ComposeScene(Root, Instance, Resolve, Plan, Error, { 4, 1, 8, 20 }));
    CHECK(!ComposeScene(Root, Instance, Resolve, Plan, Error, { 4, 1, 9, 19 }));

    Root.Overrides.clear();
    Root.Nodes.clear();
    for (std::uint64_t I = 1; I <= 129; ++I) { Root.Nodes.push_back(Node(I, I == 129 ? 0 : I + 1)); }
    CHECK(ComposeScene(Root, Instance, {}, Plan, Error) && Plan.Nodes().front().Key == 129);
    Root.Nodes.push_back(Node(130, 1));
    CHECK(!ComposeScene(Root, Instance, {}, Plan, Error, { 1000, 1000 }));

    // Deep ownership and transform chains are bounded independently of input size.
    std::vector<FSceneAsset> Chain(130);
    for (std::size_t I = 0; I < Chain.size(); ++I)
    {
        Chain[I].Guid = { 1, I + 1 };
        Chain[I].Nodes = { Node(1) };
        if (I > 0) { Chain[I - 1].Nodes[0].Prefab = Chain[I].Guid; }
    }
    const auto Nested = [&](FAssetGuid G) { return &Chain.at(G.Low - 1); };
    CHECK(!ComposeScene(Chain[0], Instance, Nested, Plan, Error));
    CHECK(ComposeScene(Chain[1], Instance, Nested, Plan, Error));
    CHECK(Plan.Nodes().size() == 129 && Plan.Find(Id(FScenePath(129, 1))) == &Plan.Nodes().back());
    return true;
}

bool TestRepeatedInstances()
{
    constexpr std::size_t Count = 10'000;
    FSceneAsset Root, Child;
    Root.Guid = { 1, 1 };
    Child.Guid = { 1, 2 };
    Child.Nodes = { Node(1) };
    Child.Nodes[0].Roles = { { "Self", "" } };
    Child.Bindings = { { { 1 }, "Self", { 1 } } };
    for (std::size_t I = 1; I <= Count; ++I) { Root.Nodes.push_back(Node(I, 0, Child.Guid)); }
    std::size_t Calls = 0;
    const auto Resolve = [&](FAssetGuid) { ++Calls; return &Child; };
    FScenePlan Plan;
    std::string Error;
    const auto Start = std::chrono::steady_clock::now();
    CHECK(ComposeScene(Root, Instance, Resolve, Plan, Error));
    const auto Elapsed = std::chrono::steady_clock::now() - Start;
    CHECK(Calls == 1 && Plan.Nodes().size() == 2 * Count);
    for (std::size_t I = 1; I <= Count; ++I)
    {
        const auto* Row = Plan.Find(Id({ I, 1 }));
        CHECK(Row && Row->Parent == Id({ I }) && Row->Target("Self") == Row->Guid);
    }
    std::printf("Composed %zu instances (%zu nodes, %zu resolver calls) in %.3f ms\n",
        Count, Plan.Nodes().size(), Calls, std::chrono::duration<double, std::milli>(Elapsed).count());
    FScenePlan Copy;
    CHECK(ComposeScene(Root, { 1, 3 }, Resolve, Copy, Error));
    for (const auto& Row : Copy.Nodes()) { CHECK(!Plan.Find(Row.Guid)); }
    return true;
}
} // namespace

int main()
{
    return TestIdentityAndLayers() && TestFailures() && TestLimits() && TestRepeatedInstances() ? 0 : 1;
}
