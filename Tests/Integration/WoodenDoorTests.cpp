// Copyright (c) 2026 Maho Engine contributors.
#include <Asset/SceneAssetCodec.h>
#include <EntryPoint.h>
#include <GameplaySchema/GameplayFields.h>
#include <RenderFeature/RenderFeature.h>
#include <Runtime/EngineBase.h>
#include <SceneFeature/SceneAssembly.h>
#include <ScriptFeature/GameplayScripts.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <numbers>
#include <utility>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
constexpr auto Dim = ESpaceDimType::Space3D;
constexpr FEntityGuid Hall{81, 19};
constexpr FAssetGuid Oak{3, 1}, Walnut{3, 2};
using FScene = TSceneFeature<Dim>;
using FGame = TGameplayFramework<Dim>;
using FRenderer = TRenderFeature<Dim>;

#define CHECK(...) do { if (!(__VA_ARGS__)) { \
    std::fprintf(stderr, "WoodenDoor line %d: %s (assembly=%s, script=%s)\n", \
        __LINE__, #__VA_ARGS__, Error.c_str(), std::string(Scripts.Error()).c_str()); return false; } } while (false)

// Everything specific to a door belongs to this project, including the asset adapter.
struct FDoorDefinition { FEntityGuid Pivot; std::int32_t KeyCode; };
struct FDoorState { std::int32_t Degrees = 0; bool Locked = true; };

bool BindNode(const FScenePlanNode& Node, FSceneRow& Row)
{
    if (Node.Components.empty()) { return Node.Bindings.empty(); }
    if (Node.Components.size() != 1) { return false; }
    const auto& C = Node.Components.front();
    if (C.Version != 1) { return false; }
    if (C.Type == "Pivot") { return C.Fields.empty() && Node.Bindings.empty(); }
    if (C.Fields.size() != 1) { return false; }
    const auto& Field = C.Fields.front();
    if (C.Type == "Door" && Field.Name == "KeyCode")
    {
        const auto Id = Node.Target("Hinge");
        const auto* Key = std::get_if<std::int64_t>(&Field.Value);
        return Id.IsValid() && Node.Bindings.size() == 1 && Key && *Key > 0 && *Key <= INT32_MAX
            && Row.Set(FDoorDefinition{Id, static_cast<std::int32_t>(*Key)}) && Row.Seed(FDoorState{});
    }
    if (C.Type == "Panel" && Field.Name == "Mesh" && Node.Bindings.empty())
    {
        const auto* Id = std::get_if<FAssetGuid>(&Field.Value);
        if (!Id || !Id->IsValid()) { return false; }
        FStaticMeshComponent Mesh{};
        Mesh.Mesh = *Id;
        return Row.Set(Mesh);
    }
    return false;
}

// Gameplay owns this pivot's local rotation. The artist can still move its
// parent, change the mesh offset and put any number of children below it.
struct FHingeFeature final : IGameplayFeature
{
    explicit FHingeFeature(FScene& InScene) : Scene(InScene) {}
    FScene& Scene;
    std::string_view GetName() const noexcept override { return "HingePose"; }
    void OnTick(const FGameplayTickContext& Ctx) override
    {
        using FLocal = FLocalTransform3DComponent;
        if (!Ctx.Synchronize<FDoorDefinition, FDoorState, FLocal, FHierarchyComponent, FWorldTransform3DComponent>())
        {
            Ctx.Fail();
            return;
        }
        auto& R = *Ctx.Registry;
        std::as_const(R).Query().WithAll<FDoorDefinition, FDoorState>().ForEach(
            [&](FEntity, const FDoorDefinition& Door, const FDoorState& State)
            {
                const auto Pivot = Scene.FindEntityByGuid(Door.Pivot);
                const auto* Rest = R.GetComponentConst<FLocal>(Pivot);
                if (!Rest) { Ctx.Fail(); return; }
                const float Rad = static_cast<float>(State.Degrees) * std::numbers::pi_v<float> / 360.f;
                auto Rotation = Rest->Value.Rotation;
                Rotation = {0, 0, std::sin(Rad), std::cos(Rad)};
                if (Rotation != Rest->Value.Rotation) { R.GetComponent<FLocal>(Pivot)->Value.Rotation = Rotation; }
            });
    }
};

bool SetupRules(FGameplayScripts& Scripts)
{
    using namespace GameplayFields;
    return Scripts.Bind(FGameplaySchema::Native<FDoorDefinition>("DoorDefinition", {
            Published<FDoorDefinition>("keyCode", &FDoorDefinition::KeyCode)}))
        && Scripts.Bind(FGameplaySchema::Native<FDoorState>("DoorState", {
            Input<FDoorState>("degrees", &FDoorState::Degrees, 0, 90),
            Input<FDoorState>("locked", &FDoorState::Locked)}))
        && Scripts.Load(GetServiceRegistry(), R"lua(
            Maho.GameplayFeature{
                Name="OpenWoodenDoor", Order=-20,
                Read={"DoorDefinition"}, Write={"DoorState"},
                OnTick=function(ctx)
                    for _,spec,state in ctx:Query("DoorDefinition","DoorState") do
                        if ctx.Input == spec.keyCode then state.locked = false end
                        if not state.locked and state.degrees < 90 then
                            state.degrees = state.degrees + 30
                        end
                    end
                end
            }
        )lua", "door.lua");
}

FSceneNode Node(std::uint64_t Number, FAssetGuid Mount = {})
{
    FSceneNode N;
    N.Key = Number;
    N.Prefab = Mount;
    return N;
}

struct FKit
{
    FSceneAsset Stub, Art, Rules, Door, Room;
    FKit()
    {
        // A direct stand-in and the art export satisfy the same socket contract.
        Stub.Guid = {1, 1};
        Stub.Nodes = {Node(1), Node(2)};
        Stub.Nodes[1].Parent = 1;
        Stub.Nodes[1].Components = {{"Pivot", 1, {}}};
        Art = Stub;
        Art.Guid = {1, 2};
        auto& Leaf = Art.Nodes.emplace_back(Node(3));
        Leaf.Parent = 2;
        Leaf.Local.Position[0] = .5;
        Leaf.Components = {{"Panel", 1, {{"Mesh", Oak}}}};

        Rules.Guid = {1, 3};
        Rules.Nodes = {Node(1)};
        Rules.Nodes[0].Components = {{"Door", 1, {{"KeyCode", std::int64_t{7}}}}};
        Rules.Nodes[0].Roles = {{"Hinge", "Pivot"}};

        Door.Guid = {1, 4};
        Door.Nodes = {Node(10, Stub.Guid), Node(20, Rules.Guid)};
        Door.Bindings = {{{20, 1}, "Hinge", {10, 2}}};
        Room.Guid = {1, 5};
        Room.Nodes = {Node(100, Door.Guid), Node(200, Door.Guid)};
        Room.Nodes[1].Local.Position[0] = 10;
        Room.Overrides = {{{200, 20, 1}, "Door", {"KeyCode", std::int64_t{11}}}};
    }

    // Independent products cross a serialization boundary before composition.
    bool Build(FScenePlan& Plan, std::string& Error) const
    {
        const FSceneAsset* Inputs[] = {&Room, &Door, &Rules, &Art, &Stub};
        std::array<FSceneAsset, std::size(Inputs)> Loaded;
        for (std::size_t I = 0; I < Loaded.size(); ++I)
        {
            std::vector<std::byte> Bytes;
            if (!SerializeSceneAsset(*Inputs[I], Bytes) || !DeserializeSceneAsset(Bytes, Loaded[I])
                || Loaded[I].Guid != Inputs[I]->Guid) { return false; }
        }
        return ComposeScene(Loaded[0], Hall, [&](FAssetGuid Guid) -> const FSceneAsset*
        {
            for (const auto& Def : Loaded) { if (Def.Guid == Guid) { return &Def; } }
            return nullptr;
        }, Plan, Error);
    }
};

bool PanelAt(const FRenderSceneSnapshot& Packet, FEntity Panel, FAssetGuid Mesh, float X, float Y)
{
    if (!Packet) { return false; }
    for (std::size_t I = 0; I < Packet->Size(); ++I)
    {
        const auto& Proxy = (*Packet)[I];
        if (Proxy.Object != Panel.Pack()) { continue; }
        const auto* Payload = std::get_if<FStaticMeshProxy>(&Proxy.Payload);
        return Payload && Payload->Mesh == Mesh && std::abs(Proxy.RelativePosition.X - X) < 1e-5f
            && std::abs(Proxy.RelativePosition.Y - Y) < 1e-5f;
    }
    return false;
}

// Preview the exported art in its own world. No Lua component, door template
// or gameplay feature is needed to publish a mesh to the render scene.
bool Preview()
{
    std::string Error;
    FGameplayScripts Scripts;
    FGame Game;
    auto* Scene = Game.AddFeature<FScene>();
    auto* Render = Game.AddFeature<FRenderer>();
    CHECK(Scene && Render && Game.Initialize());
    FKit Kit;
    FScenePlan Plan;
    TSceneAssembly<Dim> Art;
    CHECK(ComposeScene(Kit.Art, Hall, {}, Plan, Error) && Art.Apply(*Scene, Plan, BindNode, Error));
    CHECK(Game.Tick({}) == EGameplayTickResult::Success);
    const auto Leaf = Scene->FindEntityByGuid(SceneNodeGuid(Hall, std::array<std::uint64_t, 1>{3}));
    CHECK(Render->Snapshot()->Size() == 1 && PanelAt(Render->Snapshot(), Leaf, Oak, .5f, 0));
    CHECK(Art.Unload(*Scene, Error) && Game.GetRegistry().GetEntityCount() == 0);
    Game.Shutdown();
    return true;
}

bool Exercise(bool ArtFirst)
{
    std::string Error;
    FGameplayScripts Scripts;
    FGame Game;
    auto* Scene = Game.AddFeature<FScene>();
    auto* Render = Game.AddFeature<FRenderer>();
    CHECK(Scene && Render && Game.AddFeature<FHingeFeature>(*Scene));
    CHECK(SetupRules(Scripts) && Scripts.Install(Game) && Game.Initialize());
    FKit Kit;
    FScenePlan Plan;
    TSceneAssembly<Dim> Live;
    const auto Reimport = [&] { return Kit.Build(Plan, Error) && Live.Apply(*Scene, Plan, BindNode, Error); };
    const auto At = [&](FScenePath Path) { return Scene->FindEntityByGuid(SceneNodeGuid(Hall, Path)); };
    FGameplayFrameParams Frame;
    const auto Tick = [&](int Code)
    {
        ++Frame.FrameNumber;
        return Scripts.SetInput(FScriptValue::MakeInt(Code)) && Game.Tick(Frame) == EGameplayTickResult::Success;
    };
    const auto& R = Game.GetRegistry();
    const auto StateIs = [&](FEntity E, int Degrees, bool Locked)
    {
        const auto* S = R.GetComponentConst<FDoorState>(E);
        return S && S->Degrees == Degrees && S->Locked == Locked;
    };
    CHECK(Reimport());
    const auto A = At({100, 20, 1}), B = At({200, 20, 1}), Pivot = At({100, 10, 2});
    CHECK(A.IsValid() && B.IsValid() && A != B && Pivot.IsValid());
    CHECK(Tick(42) && StateIs(A, 0, true) && StateIs(B, 0, true));
    CHECK(Tick(7) && StateIs(A, 30, false) && StateIs(B, 0, true) && !At({100, 10, 3}).IsValid());
    CHECK(!Render->Snapshot() || Render->Snapshot()->Size() == 0);

    // Swap in real art in the middle of the animation.
    Kit.Door.Nodes[0].Prefab = Kit.Art.Guid;
    CHECK(Reimport() && Live.Stats().Created == 2 && At({100, 10, 2}) == Pivot);
    CHECK(At({100, 20, 1}) == A && StateIs(A, 30, false) && Tick(0) && StateIs(A, 60, false));
    const auto LeafA = At({100, 10, 3}), LeafB = At({200, 10, 3});
    const auto OakFrame = Render->Snapshot();
    CHECK(OakFrame && OakFrame->Size() == 2 && PanelAt(OakFrame, LeafA, Oak, .25f, .4330127f)
        && PanelAt(OakFrame, LeafB, Oak, 10.5f, 0));

    // Independent edits must commute. One instance keeps a local key override.
    for (const bool ArtChange : {ArtFirst, !ArtFirst})
    {
        if (ArtChange)
        {
            Kit.Art.Nodes[2].Components[0].Fields[0].Value = Walnut;
            Kit.Art.Nodes[2].Local.Position[0] = .75;
            std::ranges::reverse(Kit.Art.Nodes);
        }
        else
        {
            Kit.Rules.Nodes[0].Components[0].Fields[0].Value = std::int64_t{23};
            std::ranges::reverse(Kit.Room.Nodes);
        }
        CHECK(Reimport() && Live.Stats().Edits == (ArtChange ? 2u : 1u));
        CHECK(StateIs(A, 60, false) && StateIs(B, 0, true));
    }
    CHECK(At({100, 10, 3}) == LeafA && At({200, 10, 3}) == LeafB);
    CHECK(R.GetComponentConst<FDoorDefinition>(A)->KeyCode == 23
        && R.GetComponentConst<FDoorDefinition>(B)->KeyCode == 11);
    CHECK(Tick(23) && StateIs(A, 90, false) && StateIs(B, 0, true));
    CHECK(PanelAt(Render->Snapshot(), LeafA, Walnut, 0, .75f)
        && PanelAt(Render->Snapshot(), LeafB, Walnut, 10.75f, 0));
    CHECK(PanelAt(OakFrame, LeafA, Oak, .25f, .4330127f));

    const auto Version = R.GetComponentWriteVersion();
    const auto* Prior = Plan.Nodes().data();
    Kit.Door.Bindings.front().Target = {10, 3}; // wrong role type
    CHECK(!Reimport() && !Error.empty() && Plan.Nodes().data() == Prior);
    Kit.Door.Bindings.front().Target = {10, 2};
    Kit.Room.Overrides.front().Field.Value = std::int64_t{-1}; // project rejection
    CHECK(!Reimport() && !Error.empty() && Version == R.GetComponentWriteVersion()
        && StateIs(A, 90, false) && StateIs(B, 0, true));
    Kit.Room.Overrides.front().Field.Value = std::int64_t{11};
    CHECK(Reimport() && !Live.Stats().Edits && Tick(11));
    CHECK(StateIs(B, 30, false) && PanelAt(Render->Snapshot(), LeafB, Walnut, 10.649519f, .375f));
    CHECK(Live.Unload(*Scene, Error) && !R.GetEntityCount() && Tick(0));
    CHECK(Render->Snapshot() && !Render->Snapshot()->Size());
    Game.Shutdown();
    std::printf("WoodenDoor: %s, keys, pivot, mesh, overrides, rejection, retry and unload OK\n",
        ArtFirst ? "art then rules" : "rules then art");
    return true;
}

struct FWoodenDoorTests final : FEngineBase
{
    int OnRun() override { return Preview() && Exercise(true) && Exercise(false) ? 0 : 1; }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FWoodenDoorTests)
