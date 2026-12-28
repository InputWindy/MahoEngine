// Copyright (c) 2026 Maho Engine contributors.
#include <ScriptFeature/GameplayScripts.h>
#include <ScriptFeature/GameplayUI.h>
#include <UIFeature/UIFeature.h>

#include <cstdio>

namespace
{
using namespace Maho;
using FGame = TGameplayFramework<ESpaceDimType::Space2D>;
using ETick = EGameplayTickResult;

#define CHECK(C) do { if (!(C)) { std::fprintf(stderr, "Gameplay UI failed, line %d: %s (%.*s)\n", __LINE__, #C, \
    static_cast<int>(Scripts.Error().size()), Scripts.Error().data()); return false; } } while (false)

bool TestViewLifecycle(const FServiceRegistry& Services)
{
    FGameplayScripts Scripts;
    FGame Game;
    auto* UI = Game.AddFeature<FUIFeature>();
    CHECK(UI && BindGameplayUI(Scripts, UI->Views()));
    CHECK(Scripts.Load(Services, R"(
        local tick = 0
        local menu = {id="menu"}
        Maho.GameplayFeature {
            Name="Menu", After={"UI"},
            Commands={"UI.Show","UI.Hide","UI.Remove","UI.Drain","UI.Events"},
            OnBeginFrame=function(ctx)
                if tick > 0 then ctx:Command("UI.Drain", 0, menu) end
            end,
            OnTick=function(ctx)
                tick = tick + 1
                if tick == 1 then
                    ctx:Command("UI.Show", 0, {
                        id="menu", title="Pause", width=320, height=180,
                        children={{type="VerticalBox", id="stack", spacing=6, children={
                            {type="Text", label="Paused", color={1, 0.8, 0.5, 1}},
                            {type="Button", id="go", label="Resume"},
                            {type="Checkbox", id="mute", label="Mute", value=false}
                        }}}
                    })
                elseif tick == 2 then
                    local events = ctx:Inspect("UI.Events", 0, menu)
                    assert(events.sequence==1 and #events.items==3)
                    assert(events.droppedSamples==0 and events.rejectedActions==0)
                    assert(events.items[1].type=="Clicked" and events.items[1].id=="go")
                    assert(events.items[2].type=="BoolChanged" and events.items[2].value==true)
                    assert(events.items[3].type=="Clicked" and events.items[3].id=="go")
                    events.items[1].id = "edited"
                    local again = ctx:Inspect("UI.Events", 0, menu)
                    assert(again.items[1].id=="go" and #again.items==3)
                    ctx:Command("UI.Hide", 0, menu)
                elseif tick == 3 then
                    local empty = ctx:Inspect("UI.Events", 0, menu)
                    assert(empty.sequence==2 and #empty.items==0)
                    ctx:Command("UI.Show", 0, {id="menu",title="Pause",children={{type="Text",label="Ready"}}})
                else
                    local full = ctx:Inspect("UI.Events", 0, menu)
                    assert(full.sequence==3 and full.rejectedActions==1 and full.droppedSamples==1)
                    assert(#full.items==ctx.Input and full.items[1].type=="Clicked")
                    ctx:Command("UI.Remove", 0, menu)
                end
            end
        }
    )", "ui.lua"));
    CHECK(Scripts.Install(Game) && Game.Initialize({}, Services));
    auto& Views = UI->Views();
    CHECK(Game.Tick({}) == ETick::Success);
    std::vector<FUIViewSnapshot> Snapshots;
    Views.SnapshotViewsForScope("Default", Snapshots);
    CHECK(Snapshots.size() == 1 && Snapshots[0].Desc.Title == "Pause" && Snapshots[0].Children.size() == 1);
    auto& Stack = Snapshots[0].Children[0];
    CHECK(Stack.Type == EUIWidgetType::VerticalBox && Stack.Children.size() == 3);
    CHECK(Stack.Children[0].bHasColorTint && Stack.Children[1].Id == "go");
    const FUIEvent Click{EUIEventType::Clicked, "menu", "go"};
    CHECK(Views.PushEvent(Click));
    CHECK(Views.PushEvent({EUIEventType::BoolChanged, "menu", "mute", true}));
    CHECK(Views.PushEvent(Click));
    CHECK(Game.Tick({}) == ETick::Success);
    const auto Packet = Views.GetDrawPacket();
    CHECK(Packet && !Packet->Commands.empty());
    Snapshots.clear();
    Views.SnapshotViewsForScope("Default", Snapshots);
    CHECK(Snapshots.empty() && Views.GetViewCount() == 1);
    CHECK(Game.Tick({}) == ETick::Success && Views.GetDrawPacket()->Commands.empty());
    Views.SnapshotViewsForScope("Default", Snapshots);
    CHECK(Snapshots.size() == 1 && Snapshots[0].Children.size() == 1 && Snapshots[0].Children[0].Label == "Ready");
    for (std::size_t I = 0; I < FUIViews::MaxEventsPerView; ++I) CHECK(Views.PushEvent(Click));
    CHECK(!Views.PushEvent(Click) && !Views.PushEvent({EUIEventType::FloatChanged, "menu", "volume"}));
    CHECK(Scripts.SetInput(FScriptValue::MakeInt(FUIViews::MaxEventsPerView)));
    CHECK(Game.Tick({}) == ETick::Success && Views.GetViewCount() == 0);
    Game.Shutdown();
    CHECK(Scripts.Error().empty() && !Packet->Commands.empty());
    return true;
}

bool TestRejectedView(const FServiceRegistry& Services, std::string_view Command)
{
    FGameplayScripts Scripts;
    FGame Game;
    auto* UI = Game.AddFeature<FUIFeature>();
    CHECK(UI && BindGameplayUI(Scripts, UI->Views()));
    const auto Source = std::string(R"(
        Maho.GameplayFeature {Name="BadUI", After={"UI"}, Commands={"UI.Show","UI.Hide"},
            OnTick=function(ctx)
    )") + std::string(Command) + " end }";
    CHECK(Scripts.Load(Services, Source) && Scripts.Install(Game) && Game.Initialize({}, Services));
    auto& Views = UI->Views();
    FUIViewDesc Native;
    Native.Id = "native";
    CHECK(Views.RegisterView(Native));
    CHECK(Game.Tick({}) == ETick::FeatureFailed && !Scripts.Error().empty());
    std::vector<FUIViewSnapshot> Snapshots;
    Views.SnapshotViewsForScope("Default", Snapshots);
    CHECK(Views.GetViewCount() == 1 && Snapshots.size() == 1 && Snapshots[0].Desc.Id == "native");
    CHECK(Snapshots[0].Children.empty());
    Game.Shutdown();
    return true;
}

#undef CHECK
} // namespace

bool TestGameplayUI(const Maho::FServiceRegistry& Services)
{
    return TestViewLifecycle(Services)
        && TestRejectedView(Services, R"(ctx:Command("UI.Hide",0,{id="native"}))")
        && TestRejectedView(Services, R"(ctx:Command("UI.Show",0,{id="native",children={{type="Text",label="Hijack"}}}))")
        && TestRejectedView(Services, R"(ctx:Command("UI.Show",0,{id="bad",children={{type="SliderFloat",id="f",max=3e38}}}))")
        && TestRejectedView(Services, R"(ctx:Command("UI.Show",0,{id="bad",children={{type="Button",id="x"},{type="Button",id="x"}}}))")
        && TestRejectedView(Services, R"(ctx:Command("UI.Show",0,{id="bad",children={{type="Unknown"}}}))");
}
