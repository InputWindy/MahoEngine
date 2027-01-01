// Exercise the real default UI through the public Input service, without rendering.
#include <MahoPlugins.h>
#include <UI/UI.h>
#include <Input/IInputFrames.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <vector>

namespace
{
using namespace Maho;
using E = HAL::EWindowEvent;
using K = HAL::EKey;
using Event = HAL::FWindowEvent;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

Event Pointer(E Type, double X = 20, double Y = 10)
{
	Event Result{Type};
	Result.X = X;
	Result.Y = Y;
	Result.Button = HAL::EMouseButton::Left;
	Result.TouchId = 42;
	Result.Pointer = HAL::EPointerType::Finger;
	return Result;
}

void Exercise(FServiceRegistry& Registry, const char* FontPath)
{
	FUIContext UI, Peer;
	auto Input = GetInputFrames(Registry);
	CHECK(Input && UI.Initialize(Registry) && Peer.Initialize(Registry));
	std::vector<std::byte> Bytes(128);
	CHECK(!UI.SetFontData(Bytes));
	if (FontPath)
	{
		std::ifstream Font(FontPath, std::ios::binary | std::ios::ate);
		CHECK(Font && Font.tellg() > 0);
		Bytes.resize(static_cast<std::size_t>(Font.tellg()));
		Font.seekg(0);
		CHECK(Font.read(reinterpret_cast<char*>(Bytes.data()), static_cast<std::streamsize>(Bytes.size())));
		CHECK(UI.SetFontData(Bytes) && !UI.SetFontData(Bytes));
		Bytes.clear();
		Bytes.shrink_to_fit();
	}
	FUIViewDesc View;
	View.Id = "Panel";
	View.bOverlay = View.bNoPadding = true;
	View.DefaultPosX = View.DefaultPosY = 0;
	View.DefaultWidth = 320;
	View.DefaultHeight = 180;
	CHECK(UI.RegisterView(View));
	std::vector<FUINode> Nodes;
	FUIBuilder Build(Nodes);
	auto& B = Build.Button("Save", "Save");
	B.Width = 100;
	B.Height = 30;
	Build.InputText("Edit", "Name", "").Width = 200;
	Build.InputText("Other", "Other", "").Width = 200;
	Build.Checkbox("Flag", "Enabled", false);
	CHECK(Peer.RegisterView(View) && Peer.UpdateViewTree(View.Id, Nodes));
	CHECK(UI.UpdateViewTree(View.Id, Build.TakeNodes()));
	HAL::FWindowMetrics Metrics;
	Metrics.Width = 640; Metrics.Height = 360;
	Metrics.PixelWidth = 1280; Metrics.PixelHeight = 720;
	Metrics.Generation = 1;
	Metrics.Focused = true;
	std::uint64_t Number = 0;
	auto Tick = [&](std::initializer_list<Event> Events)
	{
		CHECK(Input->PollEvents(++Number, Events, 0, Metrics, false));
		CHECK(UI.Update(1.f/60));
		CHECK(UI.GetInputCapture().LastInputFrame == Number);
		if (Peer.IsInitialized())
		{
			CHECK(Peer.Update(1.f/60));
			CHECK(Peer.GetInputCapture().LastInputFrame == Number);
		}
	};
	auto Drain = [&]
	{
		std::vector<FUIEvent> Out;
		CHECK(UI.DrainEvents(View.Id, Out).Complete());
		return Out;
	};
	Tick({});
	Tick({Pointer(E::MouseMove)});
	const auto First = UI.GetDrawPacket();
	CHECK(First && First->Width == 640 && First->Height == 360 && UI.GetViewCount() == 1);
	CHECK(!First->Vertices.empty() && !First->Indices.empty() && !First->Atlases.empty());
	CHECK(UI.GetInputCapture().Mouse);
	const auto OldRevision = First->Revision;
	const auto OldCount = First->Vertices.size();
	CHECK(!UI.Update(0) && UI.GetDrawPacket() == First);
	Tick({Pointer(E::MouseDown)});
	CHECK(UI.GetInputCapture().Buttons.test(0) && !UI.GetInputCapture().TouchId);
	Tick({Pointer(E::MouseUp)});
	CHECK(UI.GetInputCapture().Buttons.test(0));
	auto Clicks = Drain();
	CHECK(Clicks.size()==1 && Clicks.front().Type==EUIEventType::Clicked && Clicks.front().NodeId=="Save");
	std::vector<FUIEvent> PeerEvents;
	CHECK(Peer.DrainEvents(View.Id, PeerEvents).Complete());
	CHECK(PeerEvents.size() == 1 && PeerEvents.front().Type == EUIEventType::Clicked
		&& PeerEvents.front().NodeId == "Save");
	for (int I = 0; I < 5; ++I) CHECK(UI.Update(.016f) && Peer.Update(.016f));
	CHECK(Drain().empty() && !UI.GetInputCapture().Buttons.any());
	CHECK(First->Revision == OldRevision && First->Vertices.size() == OldCount);
	CHECK(UI.GetDrawPacket()->Revision > OldRevision && First->Atlases.front()==UI.GetDrawPacket()->Atlases.front());

	// Same input batch, both edges. Dear ImGui may consume the second edge next tick.
	// Saturate only the peer. Its backend's click must be reported as rejected there,
	// while this context delivers the very same click normally.
	for (std::size_t I = 0; I < FUIViews::MaxEventsPerView; ++I)
	{
		CHECK(Peer.PushEvent(FUIEvent{EUIEventType::Clicked, View.Id, "Older"}));
	}
	Tick({Pointer(E::MouseDown), Pointer(E::MouseUp)});
	Tick({}); Tick({});
	CHECK(Drain().size()==1);
	PeerEvents.clear();
	const auto PeerLoss = Peer.DrainEvents(View.Id, PeerEvents);
	CHECK(PeerLoss.RejectedActions == 1 && !PeerLoss.DroppedSamples);
	CHECK(PeerEvents.size() == FUIViews::MaxEventsPerView && PeerEvents.back().NodeId == "Older");
	Tick({Pointer(E::MouseDown)});
	Tick({Event{E::FocusLost}});
	CHECK(!UI.GetInputCapture().Mouse && !UI.GetInputCapture().Keyboard);
	Tick({Event{E::FocusGained}, Pointer(E::MouseUp)});
	Tick({});
	CHECK(Drain().empty());
	Tick({Pointer(E::TouchDown),Pointer(E::TouchCancel)});
	Tick({}); Tick({});
	CHECK(Drain().empty() && !UI.GetInputCapture().Buttons.any());
	Tick({Pointer(E::MouseDown),Event{E::CaptureLost}});
	Tick({Pointer(E::MouseUp)});
	Tick({});
	CHECK(Drain().empty());
	Tick({Pointer(E::TouchDown)});
	Tick({Pointer(E::TouchCancel)});
	CHECK(!UI.GetInputCapture().TouchId && !UI.GetInputCapture().Buttons.any());
	Tick({});
	CHECK(Drain().empty());
	Tick({Pointer(E::TouchDown)});
	Tick({Pointer(E::TouchUp)});
	Tick({}); Tick({});
	CHECK(Drain().size()==1 && !UI.GetInputCapture().Mouse);
	// Left thumb on gameplay, right thumb on Save. Positions are logical
	// (640x360, with a 320x180 panel), even on a 1280x720 framebuffer.
	auto Walk = Pointer(E::TouchDown, 500, 300);
	Walk.TouchId = 0;
	auto Cross = Pointer(E::TouchMove);
	Cross.TouchId = Walk.TouchId;
	auto Lift = Cross;
	Lift.Type = E::TouchUp;
	for (bool Together : {false, true})
	{
		if (Together) Tick({Walk, Pointer(E::TouchDown)});
		else
		{
			Tick({Walk});
			CHECK(!UI.GetInputCapture().Mouse && !UI.GetInputCapture().Buttons.any() && !UI.GetInputCapture().TouchId);
			Tick({Pointer(E::TouchDown)});
		}
		CHECK(UI.GetInputCapture().Buttons.test(0) && UI.GetInputCapture().TouchId==42 && Peer.GetInputCapture().TouchId==42);
		std::vector<FInputFrame> Samples;
		auto Last = Number - 1;
		CHECK(Input->ReadInputFrames(Last, Samples)==EInputFrameRead::Complete && Samples.size()==1);
		CHECK(Samples[0].Touches.size()==2 && Samples[0].Touches[0].TouchId==0 && Samples[0].Touches[1].TouchId==42);
		Tick({Cross, Pointer(E::TouchUp)});
		CHECK(UI.GetInputCapture().TouchId==42);
		Tick({Lift});
		Tick({});
		const auto Saved = Drain();
		CHECK(Saved.size()==1 && Saved.front().NodeId=="Save" && Saved.front().Type==EUIEventType::Clicked);
		CHECK(!UI.GetInputCapture().Mouse && !UI.GetInputCapture().Buttons.any() && !UI.GetInputCapture().TouchId);
	}
	// Zero can also own the control. A second finger cannot steal or
	// cancel it, and leaving the panel does not transfer the drag.
	auto Press = Pointer(E::TouchDown);
	Press.TouchId = 0;
	auto Outside = Walk;
	Outside.Type = E::TouchMove;
	Tick({Press, Pointer(E::TouchDown)});
	CHECK(UI.GetInputCapture().TouchId==0);
	Tick({Outside, Pointer(E::TouchCancel)});
	CHECK(UI.GetInputCapture().TouchId==0);
	Tick({Lift});
	CHECK(UI.GetInputCapture().TouchId==0);
	Tick({}); Tick({});
	CHECK(Drain().size()==1 && !UI.GetInputCapture().TouchId);
	Tick({Press});
	Tick({Event{E::FocusLost}});
	CHECK(!UI.GetInputCapture().TouchId && !UI.GetInputCapture().Buttons.any());
	Tick({Event{E::FocusGained}, Lift});
	Tick({});
	CHECK(Drain().empty());
	Tick({Press});
	++Metrics.Generation;
	Tick({Lift});
	Tick({});
	CHECK(!UI.GetInputCapture().TouchId && Drain().empty());
	Tick({Pointer(E::MouseMove, 25, 43), Pointer(E::MouseDown,25,43)});
	Tick({Pointer(E::MouseUp,25,43)});
	Tick({});
	auto Capture = UI.GetInputCapture();
	CHECK(Capture.Text && Capture.Keyboard && Capture.TextSession);
	// The same input frame reaches both contexts. Session-tagged text belongs to only one.
	const auto PeerCapture = Peer.GetInputCapture();
	CHECK(PeerCapture.Text && PeerCapture.TextSession && PeerCapture.TextSession != Capture.TextSession);
	PeerEvents.clear();
	CHECK(Peer.DrainEvents(View.Id, PeerEvents).Complete());
	Event Preedit{E::Composition};
	Preedit.Edit.Session = Capture.TextSession;
	Preedit.Edit.Text = u"zhong";
	const auto BeforePreedit = UI.GetDrawPacket()->Vertices.size();
	Tick({Preedit});
	CHECK(UI.GetDrawPacket()->Vertices.size() > BeforePreedit && Drain().empty());
	Event Character{E::Text};
	Character.Codepoint = U'中';
	Character.Edit.Session = Capture.TextSession;
	Event PeerCharacter = Character;
	PeerCharacter.Edit.Session = PeerCapture.TextSession;
	PeerCharacter.Codepoint = U'p';
	Tick({PeerCharacter, Character});
	auto Text = Drain();
	CHECK(Text.size()==1 && Text[0].StringValue=="中" && Text[0].Type==EUIEventType::TextChanged);
	PeerEvents.clear();
	CHECK(Peer.DrainEvents(View.Id, PeerEvents).Complete());
	CHECK(PeerEvents.size() == 1 && PeerEvents[0].StringValue == "p"
		&& PeerEvents[0].Type == EUIEventType::TextChanged);
	Peer.Shutdown();
	CHECK(UI.GetInputCapture().TextSession == Capture.TextSession);
	Event Snapshot{E::TextEdit};
	Snapshot.Edit.Session = Capture.TextSession;
	Snapshot.Edit.Text = u"中🌸文";
	Snapshot.Edit.SelectionStart = Snapshot.Edit.SelectionEnd = 4;
	Snapshot.Edit.MarkedStart = 3;
	Snapshot.Edit.MarkedEnd = 4;
	Tick({Snapshot});
	CHECK(Drain().empty());
	Snapshot.Edit.MarkedStart = Snapshot.Edit.MarkedEnd = -1;
	Tick({Snapshot});
	Text = Drain();
	CHECK(Text.size()==1 && Text[0].StringValue=="中🌸文");
	Snapshot.Edit.SelectionStart = Snapshot.Edit.SelectionEnd = 1;
	Tick({Snapshot});
	CHECK(Drain().empty());
	Snapshot.Edit.Session++;
	Snapshot.Edit.Text = u"stale";
	Tick({Snapshot});
	CHECK(Drain().empty());
	Event Down{E::KeyDown};
	Down.Key = K::Enter;
	Tick({Down});
	CHECK(UI.GetInputCapture().Keys.test(static_cast<unsigned>(K::Enter)));
	Text = Drain();
	CHECK(Text.size()==1 && Text[0].StringValue=="中🌸文" && Text[0].Type==EUIEventType::TextSubmitted);
	Down.Type = E::KeyUp;
	Tick({Down});
	CHECK(UI.GetInputCapture().Keys.test(static_cast<unsigned>(K::Enter)));
	Tick({});
	CHECK(!UI.GetInputCapture().Keys.any());

	// Trickle must not transfer text across sessions, even when focus and
	// committed input arrive together. A marked edit must not survive cancel.
	const auto FocusField = [&](double Y)
	{
		Tick({Pointer(E::MouseMove, 25, Y), Pointer(E::MouseDown,25,Y)});
		Tick({Pointer(E::MouseUp,25,Y)});
		Tick({});
		CHECK(UI.GetInputCapture().Text);
	};
	FocusField(43);
	Character.Edit.Session = UI.GetInputCapture().TextSession;
	Character.Codepoint = U'q';
	Tick({Pointer(E::MouseMove,25,68), Pointer(E::MouseDown,25,68), Character});
	Tick({Pointer(E::MouseUp,25,68)});
	Tick({}); Tick({});
	CHECK(UI.GetInputCapture().Text && UI.GetInputCapture().TextSession != Character.Edit.Session);
	CHECK(Drain().empty());
	Character.Edit.Session = UI.GetInputCapture().TextSession;
	Tick({Character});
	Text = Drain();
	CHECK(Text.size()==1 && Text[0].NodeId=="Other" && Text[0].StringValue=="q");
	Snapshot.Edit.Session = Character.Edit.Session;
	Snapshot.Edit.Text = u"qabc";
	Snapshot.Edit.MarkedStart = 1; Snapshot.Edit.MarkedEnd = 4;
	Tick({Snapshot});
	Event Cancel{E::TextCancelled};
	Cancel.Edit.Session = Character.Edit.Session;
	Tick({Cancel}); Tick({});
	CHECK(!UI.GetInputCapture().Text && Drain().empty());
	std::vector<FUIViewSnapshot> Views;
	UI.SnapshotViewsForScope("", Views);
	CHECK(Views.size()==1 && Views[0].Children[2].TextValue == "q");
	FocusField(68);
	Cancel.Edit.Session = Snapshot.Edit.Session = UI.GetInputCapture().TextSession;
	Snapshot.Edit.Text = u"final";
	Snapshot.Edit.MarkedStart = Snapshot.Edit.MarkedEnd = -1;
	Tick({Snapshot, Cancel});
	Text = Drain();
	CHECK(!UI.GetInputCapture().Text && Text.size()==1 && Text[0].NodeId=="Other"
		&& Text[0].StringValue=="final" && Text[0].Type==EUIEventType::TextChanged);
	Tick({});
	CHECK(Drain().empty());
	FocusField(43);
	Tick({Walk});
	CHECK(!UI.GetInputCapture().Text && !UI.GetInputCapture().TouchId);
	Tick({Cross, Lift});
	Tick({});
	CHECK(Drain().empty());

	Tick({Pointer(E::MouseMove), Pointer(E::MouseDown)});
	CHECK(UI.GetInputCapture().Buttons.test(0));
	CHECK(UI.SetViewVisible(View.Id, false));
	Tick({});
	Tick({Pointer(E::MouseUp)});
	CHECK(UI.GetInputCapture().Buttons.test(0));
	Tick({});
	CHECK(!UI.GetInputCapture().Buttons.any() && Drain().empty());
	CHECK(UI.SetViewVisible(View.Id, true));
	Tick({});

	// Reader overrun after a down cannot fabricate a click from a later release.
	Tick({Pointer(E::MouseDown)});
	for (unsigned I = 0; I < KInputFrameHistory+1; ++I) CHECK(Input->PollEvents(++Number, {}, 0, Metrics, false));
	Tick({Pointer(E::MouseUp)});
	CHECK(UI.GetInputCapture().InputOverflow && Drain().empty());
	Tick({});
	CHECK(!UI.GetInputCapture().InputOverflow);
	CHECK(UI.SetViewVisible("Panel", false));
	Tick({});
	CHECK(!UI.GetInputCapture().Mouse && !UI.GetInputCapture().Keyboard);
	CHECK(UI.GetDrawPacket()->Commands.empty());

	// Independent readers never consume one another's history.
	std::vector<FInputFrame> History;
	std::uint64_t Cursor = 0;
	CHECK(Input->ReadInputFrames(Cursor, History)==EInputFrameRead::Overflow);
	CHECK(History.size()==KInputFrameHistory && Cursor==Number);
	CHECK(UI.SetViewVisible(View.Id, true));
	CHECK(UI.UnregisterView(View.Id));
	View.DefaultWidth = 1400; View.DefaultHeight = 1000;
	Metrics.Width = Metrics.PixelWidth = 1400;
	Metrics.Height = Metrics.PixelHeight = 1000;
	CHECK(UI.RegisterView(View));
	FUIBuilder Builder(Nodes);
	auto& Canvas = Builder.AddCanvas("screen");
	FUIBuilder Cells(Canvas.Children);
	for (int I = 0; I < 2000; ++I)
	{
		auto& Node = Cells.Button(std::to_string(I), "x");
		Node.Width = 22; Node.Height = 20;
		Node.Anchor = FUILayoutAnchor::Point(0,0);
		Node.Anchor.OffsetLeft = float((I%50)*26);
		Node.Anchor.OffsetTop = float((I/50)*24);
	}
	CHECK(UI.UpdateViewTree(View.Id, Builder.TakeNodes()));
	Tick({Pointer(E::MouseMove, 1280, 944)});
	Tick({Pointer(E::MouseDown, 1280, 944)});
	Tick({Pointer(E::MouseUp, 1280, 944)});
	Clicks = Drain();
	CHECK(Clicks.size()==1 && Clicks.front().NodeId=="1999");
	std::vector<double> Times;
	Views.clear();
	UI.SnapshotViewsForScope("", Views);
	CHECK(Views.size() == 1 && Views[0].Children.size() == 1 && Views[0].Children[0].Children.size() == 2000);
	CHECK(UI.GetDrawPacket() && !UI.GetDrawPacket()->Atlases.empty());
	auto Page = UI.GetDrawPacket()->Atlases.front();
	FUIInvalidationCacheStats LayoutBefore{}, LayoutAfter{};
	CHECK(UI.GetViewLayoutStats(View.Id, LayoutBefore));
	for (int I = 0; I < 130; ++I)
	{
		auto Start = std::chrono::steady_clock::now();
		Tick({});
		auto Stop = std::chrono::steady_clock::now();
		if (I >= 10) Times.push_back(std::chrono::duration<double, std::micro>(Stop-Start).count());
		const auto Frame = UI.GetDrawPacket();
		CHECK(Frame && !Frame->Atlases.empty() && Frame->Atlases.front()==Page && Frame->Vertices.size()>8192);
		CHECK(!Frame->Indices.empty() && *std::max_element(Frame->Indices.begin(), Frame->Indices.end())<Frame->Vertices.size());
	}
	std::sort(Times.begin(), Times.end());
	std::printf("UI Input + Update 2k buttons (120 samples) median=%.1f us p95=%.1f us vertices=%zu atlas_changes=0\n",
		Times[60], Times[113], UI.GetDrawPacket()->Vertices.size());
	CHECK(UI.GetViewLayoutStats(View.Id, LayoutAfter) && LayoutAfter.Hits == LayoutBefore.Hits + 130
		&& LayoutAfter.Recomputes == LayoutBefore.Recomputes);
	CHECK(UI.BindProperty(View.Id, {"1999", "Label"}));
	CHECK(UI.UpdateBoundValue(View.Id, "1999", "Label", FUIPropertyValue::MakeLabel("Changed")));
	CHECK(UI.FlushDirtyBindings(View.Id) == 1);
	Tick({});
	CHECK(UI.GetViewLayoutStats(View.Id, LayoutAfter) && LayoutAfter.Recomputes == LayoutBefore.Recomputes + 1);
	CHECK(UI.Update(1.f/60, {.FontSize = 18}));
	CHECK(UI.GetViewLayoutStats(View.Id, LayoutAfter) && LayoutAfter.Recomputes == LayoutBefore.Recomputes + 2);
	if (FontPath)
	{
		const auto Original = Page->RGBA;
		FUIBuilder Glyphs(Nodes);
		for (unsigned Line = 0; Line < 24; ++Line)
		{
			std::string Label;
			for (unsigned Col = 0; Col < 50; ++Col) UIAppendUtf8(Label, 0x4e00 + 50*Line + Col);
			Glyphs.Text(Label);
		}
		CHECK(UI.UpdateViewTree(View.Id, Glyphs.TakeNodes()));
		Tick({});
		CHECK(UI.GetDrawPacket()->Vertices.size() >= 1200*4);
		CHECK(UI.GetDrawPacket()->Atlases.back()->Revision > Page->Revision && Page->RGBA == Original);
		Tick({});
		const auto Warm = UI.GetDrawPacket()->Atlases.back();
		Tick({});
		CHECK(Warm == UI.GetDrawPacket()->Atlases.back());
		std::printf("CJK font: 1200 codepoints, preserved old page, new atlas %ux%u\n", Warm->Width, Warm->Height);
	}
}
} // namespace

int main(int argc, char** argv)
{
	FServiceRegistry Registry;
	FModuleManager Manager(Registry);
	if (!Manager.InstallBatch(Plugins, std::filesystem::current_path())) return 1;
	bool Passed = false;
	try { Exercise(Registry, argc > 1 ? argv[1] : nullptr); Passed = true; }
	catch (const std::exception& Error) { std::fprintf(stderr, "UIInput: %s\n", Error.what()); }
	return Manager.UninstallAll() && Passed && Registry.Count()==0 ? 0 : 1;
}
