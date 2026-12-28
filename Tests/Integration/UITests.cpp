#include <MahoPlugins.h>
#include <UI/UI.h>
#include "UIValidationCases.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if __has_include(<GameplayFramework/GameplayFramework.h>) || __has_include(<ECS/IECS.h>) \
	|| __has_include(<RenderFramework/RenderFramework.h>) || __has_include(<RDG/IRDG.h>) \
	|| __has_include(<RHI/IRHI.h>)
#error A standalone UI context cannot require a gameplay world or a renderer
#endif

namespace
{
using namespace Maho;

#define EXPECT(Expr) do { if (!(Expr)) throw std::runtime_error(#Expr); } while (false)

bool Near(float A, float B, float Eps = 1.0e-3f) noexcept
{
	return std::fabs(A - B) <= Eps;
}

void CheckViewsAndEvents(FUIContext& UI)
{
	EXPECT(UI.GetViewCount() == 0u);
	EXPECT(!UI.RegisterView({}));

	FUIViewDesc Hud;
	Hud.Id          = "HUD";
	Hud.Title       = "HUD";
	Hud.RenderScope = "Game";
	Hud.bOverlay    = true;
	EXPECT(UI.RegisterView(Hud));
	EXPECT(!UI.RegisterView(Hud)); // duplicate rejected without touching live view
	EXPECT(UI.GetViewCount() == 1u);

	FUIViewDesc GlobalOverlay;
	GlobalOverlay.Id          = "Toast";
	GlobalOverlay.Title       = "Toast";
	GlobalOverlay.RenderScope = ""; // visible in every scope
	EXPECT(UI.RegisterView(GlobalOverlay));
	EXPECT(UI.GetViewCount() == 2u);

	std::vector<FUINode> Nodes;
	FUIBuilder           Builder(Nodes);
	Builder.ColoredText("FPS 60", FUIVal4{ 1.0f, 0.9f, 0.4f, 1.0f });
	Builder.Button("BtnPlay", "Play");
	Builder.Checkbox("ChkVsync", "VSync", true);
	Builder.SliderFloat("SldVol", "Volume", 0.5f, 0.0f, 1.0f);
	Builder.DragFloat("DrgFov", "FOV", 75.0f, 0.5f, 30.0f, 120.0f);
	Builder.DragFloat3("DrgPos", "Pos", FUIVal3{ 1.0f, 2.0f, 3.0f }, 0.1f);
	Builder.ColorEdit4("ClrTint", "Tint", FUIVal4{ 0.2f, 0.4f, 0.6f, 1.0f });
	Builder.Image("ImgPreview", FUITextureHandle{ 7u, 2u }, 128.0f, 64.0f, false);
	Builder.InputText("TxtName", "Name", "Maho");
	Builder.Selectable("SelA", "Item A", true);
	Builder.Separator();
	Builder.SameLine();
	Builder.Spacing();
	Builder.ProgressBar(0.75f, "75%");
	FUINode& Header = Builder.AddCollapsingHeader("HdrStats", "Stats", true);
	Builder.Sub(Header.Children).Text("Entities: 42");
	EXPECT(UI.UpdateViewTree("HUD", Builder.TakeNodes()));
	EXPECT(!UI.UpdateViewTree("Missing", {}));

	std::vector<FUIViewSnapshot> GameScope;
	UI.SnapshotViewsForScope("Game", GameScope);
	EXPECT(GameScope.size() == 2u);

	std::vector<FUIViewSnapshot> MenuScope;
	UI.SnapshotViewsForScope("Menu", MenuScope);
	EXPECT(MenuScope.size() == 1u && MenuScope[0].Desc.Id == "Toast");

	const IUIViewReader& Reader = UI;
	std::vector<FUIViewInfo> Info;
	EXPECT(Reader.ReadViews("Menu", Info) == 2u);
	EXPECT(Info.size() == 1u && Info[0].Id == "Toast" && Info[0].RootNodeCount == 0u);

	std::vector<FUIViewSnapshot> AllScope;
	UI.SnapshotViewsForScope("", AllScope);
	EXPECT(AllScope.size() == 2u);

	EXPECT(UI.SetViewVisible("HUD", false));
	GameScope.clear();
	UI.SnapshotViewsForScope("Game", GameScope);
	EXPECT(GameScope.size() == 1u && GameScope[0].Desc.Id == "Toast");
	EXPECT(UI.SetViewVisible("HUD", true));

	// Pending actions belong to a registered view, never a future reuse of the same ID.
	FUIEvent PreEvent;
	PreEvent.Type   = EUIEventType::Clicked;
	PreEvent.ViewId = "FutureView";
	PreEvent.NodeId = "Btn0";
	EXPECT(!UI.PushEvent(PreEvent));
	std::vector<FUIEvent> Drained;
	EXPECT(UI.DrainEvents("FutureView", Drained).Complete() && Drained.empty());

	// Overflow cap drops oldest
	for (int I = 0; I < 4100; ++I)
	{
		FUIEvent Ev;
		Ev.Type       = EUIEventType::FloatChanged;
		Ev.ViewId     = "HUD";
		Ev.NodeId     = "SldVol";
		Ev.FloatValue = static_cast<float>(I);
		EXPECT(UI.PushEvent(std::move(Ev)));
	}
	Drained.clear();
	const auto Samples = UI.DrainEvents("HUD", Drained);
	EXPECT(Samples.DroppedSamples == 4 && Samples.RejectedActions == 0);
	EXPECT(Drained.size() == 4096u);
	EXPECT(Near(Drained.front().FloatValue, 4.0f));
	EXPECT(Near(Drained.back().FloatValue, 4099.0f));

	// Flood from a slider must never evict a click. Verify the order around a later submission.
	constexpr std::size_t Burst = 131072;
	constexpr std::size_t Capacity = FUIViews::MaxEventsPerView;
	PreEvent.ViewId = Hud.Id;
	EXPECT(UI.PushEvent(PreEvent));
	Drained.clear();
	const auto Begin = std::chrono::steady_clock::now();
	for (std::size_t I = 0; I < Burst; ++I)
	{
		if (I == Burst - 1)
		{
			FUIEvent Submit{EUIEventType::TextSubmitted, Hud.Id, "TxtName"};
			Submit.StringValue = "OK";
			EXPECT(UI.PushEvent(std::move(Submit)));
		}
		FUIEvent Ev{EUIEventType::FloatChanged, Hud.Id, "SldVol"};
		Ev.FloatValue = static_cast<float>(I);
		EXPECT(UI.PushEvent(std::move(Ev)));
	}
	const auto Pushed = std::chrono::steady_clock::now();
	const auto Mixed = UI.DrainEvents(Hud.Id, Drained);
	const auto End = std::chrono::steady_clock::now();
	EXPECT(!Mixed.Complete() && Mixed.DroppedSamples == Burst + 2 - Capacity && Mixed.RejectedActions == 0);
	EXPECT(Drained.size() == Capacity && Drained.front().NodeId == "Btn0");
	for (std::size_t I = 1; I < Capacity - 2; ++I)
	{
		EXPECT(Drained[I].Type == EUIEventType::FloatChanged);
		EXPECT(Drained[I].FloatValue == static_cast<float>(Burst - Capacity + I + 1));
	}
	EXPECT(Drained[Capacity - 2].StringValue == "OK" && Drained.back().FloatValue == Burst - 1);
	EXPECT(UI.DrainEvents(Hud.Id, Drained).Complete() && Drained.size() == Capacity);
	using Us = std::chrono::duration<double, std::micro>;
	std::printf("ui_delivery samples=%zu push_ns=%.2f drain_us=%.2f retained=%zu\n", Burst,
		Us(Pushed - Begin).count() * 1000 / Burst, Us(End - Pushed).count(), Drained.size());

	// All slots contain actions. Reject further arrivals and report loss to both endpoints.
	for (std::size_t I = 0; I < Capacity; ++I)
	{
		PreEvent.FloatValue = static_cast<float>(I);
		EXPECT(UI.PushEvent(PreEvent));
	}
	EXPECT(!UI.PushEvent(PreEvent));
	EXPECT(!UI.PushEvent(FUIEvent{EUIEventType::FloatChanged, Hud.Id, "SldVol"}));
	Drained.clear();
	EXPECT(UI.DrainEvents("Toast", Drained).Complete() && Drained.empty());
	const auto Full = UI.DrainEvents(Hud.Id, Drained);
	EXPECT(Full.RejectedActions == 1 && Full.DroppedSamples == 1 && Drained.size() == Capacity);
	for (std::size_t I = 0; I < Capacity; ++I) EXPECT(Drained[I].FloatValue == static_cast<float>(I));
	EXPECT(UI.PushEvent(PreEvent));
	EXPECT(UI.UnregisterView("Toast"));
	EXPECT(!UI.UnregisterView("Toast"));
	EXPECT(UI.UnregisterView("HUD"));
	EXPECT(UI.RegisterView(Hud));
	Drained.clear();
	EXPECT(UI.DrainEvents(Hud.Id, Drained).Complete() && Drained.empty());
	EXPECT(UI.UnregisterView(Hud.Id));
	EXPECT(UI.GetViewCount() == 0u);
}

void CheckRetainedLayoutAndMultiRoot(FUIContext& UI)
{
	FUIViewDesc Desc;
	Desc.Id = "LayoutView";
	EXPECT(UI.RegisterView(Desc));

	std::vector<FUINode> Nodes;
	FUIBuilder           Root(Nodes);

	// Root 1: full-screen VerticalBox with weighted children + retained panel
	FUINode& VBox      = Root.AddVerticalBox("RootVBox", FUILayoutAnchor::Stretch());
	VBox.Padding       = FUILayoutPadding{ 10.0f, 10.0f, 10.0f, 10.0f };
	VBox.LayoutSpacing = 8.0f;
	{
		FUIBuilder V(VBox.Children);
		FUINode&   Header = V.AddHorizontalBox("TopBar");
		Header.Height     = 40.0f;
		Header.bRetainToTarget = true;
		{
			FUIBuilder H(Header.Children);
			FUINode&   Left  = H.Button("BtnLeft", "Left");
			Left.LayoutWeight = 1.0f;
			Left.bFocusable   = true;
			FUINode&   Right = H.Button("BtnRight", "Right");
			Right.LayoutWeight = 2.0f;
			Right.bFocusable   = true;
		}
		FUINode& Body = V.AddGrid("InvGrid", 2u);
		Body.LayoutWeight    = 1.0f;
		Body.LayoutSpacing   = 4.0f;
		Body.bRetainToTarget = true;
		{
			FUIBuilder G(Body.Children);
			G.Button("Cell0", "A").bFocusable = true;
			G.Button("Cell1", "B").bFocusable = true;
			G.Button("Cell2", "C").bFocusable = true;
			G.Button("Cell3", "D").bFocusable = true;
		}
		FUINode& Scroll     = V.AddScrollBox("LogScroll");
		Scroll.Height       = 60.0f;
		Scroll.ScrollOffsetY = 12.0f;
		{
			FUIBuilder S(Scroll.Children);
			for (int I = 0; I < 6; ++I)
			{
				S.Text("Line " + std::to_string(I));
			}
		}
	}

	// Root 2: second top-level sibling anchored bottom-right (verifies multi-root traversal)
	FUINode& Overlay = Root.AddOverlay("BadgeOverlay", FUILayoutAnchor::Point(0.5f, 0.5f));
	Overlay.Width    = 80.0f;
	Overlay.Height   = 30.0f;
	{
		FUIBuilder O(Overlay.Children);
		O.Text("OK");
	}

	EXPECT(UI.UpdateViewTree("LayoutView", Root.TakeNodes()));

	FUILayoutContext Ctx;
	Ctx.ViewportWidth  = 800.0f;
	Ctx.ViewportHeight = 600.0f;
	EXPECT(UI.ComputeViewLayout("LayoutView", Ctx));  // first evaluation recomputes
	EXPECT(!UI.ComputeViewLayout("LayoutView", Ctx)); // identical tree + viewport -> cache hit

	FUIInvalidationCacheStats Stats;
	EXPECT(UI.GetViewLayoutStats("LayoutView", Stats));
	EXPECT(Stats.Evaluations == 2u && Stats.Recomputes == 1u && Stats.Hits == 1u);
	EXPECT(Stats.RetainedPanels == 2u && Stats.DirtyRetainedPanels == 2u);

	FUILayoutDocument Doc;
	EXPECT(UI.CopyViewLayout("LayoutView", Doc));
	EXPECT(Doc.bEvaluated);
	const FUILayoutRecord* RootRec    = Doc.FindRecord("RootVBox");
	const FUILayoutRecord* TopBarRec  = Doc.FindRecord("TopBar");
	const FUILayoutRecord* ScrollRec  = Doc.FindRecord("LogScroll");
	const FUILayoutRecord* OverlayRec = Doc.FindRecord("BadgeOverlay");
	const FUILayoutRecord* Cell0Rec   = Doc.FindRecord("Cell0");
	const FUILayoutRecord* Cell1Rec   = Doc.FindRecord("Cell1");
	const FUILayoutRecord* Cell2Rec   = Doc.FindRecord("Cell2");
	EXPECT(RootRec && TopBarRec && ScrollRec && OverlayRec && Cell0Rec && Cell1Rec && Cell2Rec);
	EXPECT(Near(RootRec->Rect.Width, 800.0f) && Near(RootRec->Rect.Height, 600.0f));
	EXPECT(Near(TopBarRec->Rect.X, 10.0f) && Near(TopBarRec->Rect.Y, 10.0f));
	EXPECT(Near(TopBarRec->Rect.Width, 780.0f) && Near(TopBarRec->Rect.Height, 40.0f));
	EXPECT(ScrollRec->ScrollContentHeight > 60.0f);
	EXPECT(Near(OverlayRec->Rect.X, 400.0f) && Near(OverlayRec->Rect.Y, 300.0f));
	EXPECT(Cell1Rec->Rect.X > Cell0Rec->Rect.X && Near(Cell1Rec->Rect.Y, Cell0Rec->Rect.Y));
	EXPECT(Near(Cell2Rec->Rect.X, Cell0Rec->Rect.X) && Cell2Rec->Rect.Y > Cell0Rec->Rect.Y);

	// Viewport resize invalidates cache
	Ctx.ViewportWidth = 1024.0f;
	EXPECT(UI.ComputeViewLayout("LayoutView", Ctx));
	EXPECT(UI.CopyViewLayout("LayoutView", Doc));
	EXPECT(Near(Doc.FindRecord("RootVBox")->Rect.Width, 1024.0f));

	EXPECT(UI.InvalidateViewLayout("LayoutView"));
	EXPECT(UI.ComputeViewLayout("LayoutView", Ctx));

	EXPECT(UI.UnregisterView("LayoutView"));
}

void CheckFocusAndLayers(FUIContext& UI)
{
	FUIViewDesc Desc;
	Desc.Id = "Menu";
	EXPECT(UI.RegisterView(Desc));

	std::vector<FUINode> Nodes;
	FUIBuilder           Root(Nodes);
	FUINode&             Grid = Root.AddGrid("MenuGrid", 2u, FUILayoutAnchor::Stretch());
	Grid.LayoutSpacing        = 16.0f;
	{
		FUIBuilder G(Grid.Children);
		auto AddBtn = [&](const char* Id, const char* Label)
		{
			FUINode& Btn   = G.Button(Id, Label);
			Btn.bFocusable = true;
		};
		AddBtn("TL", "TopLeft");
		AddBtn("TR", "TopRight");
		AddBtn("BL", "BotLeft");
		AddBtn("BR", "BotRight");
	}
	EXPECT(UI.UpdateViewTree("Menu", Root.TakeNodes()));

	FUILayoutContext Ctx;
	Ctx.ViewportWidth  = 640.0f;
	Ctx.ViewportHeight = 480.0f;
	EXPECT(UI.ComputeViewLayout("Menu", Ctx));

	// Initial navigation picks first focusable node
	EXPECT(UI.GetFocusedNodeId("Menu").empty());
	EXPECT(UI.NavigateFocus("Menu", EUINavDirectionType::Down));
	EXPECT(UI.GetFocusedNodeId("Menu") == "TL");
	EXPECT(UI.NavigateFocus("Menu", EUINavDirectionType::Right));
	EXPECT(UI.GetFocusedNodeId("Menu") == "TR");
	EXPECT(UI.NavigateFocus("Menu", EUINavDirectionType::Down));
	EXPECT(UI.GetFocusedNodeId("Menu") == "BR");
	EXPECT(UI.NavigateFocus("Menu", EUINavDirectionType::Left));
	EXPECT(UI.GetFocusedNodeId("Menu") == "BL");
	EXPECT(UI.NavigateFocus("Menu", EUINavDirectionType::Up));
	EXPECT(UI.GetFocusedNodeId("Menu") == "TL");

	// Confirm pushes Clicked event for focused node
	EXPECT(UI.NavigateFocus("Menu", EUINavDirectionType::Confirm));
	std::vector<FUIEvent> Events;
	EXPECT(UI.DrainEvents("Menu", Events).Complete());
	EXPECT(Events.size() == 1u && Events[0].Type == EUIEventType::Clicked && Events[0].NodeId == "TL");

	// Activatable layer push clears focus; Back/Pop restores previous focus
	EXPECT(UI.SetFocusedNodeId("Menu", "BR"));
	EXPECT(UI.GetFocusedNodeId("Menu") == "BR");
	std::vector<FUIViewInfo> Info;
	EXPECT(UI.ReadViews("", Info) == 1u && Info.size() == 1u);
	EXPECT(Info[0].FocusedNode == "BR" && Info[0].RootNodeCount == 1u);
	EXPECT(UI.PushActivatableLayer("Menu", "PauseModal"));
	EXPECT(UI.GetActivatableLayerDepth("Menu") == 1u);
	EXPECT(UI.GetFocusedNodeId("Menu").empty());
	EXPECT(UI.NavigateFocus("Menu", EUINavDirectionType::Down));
	EXPECT(UI.GetFocusedNodeId("Menu") == "TL");
	EXPECT(UI.NavigateFocus("Menu", EUINavDirectionType::Back));
	EXPECT(UI.GetActivatableLayerDepth("Menu") == 0u);
	EXPECT(UI.GetFocusedNodeId("Menu") == "BR");
	EXPECT(!UI.NavigateFocus("Menu", EUINavDirectionType::Back)); // empty stack

	EXPECT(UI.PushActivatableLayer("Menu", "ConfirmDialog"));
	std::string Popped;
	EXPECT(UI.PopActivatableLayer("Menu", Popped) && Popped == "ConfirmDialog");
	EXPECT(UI.GetFocusedNodeId("Menu") == "BR");

	EXPECT(UI.UnregisterView("Menu"));
}

void CheckPropertyBindings(FUIContext& UI)
{
	FUIViewDesc Desc;
	Desc.Id = "BoundHUD";
	EXPECT(UI.RegisterView(Desc));

	std::vector<FUINode> Nodes;
	FUIBuilder           Root(Nodes);
	FUINode&             HP = Root.ProgressBar(1.0f, "100 / 100");
	HP.Id                   = "HpBar";
	Root.ColoredText("Ready", FUIVal4{ 0.0f, 1.0f, 0.0f, 1.0f }).Id = "StatusText";
	EXPECT(UI.UpdateViewTree("BoundHUD", Root.TakeNodes()));

	EXPECT(UI.BindProperty("BoundHUD", FUIPropertyBinding{ "HpBar", "FloatValue", EUIBoundPropertyType::FloatValue }));
	EXPECT(UI.BindProperty("BoundHUD", FUIPropertyBinding{ "HpBar", "Label", EUIBoundPropertyType::Label }));
	EXPECT(UI.BindProperty("BoundHUD", FUIPropertyBinding{ "StatusText", "Vec4Value", EUIBoundPropertyType::Vec4Value }));
	EXPECT(!UI.BindProperty("BoundHUD", FUIPropertyBinding{ "HpBar", "NoSuchProp", EUIBoundPropertyType::FloatValue }));

	// Same-value update stays clean
	EXPECT(!UI.UpdateBoundValue("BoundHUD", "HpBar", "FloatValue", FUIPropertyValue::MakeFloat(1.0f)));
	// Changed values stage dirty
	EXPECT(UI.UpdateBoundValue("BoundHUD", "HpBar", "FloatValue", FUIPropertyValue::MakeFloat(0.45f)));
	EXPECT(UI.UpdateBoundValue("BoundHUD", "HpBar", "Label", FUIPropertyValue::MakeLabel("45 / 100")));
	EXPECT(UI.UpdateBoundValue("BoundHUD", "StatusText", "Vec4Value",
		FUIPropertyValue::MakeVec4(FUIVal4{ 1.0f, 0.2f, 0.2f, 1.0f })));

	FUIBindingStats Stats;
	EXPECT(UI.GetBindingStats("BoundHUD", Stats));
	EXPECT(Stats.BoundProperties == 3u && Stats.DirtyProperties == 3u);

	// Flush touches 2 distinct nodes (HpBar has 2 dirty props, counted once)
	EXPECT(UI.FlushDirtyBindings("BoundHUD") == 2u);
	EXPECT(UI.FlushDirtyBindings("BoundHUD") == 0u);
	EXPECT(UI.GetBindingStats("BoundHUD", Stats));
	EXPECT(Stats.DirtyProperties == 0u && Stats.FlushCount == 2u && Stats.NodesTouched == 2u);

	std::vector<FUIViewSnapshot> Snap;
	UI.SnapshotViewsForScope("", Snap);
	EXPECT(Snap.size() == 1u && Snap[0].Children.size() == 2u);
	EXPECT(Near(Snap[0].Children[0].FloatValue, 0.45f));
	EXPECT(Snap[0].Children[0].Label == "45 / 100");
	EXPECT(Near(Snap[0].Children[1].Vec4Value.X, 1.0f));

	EXPECT(UI.UnbindProperty("BoundHUD", "HpBar", "Label"));
	EXPECT(!UI.UnbindProperty("BoundHUD", "HpBar", "Label"));
	EXPECT(UI.UnregisterView("BoundHUD"));
}

void CheckMsdfAndTypography(FUIContext& UI)
{
	// UTF-8 round-trip, malformed rejection, grapheme cluster integrity
	std::string Encoded;
	UIAppendUtf8(Encoded, 'A');
	UIAppendUtf8(Encoded, 0x4E16u);   // 世
	UIAppendUtf8(Encoded, 0x1F600u);  // 😀
	UIAppendUtf8(Encoded, 0xD800u);   // surrogate -> replacement
	const auto C0 = UIDecodeUtf8(Encoded, 0u);
	EXPECT(C0.bValid && C0.Codepoint == 'A' && C0.ByteLength == 1u);
	const auto C1 = UIDecodeUtf8(Encoded, C0.ByteLength);
	EXPECT(C1.bValid && C1.Codepoint == 0x4E16u && C1.ByteLength == 3u);
	const auto C2 = UIDecodeUtf8(Encoded, C0.ByteLength + C1.ByteLength);
	EXPECT(C2.bValid && C2.Codepoint == 0x1F600u && C2.ByteLength == 4u);
	const auto C3 = UIDecodeUtf8(Encoded, C0.ByteLength + C1.ByteLength + C2.ByteLength);
	EXPECT(C3.bValid && C3.Codepoint == KUIFontReplacementCodepoint);

	// Combining mark stays inside one grapheme cluster: 'e' + U+0301
	const std::string Accent = "e\xCC\x81x";
	EXPECT(UIGetGraphemeClusterBytes(Accent, 0u) == 3u);

	// Default 3-level fallback chain + MSDF atlas baking & sampling
	const auto Faces = UI.GetFontFallbackFaces();
	EXPECT(Faces.size() == 3u);
	EXPECT(UIFindFaceIndex(Faces, 'M') == 0);
	EXPECT(UIFindFaceIndex(Faces, 0x4E16u) == 1);
	EXPECT(UIFindFaceIndex(Faces, 0x2192u) == 2);

	FUIFontAtlas       Atlas;
	FUIFontAtlasConfig Cfg;
	Cfg.GlyphPixelSize  = 24.0f;
	Cfg.PixelRange      = 4.0f;
	Cfg.AtlasWidthCells = 16u;
	Cfg.MaxGlyphs       = 128u;
	EXPECT(Atlas.Build(Cfg, Faces));
	EXPECT(Atlas.IsBuilt() && Atlas.GetMetrics().GlyphCount == 95u);

	const FUIGlyphMetrics* GlyphA = Atlas.FindGlyph('A');
	EXPECT(GlyphA != nullptr);
	FUIVal4 Uv{};
	EXPECT(GlyphA->GetUvRect(static_cast<float>(Atlas.GetMetrics().Width),
		static_cast<float>(Atlas.GetMetrics().Height), Uv));
	EXPECT(Uv.Z > Uv.X && Uv.W > Uv.Y);

	const FUIGlyphMetrics* GlyphCjk = Atlas.EnsureGlyph(0x4E16u);
	const FUIGlyphMetrics* GlyphSym = Atlas.EnsureGlyph(0x2192u);
	EXPECT(GlyphCjk != nullptr && GlyphCjk->FaceIndex == 1u);
	EXPECT(GlyphSym != nullptr && GlyphSym->FaceIndex == 2u);
	EXPECT(Atlas.GetMetrics().GlyphCount == 97u);

	// Analytic disc center is strictly inside (median > 0.5), corner is outside (median < 0.5)
	FUIGlyphContourSet Disc;
	EXPECT(UIBuildAnalyticShape(EUIGlyphShapeType::Disc, 32.0f, 4.0f, Disc));
	std::vector<std::uint8_t> Rgb;
	EXPECT(UIGenerateMsdfGlyph(32u, 32u, Disc, 4.0f, Rgb));
	const auto SampleCenter = [&](std::uint32_t X, std::uint32_t Y)
	{
		const std::size_t Base = (static_cast<std::size_t>(Y) * 32u + X) * 3u;
		return UIMsdfMedian3(Rgb[Base] / 255.0f, Rgb[Base + 1] / 255.0f, Rgb[Base + 2] / 255.0f);
	};
	EXPECT(SampleCenter(16u, 16u) > 0.8f);
	EXPECT(SampleCenter(0u, 0u) < 0.2f);
	EXPECT(UIMsdfCoverage(SampleCenter(16u, 16u), UIGetScreenPxRange(64.0f, 32.0f, 4.0f)) > 0.99f);
	EXPECT(UIMsdfCoverage(SampleCenter(0u, 0u), UIGetScreenPxRange(64.0f, 32.0f, 4.0f)) < 0.01f);

	// Line breaking handles ASCII words, CJK ideographs, and mandatory newlines
	const auto Broken = UIBreakTextLines(Faces, "Hello world\n\xE4\xB8\x96\xE7\x95\x8C\xE4\xBD\xA0\xE5\xA5\xBD",
		16.0f, 48.0f);
	EXPECT(Broken.Lines.size() >= 3u);
	EXPECT(Broken.Lines[0].bMandatoryBreak || Broken.Lines[1].bMandatoryBreak);
}

void CheckConcurrentSnapshots(FUIContext& UI)
{
	FUIViewDesc Desc;
	Desc.Id          = "Concurrent";
	Desc.RenderScope = "Game";
	Desc.Ownership   = EUIOwnership::CrossThread;
	EXPECT(UI.RegisterView(Desc));

	std::atomic<bool> Done{ false };
	std::atomic<bool> Failed{ false };

	std::thread Reader([&]() noexcept
	{
		try
		{
			std::vector<FUIViewSnapshot> Snap;
			do
			{
				Snap.clear();
				UI.SnapshotViewsForScope("Game", Snap);
				EXPECT(Snap.size() == 1u && Snap.front().Desc.Id == "Concurrent");
				EXPECT(Snap.front().Children.empty() || Snap.front().Children.size() == 4u);
				const auto Packet = UI.GetDrawPacket();
				EXPECT(!Packet || (Packet->Revision > 0 && !Packet->Vertices.empty()));
			} while (!Done.load(std::memory_order_acquire));
		}
		catch (...) { Failed.store(true, std::memory_order_release); }
	});

	try
	{
		FUIUpdateOptions Options;
		Options.RenderScope = "Game";
		for (int Frame = 0; Frame < 200; ++Frame)
		{
			std::vector<FUINode> Nodes;
			FUIBuilder           B(Nodes);
			B.Text("Frame " + std::to_string(Frame));
			B.Button("B1", "One");
			B.Button("B2", "Two");
			B.ProgressBar(static_cast<float>(Frame % 100) / 100.0f, "Load");
			EXPECT(UI.UpdateViewTree("Concurrent", B.TakeNodes()));
			EXPECT(UI.Update(.016f, Options));
		}
	}
	catch (...)
	{
		Done.store(true, std::memory_order_release);
		Reader.join();
		throw;
	}

	Done.store(true, std::memory_order_release);
	Reader.join();
	EXPECT(!Failed.load(std::memory_order_acquire));
	EXPECT(UI.UnregisterView("Concurrent"));
}

// Exercise the provider boundary directly. A hostile host allocator tries to
// update and destroy the active instance while the backend is freezing a page.
void CheckReentry(IUIBackend& Backend)
{
    auto* Context = Backend.CreateContext();
    EXPECT(Context);
    struct FProbe
    {
        IUIBackend& Backend;
        IUIBackendContext* Instance;
        bool Called = false;
        bool Accepted = false;
    } Probe{Backend, Context};
    static thread_local FProbe* Active = nullptr;
    FUIUpdateOptions Options;
    FUIViewDesc View;
    View.Id = "Reentry";
    std::vector<FUINode> Nodes;
    FUIBuilder(Nodes).Button("Button", "Test");
    const FUIBackendView Input{View, Nodes, nullptr};
    FUIDrawPacket Packet;
    FUIInputCapture Capture;
    std::vector<FUIEvent> Events;
    FUIBackendFrame Frame{.016f, Options, {&Input, 1}, Packet, Capture, Events, [] {
        auto& Current = *Active;
        Current.Called = true;
        FUIUpdateOptions NestedOptions;
        FUIDrawPacket NestedPacket;
        FUIInputCapture NestedCapture;
        std::vector<FUIEvent> NestedEvents;
        FUIBackendFrame Nested{.016f, NestedOptions, {}, NestedPacket, NestedCapture, NestedEvents,
            [] { return std::make_shared<FUIDrawAtlas>(); }};
        Current.Accepted |= Current.Instance->Update(Nested);
        Current.Backend.DestroyContext(Current.Instance);
        return std::make_shared<FUIDrawAtlas>();
    }};
    Active = &Probe;
    const bool Updated = Context->Update(Frame);
    Packet = {};
    const bool Again = Context->Update(Frame);
    Active = nullptr;
    Backend.DestroyContext(Context);
    EXPECT(Updated && Probe.Called && !Probe.Accepted && Again && !Packet.Atlases.empty());
}

void CheckBackendEventScope(FServiceRegistry& Registry)
{
	FUIContext UI;
	EXPECT(UI.Initialize(Registry));
	FUIViewDesc Source;
	Source.Id = "EventSource";
	Source.RenderScope.clear();
	FUIViewDesc Target;
	Target.Id = "EventTarget";
	Target.RenderScope = "EventScope";
	Target.ActivationKey = 17;
	EXPECT(UI.RegisterView(Source) && UI.RegisterView(Target));
	const std::array<std::uint64_t, 1> Keys{Target.ActivationKey};
	FUIUpdateOptions Options;
	Options.RenderScope = Target.RenderScope;
	EXPECT(UI.Update(.016f, Options, Keys));
	const auto Published = UI.GetDrawPacket();
	EXPECT(Published);

	// A successful backend call still cannot publish events to omitted views.
	EXPECT(!UI.Update(.016f, Options)); // The previously active owner left.
	EXPECT(UI.SetViewVisible(Target.Id, false));
	EXPECT(!UI.Update(.016f, Options, Keys));
	EXPECT(UI.SetViewVisible(Target.Id, true));
	Options.RenderScope = "OtherScope";
	EXPECT(!UI.Update(.016f, Options, Keys));
	EXPECT(UI.GetDrawPacket() == Published);
	std::vector<FUIEvent> Events;
	EXPECT(UI.DrainEvents(Source.Id, Events).Complete());
	EXPECT(UI.DrainEvents(Target.Id, Events).Complete());
	EXPECT(Events.size() == 2 && Events[0].NodeId == "First" && Events[1].NodeId == "Second");
	Options.RenderScope = Target.RenderScope;
	EXPECT(UI.Update(.016f, Options, Keys) && UI.GetDrawPacket()->Revision == Published->Revision + 1);
	EXPECT(UI.Shutdown());
}

void CheckPlugin(FModuleManager& Manager, FServiceRegistry& Registry, bool ExpectTestPacket)
{
	FUIContext UI;
	EXPECT(!Registry.Acquire<IUIBackend>() && !UI.Initialize(Registry) && !UI.IsInitialized());
	UI.Shutdown();
	const auto Directory = std::filesystem::current_path();
	EXPECT(Manager.InstallBatch(Plugins, Directory));

	EXPECT(UI.Initialize(Registry) && UI.IsInitialized());
	EXPECT(!UI.Initialize(Registry) && UI.IsInitialized());
	EXPECT(!GetService<IUIBackend>() && !UI.GetDrawPacket());
	CheckViewsAndEvents(UI);
	CheckRetainedLayoutAndMultiRoot(UI);
	CheckFocusAndLayers(UI);
	CheckPropertyBindings(UI);
	CheckMsdfAndTypography(UI);
	CheckConcurrentSnapshots(UI);
	EXPECT(CheckUIValidation(UI));

	// Same registry, same view key. Each context owns its state and its input cursor.
	FUIContext Other;
	EXPECT(Other.Initialize(Registry));
	FUIViewDesc Closing;
	Closing.Id          = "Pinned";
	Closing.RenderScope = "Game";
	Closing.ActivationKey = 7;
	const std::array<std::uint64_t, 1> Visible{Closing.ActivationKey};
	EXPECT(UI.RegisterView(Closing) && Other.RegisterView(Closing));
	std::vector<FUINode> Nodes;
	FUIBuilder Tree(Nodes);
	auto& Section = Tree.AddTreeNode("options", "Options", true);
	FUIBuilder Inside(Section.Children);
	auto& Box = Inside.AddVerticalBox("nested");
	FUIBuilder(Box.Children).Button("apply", "Apply");
	EXPECT(UI.UpdateViewTree(Closing.Id, Tree.TakeNodes()));
	FUIUpdateOptions Options;
	Options.RenderScope = "Game";
	EXPECT(UI.Update(.016f, Options, Visible));
	auto Packet = UI.GetDrawPacket();
	EXPECT(Packet && Packet->Revision && !Packet->Vertices.empty() && !Packet->Commands.empty());
	EXPECT(!UI.Update(0, Options) && UI.GetDrawPacket() == Packet);
	EXPECT(!Packet->Atlases.empty() && Packet->Atlases.front() && !Packet->Atlases.front()->RGBA.empty());
	EXPECT(UI.GetInputCapture().LastInputFrame == 0);
	auto Atlas = Packet->Atlases.front();
	const auto Pixels = Atlas->RGBA;
	const auto Revision = Packet->Revision;
	const auto VertexCount = Packet->Vertices.size();
	std::weak_ptr<const FUIDrawPacket> WeakPacket = Packet;
	std::weak_ptr<const FUIDrawAtlas> WeakAtlas = Atlas;
	if (ExpectTestPacket)
	{
		CheckBackendEventScope(Registry);
		// This flag verifies the test build's configured provider. It never selects one.
		EXPECT(Atlas->Width == 1 && Atlas->Height == 1 && Pixels.size() == 4);
		EXPECT(Pixels[0] == std::byte{0x41} && Pixels[1] == std::byte{0x57} && Pixels[2] == std::byte{0x73});
		EXPECT(Packet->Commands.size() == 1 && Packet->Indices.size() == 3 && VertexCount == 3);
		auto Rejected = Options;
		Rejected.RenderScope = "FailUpdate";
		EXPECT(!UI.Update(.016f, Rejected) && UI.GetDrawPacket() == Packet);
		EXPECT(!UI.GetInputCapture().Mouse && UI.GetInputCapture().LastInputFrame == 0);
		std::vector<FUIViewInfo> Active;
		EXPECT(UI.ReadViews("Game", Active) == 1 && Active.size() == 1 && Active.front().Id == Closing.Id);
		std::vector<FUIEvent> Events;
		EXPECT(UI.DrainEvents("Pinned", Events).Complete());
		EXPECT(Events.empty());
	}
	EXPECT(Other.Update(.016f, Options));
	EXPECT(Other.GetDrawPacket() && Other.GetDrawPacket()->Commands.empty());
	std::vector<FUIViewInfo> Inactive;
	EXPECT(Other.ReadViews("Game", Inactive) == 1 && Inactive.empty());
	EXPECT(Other.GetDrawPacket() != Packet && UI.GetDrawPacket() == Packet);
	FUIEvent PendingEv;
	PendingEv.Type   = EUIEventType::Clicked;
	PendingEv.ViewId = "Pinned";
	PendingEv.NodeId = "Ok";
	EXPECT(UI.PushEvent(PendingEv));
	std::vector<FUIEvent> Drained;
	EXPECT(Other.DrainEvents("Pinned", Drained).Complete());
	EXPECT(Drained.empty());

    bool WrongThreadAccepted = false;
    std::thread WrongDriver([&] { WrongThreadAccepted = UI.Shutdown() || UI.Update(.016f); });
    WrongDriver.join();
    EXPECT(!WrongThreadAccepted && UI.IsInitialized() && UI.GetDrawPacket() == Packet);

    auto Factory = Registry.Acquire<IUIBackend>();
	EXPECT(Factory && !Factory->IsStopping());
	CheckReentry(*Factory);
	EXPECT(Manager.BeginUninstall("UI").IsPending());
	EXPECT(!Registry.Acquire<IUIBackend>() && Factory->IsStopping());
	if (auto* Late = Factory->CreateContext())
	{
		Factory->DestroyContext(Late);
		throw std::runtime_error("Backend accepted a new context during stop");
	}
	Factory.Reset();

	// Both contexts still pin the module. Reads and event drains stay valid.
	EXPECT(!UI.RegisterView(FUIViewDesc{ "AfterStop", "X" }));
	EXPECT(!UI.SetViewVisible("Pinned", false));
	EXPECT(!UI.Update(.016f, Options) && UI.GetDrawPacket() == Packet);
	EXPECT(UI.GetViewCount() == 1u);
	std::vector<FUIViewSnapshot> Snap;
	UI.SnapshotViewsForScope("Game", Snap);
	EXPECT(Snap.size() == 1u && Snap[0].Desc.Id == "Pinned" && Snap[0].Children.size() == 1u);
	EXPECT(Snap[0].Children[0].Children.size() == 1u && Snap[0].Children[0].Children[0].Children.size() == 1u);
	EXPECT(!UI.PushEvent(PendingEv));
	EXPECT(UI.DrainEvents("Pinned", Drained).Complete());
	EXPECT(Drained.size() == 1u && Drained[0].NodeId == "Ok");

	UI.Shutdown();
	UI.Shutdown();
	EXPECT(!UI.IsInitialized() && Manager.Poll().IsPending());
	EXPECT(!Other.Update(.016f, Options));
	Other.Shutdown();
	EXPECT(Manager.Wait() && Registry.Count() == 0u && Manager.InstalledCount() == 0u);

	// Dropping both strong and weak owners must run only host code after unload.
	EXPECT(WeakPacket.lock() == Packet && Packet->Revision == Revision && Packet->Vertices.size() == VertexCount);
	EXPECT(WeakAtlas.lock() == Atlas && Packet->Atlases.front() == Atlas && Atlas->RGBA == Pixels);
	Packet.reset();
	EXPECT(WeakPacket.expired() && Atlas->RGBA == Pixels);
	WeakPacket.reset();
	Atlas.reset();
	EXPECT(WeakAtlas.expired());
	WeakAtlas.reset();

	// Reuse the same host object following a complete uninstall and reinstall.
	EXPECT(!UI.Initialize(Registry));
	EXPECT(Manager.InstallBatch(Plugins, Directory));
	EXPECT(UI.Initialize(Registry) && UI.GetViewCount() == 0u);
	EXPECT(!UI.GetDrawPacket() && UI.Update(.016f));
	EXPECT(UI.GetDrawPacket() && UI.GetDrawPacket()->Commands.empty());
	UI.Shutdown();
	EXPECT(Manager.UninstallAll() && Registry.Count() == 0u);
}

} // namespace

int main(int argc, char** argv)
{
	FServiceRegistry Registry;
	FModuleManager   Manager(Registry);
	bool             Passed = false;
	try
	{
		CheckPlugin(Manager, Registry, argc > 1 && std::string_view(argv[1]) == "--expect-test-packet");
		Passed = true;
	}
	catch (const std::exception& Error)
	{
		std::fprintf(stderr, "UI: %s\n", Error.what());
	}
	catch (...)
	{
		std::fprintf(stderr, "Unexpected error testing UI\n");
	}
	if (Manager.GetOperationStatus() == EModuleOperationStatus::Pending && !Manager.Wait())
	{
		Passed = false;
	}
	if (Manager.GetOperationStatus() == EModuleOperationStatus::Blocked || !Manager.UninstallAll())
	{
		std::fprintf(stderr, "Unable to safely unload UI\n");
		std::_Exit(EXIT_FAILURE);
	}
	return Registry.Count() == 0u && Passed ? 0 : 1;
}
