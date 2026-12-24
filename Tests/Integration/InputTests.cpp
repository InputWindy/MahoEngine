#include <MahoPlugins.h>
#include <Input/IInput.h>
#include <Input/IInputFrames.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <limits>
#include <stdexcept>

namespace
{
using namespace Maho;
using EEvent = EInputTriggerEventType;
using EShape = EInputValueType;
using ERule = EInputTriggerType;
using EModifier = EInputModifierType;

#define EXPECT(Expr) do { if (!(Expr)) throw std::runtime_error(#Expr); } while (false)

FInputKeyMappingDesc Bind(std::uint64_t Action, int Key)
{
    FInputKeyMappingDesc Mapping;
    Mapping.ActionId = Action;
    Mapping.KeyCode = Key;
    return Mapping;
}

void Tick(IInputService& Input, std::initializer_list<FRawKeySample> Keys, float Dt = 0.125f)
{
    Input.Tick({Keys.begin(), Keys.size()}, Dt);
}

const FInputActionState& State(const IInputService& Input, std::uint64_t Action, EEvent Expected)
{
    const auto* Result = Input.GetActionState(Action);
    EXPECT(Result && Result->ActionId == Action && Result->EventType == Expected);
    EXPECT(Result->bActive == (Expected == EEvent::Started || Expected == EEvent::Ongoing ||
                               Expected == EEvent::Triggered));
    return *Result;
}

void Value(const FInputActionState& State, float X, float Y = 0, float Z = 0)
{
    EXPECT(std::abs(State.Value.X - X) < 1e-5f);
    EXPECT(std::abs(State.Value.Y - Y) < 1e-5f);
    EXPECT(std::abs(State.Value.Z - Z) < 1e-5f);
}

void CheckActions(IInputService& Input)
{
    EXPECT(Input.GetFrameEvents().empty() && !Input.GetActionState(1));
    EXPECT(!Input.RegisterAction({}) && !Input.AddMappingContext({}));
    EXPECT(!Input.RemoveMappingContext(7) && !Input.SetContextPriority(7, 3));
    EXPECT(Input.RegisterAction({4, "Button", EShape::Digital}));
    EXPECT(Input.RegisterAction({2, "Throttle", EShape::Axis1D}));
    EXPECT(Input.RegisterAction({3, "Move", EShape::Axis2D}));
    EXPECT(Input.RegisterAction({1, "Move", EShape::Axis3D}));
    EXPECT(Input.RegisterAction({5, "Silent", EShape::Axis1D}));
    EXPECT(Input.AddMappingContext({1, "Keys", 0, false,
        {Bind(1, 8), Bind(2, 8), Bind(3, 8), Bind(4, 8), Bind(99, 8)}}));

    const auto* Button = Input.GetActionState(4);
    EXPECT(Button && Button->EventType == EEvent::None);
    Tick(Input, {{8, {-0.25f, 2, 3}, true}, {8, {2, 1, 0}, true}});
    EXPECT(Button == Input.GetActionState(4) && !Input.GetActionState(99));
    Value(State(Input, 4, EEvent::Triggered), -1);
    Value(State(Input, 2, EEvent::Triggered), -0.25f);
    Value(State(Input, 3, EEvent::Triggered), -0.25f, 2);
    Value(State(Input, 1, EEvent::Triggered), -0.25f, 2, 3);
    Value(State(Input, 5, EEvent::None), 0);
    {
        const auto Events = Input.GetFrameEvents();
        EXPECT(Events.size() == 4 && Events[0].ActionId == 4 && Events[1].ActionId == 2 &&
               Events[2].ActionId == 3 && Events[3].ActionId == 1);
    }
    Tick(Input, {{8, {}, true}});
    Value(State(Input, 1, EEvent::Ongoing), 1);
    Tick(Input, {{8, {7, 8, 9}, false}});
    Value(State(Input, 1, EEvent::Completed), 0);
    EXPECT(Button->ElapsedSeconds == 0.25f);
    Tick(Input, {});
    EXPECT(Input.GetFrameEvents().empty() && !Button->bActive && Button->ElapsedSeconds == 0);
    EXPECT(Input.RegisterAction({4, "Retuned", EShape::Axis3D}));
    EXPECT(State(Input, 4, EEvent::None).ValueType == EShape::Axis3D);
    Tick(Input, {{8, {4, 5, 6}, true}});
    Value(State(Input, 4, EEvent::Triggered), 4, 5, 6);
    EXPECT(Input.GetFrameEvents().size() == 4 && Input.GetFrameEvents().front().ActionId == 4);
}

void CheckModifiers(IInputService& Input)
{
    Input.Clear();
    EXPECT(!Input.GetActionState(4) && Input.GetFrameEvents().empty());
    EXPECT(Input.RegisterAction({1, "Chain", EShape::Axis3D}));
    EXPECT(Input.RegisterAction({2, "Radial", EShape::Axis2D}));
    auto Chain = Bind(1, 1);
    Chain.Scale = {2, 1, 2};
    FInputModifierDesc Flip{EModifier::Negate};
    Flip.bNegateX = Flip.bNegateZ = true;
    FInputModifierDesc Scale{EModifier::Scale};
    Scale.Scale = {2, 0.25f, 5};
    FInputModifierDesc Clamp{EModifier::Clamp};
    Clamp.ClampMin = {-2, 0.25f, -3};
    Clamp.ClampMax = {-5, 1, 3};
    Chain.Modifiers = {{EModifier::SwizzleYXZ}, Flip, Scale, Clamp};
    auto Radial = Bind(2, 2);
    FInputModifierDesc Dead{EModifier::DeadZone};
    Dead.DeadZoneInner = 0.25f;
    Radial.Modifiers = {Dead};
    EXPECT(Input.AddMappingContext({1, "Axes", 0, false, {Chain, Radial}}));
    Tick(Input, {{1, {1, 3, 0.5f}, true}, {2, {0.3f, 0.4f, 0}, true}});
    Value(State(Input, 1, EEvent::Triggered), -5, 0.5f, -3);
    Value(State(Input, 2, EEvent::Triggered), 0.2f, 0.8f / 3);
    Tick(Input, {{2, {0.25f, 0, 0}, true}});
    Value(State(Input, 1, EEvent::Completed), 0); // a nonzero clamp cannot revive a released key
    Value(State(Input, 2, EEvent::Ongoing), 0);
    Tick(Input, {{2, {3, 4, 0}, true}});
    Value(State(Input, 2, EEvent::Ongoing), 0.6f, 0.8f);
    Tick(Input, {{2, {3e20f, 4e20f, 0}, true}});
    Value(State(Input, 2, EEvent::Ongoing), 0.6f, 0.8f);
    Radial.Modifiers[0].DeadZoneOuter = 0.25f;
    EXPECT(Input.AddMappingContext({1, "Hard cutoff", 0, false, {Radial}}));
    Tick(Input, {{2, {0.1f, 0, 0}, true}});
    Value(State(Input, 2, EEvent::Triggered), 0);
    Tick(Input, {{2, {0.5f, 0, 0}, true}});
    Value(State(Input, 2, EEvent::Ongoing), 0.5f);
}

void CheckTriggers(IInputService& Input)
{
    Input.Clear();
    FInputMappingContextDesc Context;
    Context.ContextId = 1;
    for (auto Type : {ERule::Down, ERule::Pressed, ERule::Released, ERule::Hold, ERule::Tap, ERule::Pulse})
    {
        const auto Id = Context.Mappings.size() + 1;
        EXPECT(Input.RegisterAction({Id, "Trigger", EShape::Digital}));
        auto Mapping = Bind(Id, 7);
        FInputTriggerDesc Rule{Type};
        Rule.TapMaxTimeSeconds = Rule.PulseIntervalSeconds = 0.25f;
        Mapping.Triggers.push_back(Rule);
        Context.Mappings.push_back(Mapping);
    }
    EXPECT(Input.AddMappingContext(Context));
    Context.Mappings.clear();
    const FRawKeySample Down{7, {}, true};
    Tick(Input, {Down});
    State(Input, 1, EEvent::Triggered);
    State(Input, 2, EEvent::Triggered);
    State(Input, 3, EEvent::None);
    State(Input, 4, EEvent::Started);
    State(Input, 5, EEvent::Started);
    State(Input, 6, EEvent::Triggered);
    Tick(Input, {Down});
    State(Input, 1, EEvent::Ongoing);
    Value(State(Input, 2, EEvent::None), 0);
    State(Input, 4, EEvent::Ongoing);
    State(Input, 5, EEvent::Ongoing);
    State(Input, 6, EEvent::Ongoing);
    Tick(Input, {});
    State(Input, 1, EEvent::Completed);
    Value(State(Input, 3, EEvent::Triggered), 0);
    State(Input, 4, EEvent::Canceled);
    EXPECT(State(Input, 5, EEvent::Triggered).ElapsedSeconds == 0.25f);
    State(Input, 6, EEvent::Completed);

    Tick(Input, {Down});
    Tick(Input, {Down});
    Tick(Input, {Down});
    State(Input, 5, EEvent::Canceled);
    State(Input, 6, EEvent::Triggered);
    Tick(Input, {Down});
    EXPECT(State(Input, 4, EEvent::Triggered).ElapsedSeconds == 0.5f);
    State(Input, 5, EEvent::None);
    Tick(Input, {Down}, 2);
    State(Input, 4, EEvent::Ongoing);
    State(Input, 6, EEvent::Triggered);
    EXPECT(Input.GetFrameEvents().size() == 3); // no pulse backlog
    Tick(Input, {Down}, 0);
    State(Input, 6, EEvent::Ongoing);
    Tick(Input, {});
    State(Input, 4, EEvent::Completed);
    State(Input, 5, EEvent::Canceled);

    EXPECT(Input.RegisterAction({7, "Pressure", EShape::Axis1D}));
    auto Axis = Bind(7, 8);
    Axis.Triggers = {{ERule::Pressed}};
    EXPECT(Input.AddMappingContext({2, "Pressure", 0, false, {Axis}}));
    Tick(Input, {{8, {0.25f, 1, 0}, true}}, -1);
    State(Input, 7, EEvent::None);
    Tick(Input, {{8, {0.5f, 1, 0}, true}}, std::numeric_limits<float>::quiet_NaN());
    EXPECT(State(Input, 7, EEvent::Triggered).ElapsedSeconds == 0);
    Tick(Input, {{8, {1, 0, 0}, true}}, std::numeric_limits<float>::infinity());
    State(Input, 7, EEvent::None);
    Tick(Input, {{8, {0.1f, 0, 0}, true}}, 0);
    Tick(Input, {{8, {-1, 0, 0}, true}}, 0);
    EXPECT(State(Input, 7, EEvent::Triggered).ElapsedSeconds == 0);
    Axis.Triggers.front().ActuationThreshold = 2e20f;
    EXPECT(Input.AddMappingContext({2, "Large threshold", 0, false, {Axis}}));
    Tick(Input, {{8, {1e20f, 0, 0}, true}});
    State(Input, 7, EEvent::None);
    Tick(Input, {{8, {2e20f, 0, 0}, true}});
    State(Input, 7, EEvent::Triggered);
}

void CheckConsumedRelease(IInputService& Input)
{
    Input.Clear();
    EXPECT(Input.RegisterAction({1, "Exit", EShape::Digital}));
    EXPECT(Input.RegisterAction({2, "Other", EShape::Digital}));
    EXPECT(Input.RegisterAction({3, "Menu", EShape::Digital}));
    auto Exit = Bind(1, 1);
    auto Other = Bind(2, 2);
    Exit.Triggers = Other.Triggers = {{ERule::Released}};
    EXPECT(Input.AddMappingContext({1, "Play", 0, false, {Exit, Other}}));
    Tick(Input, {{1, {}, true}, {2, {}, true}});
    EXPECT(Input.GetFrameEvents().empty());
    EXPECT(Input.AddMappingContext({2, "Menu", 1, true, {Bind(3, 1)}}));
    Tick(Input, {{1, {}, false}, {2, {}, false}});
    State(Input, 1, EEvent::None);
    State(Input, 2, EEvent::Triggered); // consumption is per key
    Tick(Input, {});
    EXPECT(Input.GetFrameEvents().empty());
    Tick(Input, {});
    EXPECT(Input.GetFrameEvents().empty());
    EXPECT(Input.RemoveMappingContext(2));
    Tick(Input, {});
    EXPECT(State(Input, 1, EEvent::Triggered).ElapsedSeconds == 0.125f);
    Tick(Input, {});
    EXPECT(Input.GetFrameEvents().empty());
}

void CheckContexts(IInputService& Input)
{
    Input.Clear();
    EXPECT(Input.RegisterAction({1, "Move", EShape::Axis2D}));
    EXPECT(Input.RegisterAction({2, "Menu", EShape::Digital}));
    auto X = Bind(1, 1);
    X.Triggers = {{ERule::Down}, {ERule::Released}};
    auto Reverse = Bind(1, 2);
    Reverse.Scale.X = -1;
    auto Y = Bind(1, 3);
    Y.Modifiers = {{EModifier::SwizzleYXZ}};
    const FInputMappingContextDesc Play{1, "Play", 4, true, {X, Reverse, Y}};
    EXPECT(Input.AddMappingContext(Play));
    EXPECT(Input.AddMappingContext({2, "Menu", 4, true, {Bind(2, 1)}}));
    const FRawKeySample Right{1, {}, true};
    Tick(Input, {Right, {2, {}, true}, {3, {}, true}});
    Value(State(Input, 1, EEvent::Triggered), 1, 1);
    State(Input, 2, EEvent::None);
    Tick(Input, {Right});
    State(Input, 1, EEvent::Ongoing); // stronger than Completed
    EXPECT(Input.SetContextPriority(2, 5));
    Tick(Input, {Right}, 5);
    State(Input, 1, EEvent::None);
    State(Input, 2, EEvent::Triggered);
    Tick(Input, {Right, {3, {}, true}}, 1);
    Value(State(Input, 1, EEvent::Triggered), 0, 1); // only the contested key is paused
    EXPECT(Input.SetContextPriority(2, 4));
    Tick(Input, {Right});
    EXPECT(State(Input, 1, EEvent::Ongoing).ElapsedSeconds == 1); // longest contribution, including Y release
    Value(State(Input, 1, EEvent::Ongoing), 1);
    Tick(Input, {Right});
    EXPECT(State(Input, 1, EEvent::Ongoing).ElapsedSeconds == 0.5f);
    Tick(Input, {});
    Value(State(Input, 1, EEvent::Triggered), 0); // Released beats Completed on the same mapping
    EXPECT(Input.AddMappingContext(Play));
    Tick(Input, {Right});
    EXPECT(Input.AddMappingContext(Play));
    Tick(Input, {Right});
    State(Input, 1, EEvent::Triggered); // replacement resets runtime and keeps registration order
    State(Input, 2, EEvent::None);
    EXPECT(Input.RemoveMappingContext(1) && !Input.RemoveMappingContext(1));
    Tick(Input, {Right});
    // At equal priority the earlier Play context hid even the empty tick.
    // Menu resumes its previous hold when Play is removed.
    EXPECT(State(Input, 2, EEvent::Ongoing).ElapsedSeconds == 6.125f);
}

void CheckPlugin(FModuleManager& Manager, FServiceRegistry& Registry)
{
    EXPECT(!GetInputService(Registry) && !GetInputFrames(Registry));
    const auto Directory = std::filesystem::current_path();
    EXPECT(Manager.InstallBatch(Plugins, Directory));
    auto Input = GetInputService(Registry);
    EXPECT(Input && !GetInputService());
    CheckActions(*Input);
    CheckModifiers(*Input);
    CheckTriggers(*Input);
    CheckConsumedRelease(*Input);
    CheckContexts(*Input);

    auto Frames = GetInputFrames(Registry);
    EXPECT(Frames && Manager.BeginUninstall("Input").IsPending());
    EXPECT(!GetInputService(Registry) && !GetInputFrames(Registry));
    Input->Tick({}, 0);
    State(*Input, 2, EEvent::Completed);
    Input.Reset();
    EXPECT(Manager.Poll().IsPending()); // a lease on the other service still pins the module
    Frames.Reset();
    EXPECT(Manager.Wait() && Registry.Count() == 0);
    EXPECT(Manager.InstallBatch(Plugins, Directory));
    auto Fresh = GetInputService(Registry);
    EXPECT(Fresh && !Fresh->GetActionState(1) && Fresh->GetFrameEvents().empty());
}
} // namespace

int main()
{
    FServiceRegistry Registry;
    FModuleManager Manager(Registry);
    bool Passed = false;
    try
    {
        CheckPlugin(Manager, Registry);
        Passed = true;
    }
    catch (const std::exception& Error)
    {
        std::fprintf(stderr, "Input: %s\n", Error.what());
    }
    catch (...) { std::fprintf(stderr, "Unexpected error testing Input\n"); }
    if (Manager.GetOperationStatus() == EModuleOperationStatus::Pending && !Manager.Wait())
        Passed = false;
    if (Manager.GetOperationStatus() == EModuleOperationStatus::Blocked || !Manager.UninstallAll())
    {
        std::fprintf(stderr, "Unable to safely unload Input\n");
        std::_Exit(EXIT_FAILURE);
    }
    return Registry.Count() == 0 && Passed ? 0 : 1;
}
