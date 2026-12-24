#include <MahoPlugins.h>
#include <Input/IInputFrames.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>

namespace
{
using namespace Maho;
using namespace Maho::HAL;
using E = EWindowEvent;
using R = EInputFrameRead;
#define EXPECT(Expr) do { if (!(Expr)) throw std::runtime_error(#Expr); } while (false)

constexpr FWindowId Main = 7;
constexpr auto A = static_cast<std::size_t>(EKey::A);
constexpr auto B = static_cast<std::size_t>(EKey::B);
constexpr auto Right = static_cast<std::size_t>(EMouseButton::Right);

FWindowEvent Key(E Type, EKey Code, FWindowId Window = Main)
{
    FWindowEvent Event{Type, Window};
    Event.Key = Code;
    return Event;
}

FWindowEvent Point(E Type, double X, double Y, std::uint64_t Id = 0)
{
    FWindowEvent Event{Type, Main};
    Event.X = X;
    Event.Y = Y;
    Event.TouchId = Id;
    return Event;
}

void CheckFrames(IInputFrames& Frames, IInputService& Actions)
{
    std::uint64_t Game = 0, Editor = 0;
    std::vector<FInputFrame> Out;
    FWindowMetrics Size{640, 480, 1280, 960, 2, true, 10};
    EXPECT(Frames.ReadInputFrames(Game, Out) == R::Complete && Out.empty() && !Game);
    EXPECT(Frames.GetKeySamples().empty() && !Frames.PollEvents(0, {}, Main, Size, false));

    EXPECT(Actions.RegisterAction({1, "Move"}));
    FInputMappingContextDesc Context;
    Context.ContextId = 1;
    FInputKeyMappingDesc Mapping;
    Mapping.ActionId = 1;
    Mapping.KeyCode = static_cast<std::int32_t>(EKey::A);
    Context.Mappings.push_back(Mapping);
    EXPECT(Actions.AddMappingContext(Context));

    auto Raw = Point(E::RawMotion, 0, 0);
    Raw.DeltaX = -3;
    Raw.DeltaY = 2.5;
    auto Button = Point(E::MouseDown, 14, 9);
    Button.Button = EMouseButton::Right;
    auto Wheel = Point(E::Wheel, 14, 9);
    Wheel.DeltaX = 1;
    Wheel.DeltaY = -0.25;
    auto Pen = Point(E::TouchDown, 5, 6, 4);
    Pen.Pointer = EPointerType::Pen;
    Pen.Pressure = 0.75;
    Pen.HasTilt = true;
    Pen.TiltY = -20;
    Pen.TimestampNs = 127;
    auto Unknown = Key(E::KeyDown, EKey::Unknown);
    Unknown.NativeKey = 903;
    FWindowEvent Edit{E::TextEdit, Main};
    Edit.Edit.Session = 9;
    Edit.Edit.Text = u"\U0001F680";
    FWindowEvent Drop{E::FilesDropped, Main};
    Drop.Paths.emplace_back("map.txt");
    std::vector<FWindowEvent> Batch{
        Key(E::KeyDown, EKey::B, Main + 1), {E::Resync, Main + 1},
        Unknown, Key(E::KeyDown, EKey::A), Point(E::MouseMove, 8, 20), Raw,
        Point(E::MouseMove, 14, 9), Button, Wheel, Pen, Point(E::TouchDown, 2, 3, 5),
        Edit, Drop, {E::DisplaysChanged}
    };
    EXPECT(Frames.PollEvents(10, Batch, Main, Size, false));
    Batch.clear();
    EXPECT(Frames.ReadInputFrames(Game, Out) == R::Complete && Game == 10 && Out.size() == 1);
    {
        auto& First = Out.front();
        EXPECT(First.Window == Main && First.WindowWidth == 640 && First.WindowHeight == 480);
        EXPECT(First.Metrics.PixelWidth == 1280 && First.Metrics.Scale == 2 && First.Metrics.Generation == 10);
        EXPECT(First.KeysDown.count() == 1 && First.KeysPressed[A] && !First.KeysDown[B]);
        EXPECT(First.ButtonsDown[Right] && First.ButtonsPressed[Right]);
        EXPECT(First.bHasMousePosition && First.MouseX == 14 && First.MouseY == 9);
        EXPECT(!First.bCursorLocked && First.MouseDeltaX == 6 && First.MouseDeltaY == -11);
        EXPECT(First.WheelDeltaX == 1 && First.WheelDeltaY == -0.25f);
        EXPECT(First.Touches.size() == 2 && First.Touches[0].HasTilt && First.Touches[0].TiltY == -20);
        EXPECT(First.Touches[0].Pressure == 0.75 && First.Touches[0].TimestampNs == 127);
        EXPECT(First.Events.size() == 12 && First.Events[0].NativeKey == 903);
        EXPECT(First.Events[9].Edit.Text == Edit.Edit.Text && First.Events[9].Edit.Session == 9);
        EXPECT(First.Events[10].Paths == Drop.Paths && First.Events.back().Type == E::DisplaysChanged);
        First.Events[9].Edit.Text.clear();
        First.Touches.clear();
    }
    {
        const auto Samples = Frames.GetKeySamples();
        EXPECT(Samples.size() == 1 && Samples[0].KeyCode == Mapping.KeyCode && Samples[0].bDown);
        EXPECT(Samples[0].Value.X == 1 && !Frames.PollEvents(10, {}, Main, Size, false));
        EXPECT(!Frames.PollEvents(1, {}, Main, Size, true) && Frames.GetKeySamples().data() == Samples.data());
        Actions.Tick(Samples, 0.01f);
        EXPECT(Actions.GetActionState(1) && Actions.GetActionState(1)->EventType == EInputTriggerEventType::Triggered);
    }

    auto Repeat = Key(E::KeyDown, EKey::A);
    Repeat.Repeat = true;
    Pen.Type = E::TouchMove;
    Pen.X = 12;
    Batch = {Repeat, Key(E::KeyDown, EKey::B), Key(E::KeyUp, EKey::B), Pen,
             Point(E::TouchCancel, 0, 0, 5), Raw, Point(E::MouseMove, 999, 111), Raw};
    EXPECT(Frames.PollEvents(20, Batch, Main, Size, true));
    EXPECT(Frames.ReadInputFrames(Game, Out) == R::Complete && Game == 20 && Out.size() == 1);
    EXPECT(Out[0].KeysDown[A] && !Out[0].KeysPressed[A] && Out[0].KeysPressed[B] && Out[0].KeysReleased[B]);
    EXPECT(!Out[0].KeysDown[B] && Out[0].ButtonsDown[Right] && !Out[0].ButtonsPressed[Right]);
    EXPECT(Out[0].bCursorLocked && Out[0].MouseDeltaX == -6 && Out[0].MouseDeltaY == 5 && !Out[0].WheelDeltaY);
    EXPECT(Out[0].Touches.size() == 1 && Out[0].Touches[0].X == 12);
    EXPECT(Frames.GetKeySamples().size() == 2 && !Frames.GetKeySamples()[1].bDown);
    EXPECT(Frames.ReadInputFrames(Editor, Out) == R::Complete && Out.size() == 2 && Editor == 20);
    EXPECT(Out[0].FrameNumber == 10 && Out[0].Touches.size() == 2 && Out[0].Events[9].Edit.Text == Edit.Edit.Text);
    EXPECT(Frames.ReadInputFrames(Editor, Out) == R::Complete && Out.empty() && Editor == 20);

    Batch = {Point(E::MouseMove, 2, 3), {E::CaptureLost, Main}};
    EXPECT(Frames.PollEvents(21, Batch, Main, Size, false));
    EXPECT(Frames.ReadInputFrames(Game, Out) == R::Complete && Out.size() == 1);
    EXPECT(!Out[0].MouseDeltaX && !Out[0].ButtonsDown.any() && Out[0].ButtonsReleased[Right]);
    EXPECT(Out[0].KeysDown[A] && Out[0].Touches.size() == 1 && Frames.GetKeySamples().size() == 1);
    Batch = {Button, Raw, {E::FocusLost, Main}, Pen};
    Size.Focused = false;
    EXPECT(Frames.PollEvents(22, Batch, Main, Size, true));
    EXPECT(Frames.ReadInputFrames(Game, Out) == R::Complete && Out.size() == 1);
    EXPECT(Out[0].KeysReleased[A] && Out[0].KeysDown.none() && Out[0].Touches.empty());
    EXPECT(!Out[0].MouseDeltaX && !Out[0].bCursorLocked && Out[0].ButtonsReleased[Right]);
    EXPECT(Frames.GetKeySamples().size() == 1 && Frames.GetKeySamples()[0].Value.X == 0);
    Actions.Tick(Frames.GetKeySamples(), 0.01f);
    EXPECT(Actions.GetActionState(1)->EventType == EInputTriggerEventType::Completed);

    Size.Focused = true;
    Batch = {Key(E::KeyDown, EKey::A), Point(E::TouchDown, 3, 4, 1), Button, Raw, {E::Resync}};
    EXPECT(Frames.PollEvents(23, Batch, Main, Size, true));
    EXPECT(Frames.ReadInputFrames(Game, Out) == R::Complete && Out.size() == 1);
    EXPECT(Out[0].Touches.empty() && Out[0].KeysDown.none() && Out[0].ButtonsDown.none());
    EXPECT(!Out[0].MouseDeltaX && !Out[0].bHasMousePosition);

    Batch = {Key(E::KeyDown, EKey::B), Button, Point(E::TouchDown, 2, 3, 1)};
    EXPECT(Frames.PollEvents(24, Batch, Main, Size, false));
    ++Size.Generation;
    EXPECT(Frames.PollEvents(25, {}, Main, Size, false));
    EXPECT(Frames.PollEvents(26, Batch, Main, Size, false));
    EXPECT(Frames.PollEvents(27, Batch, Main + 1, Size, false));
    EXPECT(Frames.ReadInputFrames(Game, Out) == R::Complete && Out.size() == 4);
    for (const auto Index : {1, 3})
        EXPECT(Out[Index].KeysDown.none() && Out[Index].Touches.empty() && Out[Index].ButtonsDown.none());
    EXPECT(Out.back().Events.empty() && Frames.GetKeySamples().empty());
}

void CheckDevices(IInputFrames& Frames)
{
    // An offline host can inject a complete device sample without a window.
    std::vector<FGamepadState> Pads(2);
    Pads[0].Id = 11;
    Pads[0].Name = "Recorded wireless controller";
    Pads[0].Buttons = static_cast<std::uint32_t>(EGamepadButton::South);
    Pads[0].LeftX = -0.5f;
    Pads[0].RightTrigger = 0.75f;
    Pads[0].CanVibrate = true;
    Pads[1].Id = 42;
    Pads[1].RightY = 1;
    FMotionSample Motion{{1, 2, -9}, {0.5, 0, -0.25}, true, true, 9876};
    EXPECT(Frames.PollEvents(1, {}, 0, {}, false, {Pads, Motion}));
    Pads[0].Name.clear();
    Pads.erase(Pads.begin());
    Motion = {};
    EXPECT(Frames.PollEvents(2, {}, 0, {}, false, {Pads, Motion}));
    Pads.clear();
    EXPECT(Frames.PollEvents(3, {}, 0, {}, false));

    std::uint64_t Game = 0, Editor = 0;
    std::vector<FInputFrame> Out;
    EXPECT(Frames.ReadInputFrames(Game, Out) == R::Complete && Game == 3 && Out.size() == 3);
    EXPECT(Out[0].Gamepads.size() == 2 && Out[0].Gamepads[0].Id == 11 && Out[0].Gamepads[1].Id == 42);
    EXPECT(Out[0].Gamepads[0].Name == "Recorded wireless controller");
    EXPECT(Out[0].Gamepads[0].Pressed(EGamepadButton::South) && Out[0].Gamepads[0].CanVibrate);
    EXPECT(Out[0].Gamepads[0].LeftX == -0.5f && Out[0].Gamepads[0].RightTrigger == 0.75f);
    EXPECT(Out[0].Motion.HasAcceleration && Out[0].Motion.Acceleration.Z == -9);
    EXPECT(Out[0].Motion.HasAngularVelocity && Out[0].Motion.AngularVelocity.X == 0.5);
    EXPECT(Out[0].Motion.TimestampNs == 9876);
    EXPECT(Out[1].Gamepads.size() == 1 && Out[1].Gamepads[0].Id == 42 && Out[1].Gamepads[0].RightY == 1);
    EXPECT(!Out[1].Motion.HasAcceleration && !Out[1].Motion.HasAngularVelocity && !Out[1].Motion.TimestampNs);
    EXPECT(Out[2].Gamepads.empty() && !Out[2].Motion.HasAcceleration && !Out[2].Motion.HasAngularVelocity);
    EXPECT(Frames.GetKeySamples().empty());

    // Editing one reader's copy cannot alter the history used for replay.
    Out[0].Gamepads.clear();
    Out[0].Motion = {};
    EXPECT(Frames.ReadInputFrames(Editor, Out) == R::Complete && Editor == 3 && Out.size() == 3);
    EXPECT(Out[0].Gamepads.size() == 2 && Out[0].Motion.TimestampNs == 9876);
    EXPECT(Frames.PollEvents(4, {}, 0, {}, false, {Out[0].Gamepads, Out[0].Motion}));
    EXPECT(Frames.ReadInputFrames(Game, Out) == R::Complete && Game == 4 && Out.size() == 1);
    EXPECT(Out[0].Gamepads.size() == 2 && Out[0].Gamepads[0].Name == "Recorded wireless controller");
    EXPECT(Out[0].Motion.HasAngularVelocity && Out[0].Motion.AngularVelocity.Z == -0.25);
    EXPECT(Frames.PollEvents(5, {}, 0, {}, false));
    EXPECT(Frames.ReadInputFrames(Game, Out) == R::Complete && Game == 5 && Out.size() == 1);
    EXPECT(Out[0].Gamepads.empty() && !Out[0].Motion.TimestampNs);
    EXPECT(!Out[0].Motion.HasAcceleration && !Out[0].Motion.HasAngularVelocity);
}

void CheckHistory(IInputFrames& Frames)
{
    std::uint64_t Slow = 0, Fast = 0;
    std::vector<FInputFrame> Out;
    const FWindowEvent Offline[] = {Key(E::KeyDown, EKey::A, 0)};
    EXPECT(Frames.PollEvents(10, Offline, 0, {}, false));
    EXPECT(Frames.ReadInputFrames(Fast, Out) == R::Complete && Fast == 10 && Out.front().KeysDown[A]);
    for (std::uint64_t Index = 2; Index <= KInputFrameHistory; ++Index)
        EXPECT(Frames.PollEvents(Index * 10, {}, 0, {}, false));
    std::uint64_t Probe = 0;
    EXPECT(Frames.ReadInputFrames(Probe, Out) == R::Complete && Out.size() == KInputFrameHistory);
    const FWindowEvent Quit[] = {{E::Quit, Main}};
    EXPECT(Frames.PollEvents(UINT64_MAX, Quit, 0, {}, false));
    EXPECT(Frames.ReadInputFrames(Fast, Out) == R::Complete && Fast == UINT64_MAX);
    EXPECT(Out.size() == KInputFrameHistory && Out.front().FrameNumber == 20 && Out.back().KeysReleased[A]);
    EXPECT(Frames.ReadInputFrames(Slow, Out) == R::Overflow && Slow == UINT64_MAX);
    EXPECT(Out.size() == KInputFrameHistory && Out.back().FrameNumber == UINT64_MAX);
    EXPECT(Frames.ReadInputFrames(Slow, Out) == R::Complete && Out.empty());
    EXPECT(!Frames.PollEvents(1, {}, 0, {}, false));
}

// Occupy only the second service. Failed startup must revoke the first
// registration without touching the host-owned provider or its lease.
struct FHostFrames final : IInputFrames
{
    bool PollEvents(std::uint64_t, std::span<const FWindowEvent>, FWindowId,
                    const FWindowMetrics&, bool, FInputDeviceSamples) override { return false; }
    EInputFrameRead ReadInputFrames(std::uint64_t&, std::vector<FInputFrame>& Out) const override
    {
        Out.clear();
        return EInputFrameRead::Complete;
    }
    std::span<const FRawKeySample> GetKeySamples() const noexcept override { return {}; }
};

void CheckModule(FModuleManager& Manager, FServiceRegistry& Registry, FHostFrames& Host)
{
    const auto Directory = std::filesystem::current_path();
    EXPECT(Registry.Register<IInputFrames>(&Host));
    {
        auto Existing = GetInputFrames(Registry);
        EXPECT(Existing);
        const auto Result = Manager.InstallBatch(Plugins, Directory);
        EXPECT(Result.Status == EModuleOperationStatus::Failed && Result.Module == "Input");
        EXPECT(Manager.InstalledCount() == 0 && !GetInputService(Registry) && Registry.Count() == 1);
        auto StillInstalled = GetInputFrames(Registry);
        EXPECT(StillInstalled && &*StillInstalled == &Host && &*Existing == &Host);
    }
    EXPECT(Registry.Unregister<IInputFrames>(&Host));
    EXPECT(!GetInputFrames(Registry) && Manager.InstallBatch(Plugins, Directory));
    auto Frames = GetInputFrames(Registry);
    auto Actions = GetInputService(Registry);
    EXPECT(Frames && Actions && !GetInputFrames());
    CheckFrames(*Frames, *Actions);
    EXPECT(Manager.BeginUninstall("Input").IsPending());
    EXPECT(!GetInputFrames(Registry) && !GetInputService(Registry));
    Actions.Reset();
    EXPECT(Manager.Poll().IsPending());
    std::uint64_t Cursor = 26;
    std::vector<FInputFrame> Copy;
    EXPECT(Frames->ReadInputFrames(Cursor, Copy) == R::Complete && Cursor == 27);
    Frames.Reset();
    EXPECT(Manager.Wait() && Registry.Count() == 0);
    EXPECT(Copy.size() == 1 && Copy[0].FrameNumber == 27);
    EXPECT(Manager.InstallBatch(Plugins, Directory));
    auto Fresh = GetInputFrames(Registry);
    EXPECT(Fresh);
    CheckDevices(*Fresh);
    Fresh.Reset();
    EXPECT(Manager.UninstallAll() && Registry.Count() == 0);
    EXPECT(Manager.InstallBatch(Plugins, Directory));
    Fresh = GetInputFrames(Registry);
    EXPECT(Fresh);
    CheckHistory(*Fresh);
}
} // namespace

int main()
{
    FHostFrames Host;
    FServiceRegistry Registry;
    FModuleManager Manager(Registry);
    bool Passed = false;
    try
    {
        CheckModule(Manager, Registry, Host);
        Passed = true;
    }
    catch (const std::exception& Error)
    {
        std::fprintf(stderr, "Input frames: %s\n", Error.what());
    }
    catch (...) { std::fprintf(stderr, "Unexpected error testing Input frames\n"); }
    if (Manager.GetOperationStatus() == EModuleOperationStatus::Pending && !Manager.Wait())
        Passed = false;
    if (Manager.GetOperationStatus() == EModuleOperationStatus::Blocked || !Manager.UninstallAll())
    {
        std::fprintf(stderr, "Unable to safely unload Input\n");
        std::_Exit(EXIT_FAILURE);
    }
    return Registry.Count() == 0 && Passed ? 0 : 1;
}
