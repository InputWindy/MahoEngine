// Dear ImGui is entirely private to the default UI implementation.
#include "ImGuiBackend.h"

#include <algorithm>
#include <cmath>
#include <limits>

thread_local ImGuiContext* MahoCurrentUI = nullptr;

namespace Maho::UIPrivate
{
FBackend::~FBackend() { Discard(); }

void FBackend::Discard() noexcept
{
	if (Context)
	{
		auto* Previous = ImGui::GetCurrentContext();
		ImGui::SetCurrentContext(Context);
		Cancel(true);
		for (auto* Texture : ImGui::GetPlatformIO().Textures)
			Texture->SetTexID(ImTextureID_Invalid);
		ImGui::DestroyContext(Context);
		if (Previous != Context) ImGui::SetCurrentContext(Previous);
		Context = nullptr;
	}
	Atlases.clear();
	Packet.reset();
}

bool FBackend::SetFont(std::span<const std::byte> Bytes)
{
	if (Context || !Font.empty() || Bytes.size() <= 100 || Bytes.size() > std::size_t(INT_MAX)) return false;
	// Trusted project assets only. Reject an obvious format mix-up before invoking the loader.
	const std::string_view Tag(reinterpret_cast<const char*>(Bytes.data()), 4);
	if (Tag != std::string_view("\0\1\0\0", 4) && Tag != "true" && Tag != "OTTO" && Tag != "ttcf") return false;
	Font.assign(Bytes.begin(), Bytes.end());
	return true;
}

bool FBackend::Begin(FServiceRegistry& Services, float Delta, const FUIUpdateOptions& Options)
{
	if (!Context)
	{
		IMGUI_CHECKVERSION();
		Context = ImGui::CreateContext();
		ImGui::SetCurrentContext(Context);
		auto& IO = ImGui::GetIO();
		IO.IniFilename = IO.LogFilename = nullptr;
		IO.ConfigNavCaptureKeyboard = false;
		IO.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
		IO.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasVtxOffset;
		IO.BackendPlatformName = "Maho.Input";
		IO.BackendRendererName = "Maho.UI.Packet";
		IO.Fonts->TexDesiredFormat = ImTextureFormat_RGBA32;
		if (!Font.empty())
		{
			ImFontConfig Config;
			Config.FontDataOwnedByAtlas = false;
			if (!IO.Fonts->AddFontFromMemoryTTF(Font.data(), static_cast<int>(Font.size()), Options.FontSize, &Config))
			{
				Discard();
				return false;
			}
		}
	}
	ImGui::SetCurrentContext(Context);
	Events.clear();
	Valid = true;
	Packet = std::make_shared<FUIDrawPacket>();
	auto& IO = ImGui::GetIO();
	ReadInput(Services);
	IO.DeltaTime = Delta;
	const bool HasWindow = Cursor != 0 && Metrics.Width > 0 && Metrics.Height > 0;
	Packet->Width = HasWindow ? static_cast<float>(Metrics.Width) : Options.Width;
	Packet->Height = HasWindow ? static_cast<float>(Metrics.Height) : Options.Height;
	IO.DisplaySize = { Packet->Width, Packet->Height };
	IO.DisplayFramebufferScale = {
		HasWindow && Metrics.PixelWidth > 0 ? Metrics.PixelWidth / Packet->Width : 1.f,
		HasWindow && Metrics.PixelHeight > 0 ? Metrics.PixelHeight / Packet->Height : 1.f };
	if (Options.Theme == EUIThemeType::MahoEditorDark) ImGui::StyleColorsDark();
	else ImGui::StyleColorsClassic();
	ImGui::GetStyle().FontSizeBase = Options.FontSize;
	ImGui::NewFrame();
	return true;
}

void FBackend::Draw(const FUIViewDesc& View, std::vector<FUINode>& Nodes, const FUILayoutDocument* Layout)
{
	ImGui::SetNextWindowPos({View.DefaultPosX, View.DefaultPosY});
	ImGui::SetNextWindowSize({View.DefaultWidth, View.DefaultHeight});
	if (View.bNoPadding) ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0,0});
	auto Flags = ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize;
	if (View.bOverlay)
	{
		Flags |= ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoBringToFrontOnFocus;
		ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
	}
	bool Open = true;
	const auto Title = View.Title + "###" + View.Id;
	if (ImGui::Begin(Title.c_str(), View.bClosable ? &Open : nullptr, Flags))
	{
		++Packet->Views;
		std::size_t Index = 0;
		Visit(Nodes, Layout, Index, ImGui::GetCursorScreenPos(), View.Id, false);
	}
	ImGui::End();
	if (!Open)
	{
		FUIEvent Event;
		Event.Type = EUIEventType::WindowClosed;
		Event.ViewId = View.Id;
		Events.push_back(std::move(Event));
	}
	if (View.bOverlay) ImGui::PopStyleVar();
	if (View.bNoPadding) ImGui::PopStyleVar();
}

void FBackend::Visit(std::vector<FUINode>& Nodes, const FUILayoutDocument* Layout, std::size_t& Index,
	ImVec2 Origin, std::string_view ViewId, bool Positioned)
{
	using W = EUIWidgetType;
	int Child = 0;
	for (auto& N : Nodes)
	{
		const auto* R = Layout && Index < Layout->Records.size() ? &Layout->Records[Index] : nullptr;
		++Index;
		++Child;
		++Packet->Widgets;
		const bool Container = UIIsLayoutContainer(N.Type);
		if (N.Id.empty()) ImGui::PushID(Child);
		else ImGui::PushID(N.Id.c_str());
		float Width = N.Width, Height = N.Height;
		if ((Positioned || Container) && R)
		{
			const auto& Rect = R->Rect;
			ImGui::SetCursorScreenPos({Origin.x + Rect.X, Origin.y + Rect.Y});
			Width = Rect.Width;
			Height = Rect.Height;
		}
		if (Container && R)
		{
			const auto& Rect = R->ContentRect;
			ImGui::PushClipRect({Origin.x + Rect.X, Origin.y + Rect.Y},
				{Origin.x + Rect.GetRight(), Origin.y + Rect.GetBottom()}, true);
			Visit(N.Children, Layout, Index, Origin, ViewId, true);
			ImGui::PopClipRect();
			ImGui::SetCursorScreenPos({Origin.x + R->Rect.X, Origin.y + R->Rect.Y});
			ImGui::Dummy({Width, Height});
			ImGui::PopID();
			continue;
		}

		const auto& Color = N.Vec4Value;
		const ImVec4 Tint{Color.X, Color.Y, Color.Z, Color.W};
		FUIEvent Event;
		const char* Label = N.Label.empty() ? "##value" : N.Label.c_str();
		if (Width > 0 && (N.Type == W::InputText || N.Type == W::SliderFloat || N.Type == W::DragFloat ||
			N.Type == W::DragFloat3 || N.Type == W::ColorEdit4)) ImGui::SetNextItemWidth(Width);
		switch (N.Type)
		{
		case W::Text:
			if (N.bHasColorTint) ImGui::PushStyleColor(ImGuiCol_Text, Tint);
			ImGui::TextUnformatted(N.Label.data(), N.Label.data() + N.Label.size());
			if (N.bHasColorTint) ImGui::PopStyleColor();
			break;
		case W::Button:
			if (ImGui::Button(Label, {Width, Height})) Event.Type = EUIEventType::Clicked;
			break;
		case W::Selectable:
			if (ImGui::Selectable(Label, N.bSelected, 0, {Width, Height})) Event.Type = EUIEventType::Selected;
			break;
		case W::Checkbox:
			if (ImGui::Checkbox(Label, &N.BoolValue))
			{
				Event.Type = EUIEventType::BoolChanged;
				Event.BoolValue = N.BoolValue;
			}
			break;
		case W::SliderFloat:
		case W::DragFloat:
			if (N.Type == W::SliderFloat ? ImGui::SliderFloat(Label, &N.FloatValue, N.MinValue, N.MaxValue)
				: ImGui::DragFloat(Label, &N.FloatValue, N.Speed, N.MinValue, N.MaxValue))
			{
				Event.Type = EUIEventType::FloatChanged;
				Event.FloatValue = N.FloatValue;
			}
			break;
		case W::DragFloat3:
		{
			float V[]{N.Vec3Value.X, N.Vec3Value.Y, N.Vec3Value.Z};
			if (ImGui::DragFloat3(Label, V, N.Speed))
			{
				Event.Type = EUIEventType::Vec3Changed;
				Event.Vec3Value = N.Vec3Value = {V[0], V[1], V[2]};
			}
			break;
		}
		case W::ColorEdit4:
		{
			float V[]{Color.X, Color.Y, Color.Z, Color.W};
			if (ImGui::ColorEdit4(Label, V))
			{
				Event.Type = EUIEventType::ColorChanged;
				Event.Vec4Value = N.Vec4Value = {V[0], V[1], V[2], V[3]};
			}
			break;
		}
		case W::InputText:
			InputText(N, Label, Event);
			break;
		case W::Image:
		{
			if (!Positioned && N.bFillAvailable)
			{
				const auto Size = ImGui::GetContentRegionAvail();
				Width = Size.x;
				Height = Size.y;
			}
			const ImTextureID Id = (ImTextureID(N.Texture.Generation) << 32) | N.Texture.Index;
			if (Width > 0 && Height > 0)
				ImGui::ImageWithBg(ImTextureRef(Id), {Width, Height}, {0,0}, {1,1}, {},
					N.bHasColorTint ? Tint : ImVec4{1,1,1,1});
			else ImGui::Dummy({0,0});
			break;
		}
		case W::Separator: ImGui::Separator(); break;
		case W::SameLine: ImGui::SameLine(); break;
		case W::Spacing: ImGui::Spacing(); break;
		case W::ProgressBar:
			ImGui::ProgressBar(N.FloatValue, {Width > 0 ? Width : -1.f, Height}, N.Label.empty() ? nullptr : Label);
			break;
		case W::TreeNode:
		case W::CollapsingHeader:
		{
			ImGui::SetNextItemOpen(N.bDefaultOpen, ImGuiCond_Once);
			const bool Tree = N.Type == W::TreeNode;
			if (Tree ? ImGui::TreeNodeEx(Label) : ImGui::CollapsingHeader(Label))
			{
				Visit(N.Children, Layout, Index, Origin, ViewId, false);
				if (Tree) ImGui::TreePop();
			}
			else if (R)
				while (Index < Layout->Records.size() && Layout->Records[Index].Depth > R->Depth) ++Index;
			break;
		}
		default:
			Valid = false;
			break;
		}
		if (Event.Type != EUIEventType::None)
		{
			Event.ViewId = ViewId;
			Event.NodeId = N.Id;
			Event.PosX = ImGui::GetIO().MousePos.x;
			Event.PosY = ImGui::GetIO().MousePos.y;
			Event.bHovered = ImGui::IsItemHovered();
			Events.push_back(std::move(Event));
		}
		ImGui::PopID();
	}
}

bool FBackend::Freeze(ImDrawData& Data)
{
	// A page can be referenced by older packets even after ImGui retires the CPU texture.
	// Reuse immutable pages on unchanged ticks and copy only changed pages.
	if (Data.Textures)
	{
		for (auto* Tex : *Data.Textures)
		{
			if (Tex->Status == ImTextureStatus_WantDestroy)
			{
				Atlases.erase(Tex);
				Tex->SetTexID(ImTextureID_Invalid);
				Tex->SetStatus(ImTextureStatus_Destroyed);
				continue;
			}
			if (Tex->Status != ImTextureStatus_WantCreate && Tex->Status != ImTextureStatus_WantUpdates) continue;
			if (!Tex->Pixels || Tex->Format != ImTextureFormat_RGBA32 || Tex->Width <= 0 || Tex->Height <= 0) return false;
			auto Atlas = std::make_shared<FUIDrawAtlas>();
			Atlas->Revision = ++AtlasVersion;
			Atlas->Width = Tex->Width;
			Atlas->Height = Tex->Height;
			const auto* Bytes = reinterpret_cast<const std::byte*>(Tex->Pixels);
			Atlas->RGBA.assign(Bytes, Bytes + std::size_t(Tex->Width) * Tex->Height * 4);
			Atlases[Tex] = std::move(Atlas);
			Tex->SetTexID(AtlasVersion);
			Tex->SetStatus(ImTextureStatus_OK);
		}
	}
	Packet->Vertices.reserve(Data.TotalVtxCount);
	Packet->Indices.reserve(Data.TotalIdxCount);
	for (const auto* List : Data.CmdLists)
	{
		const std::uint32_t Base = static_cast<std::uint32_t>(Packet->Vertices.size());
		for (const auto& V : List->VtxBuffer)
			Packet->Vertices.push_back({V.pos.x - Data.DisplayPos.x, V.pos.y - Data.DisplayPos.y, V.uv.x, V.uv.y, V.col});
		for (const auto& Source : List->CmdBuffer)
		{
			if (Source.UserCallback) return false;
			if (!Source.ElemCount) continue;
			FUIDrawCommand Cmd;
			Cmd.Left   = Source.ClipRect.x - Data.DisplayPos.x;
			Cmd.Top    = Source.ClipRect.y - Data.DisplayPos.y;
			Cmd.Right  = Source.ClipRect.z - Data.DisplayPos.x;
			Cmd.Bottom = Source.ClipRect.w - Data.DisplayPos.y;
			if (const auto* Texture = Source.TexRef._TexData)
			{
				const auto It = Atlases.find(Texture);
				if (It == Atlases.end()) return false;
				auto& Pages = Packet->Atlases;
				const auto Page = std::find(Pages.begin(), Pages.end(), It->second);
				Cmd.AtlasIndex = static_cast<std::uint32_t>(Page - Pages.begin());
				if (Page == Pages.end()) Pages.push_back(It->second);
			}
			else
			{
				const auto Id = Source.GetTexID();
				Cmd.Image = {static_cast<std::uint32_t>(Id), static_cast<std::uint32_t>(Id >> 32)};
				if (!Cmd.Image.IsValid()) return false;
			}
			Cmd.FirstIndex = static_cast<std::uint32_t>(Packet->Indices.size());
			Cmd.IndexCount = Source.ElemCount;
			const auto* Indices = List->IdxBuffer.Data + Source.IdxOffset;
			for (unsigned I = 0; I < Source.ElemCount; ++I)
				Packet->Indices.push_back(Base + Source.VtxOffset + Indices[I]);
			Packet->Commands.push_back(Cmd);
		}
	}
	return true;
}

std::shared_ptr<const FUIDrawPacket> FBackend::Finish(FServiceRegistry& Services)
{
	ShowComposition();
	ImGui::Render();
	FinishInput(Services);
	if (!Valid || !Freeze(*ImGui::GetDrawData())) return {};
	Packet->Revision = ++Version;
	return std::move(Packet);
}
} // namespace Maho::UIPrivate
