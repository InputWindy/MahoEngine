#pragma once
#include <Input/IInputFrames.h>
#include <UI/IUI.h>
#include <imgui.h>

#include <optional>
#include <unordered_map>

namespace Maho::UIPrivate
{
// One backend per UI service, only touched by its startup thread.
class FBackend final
{
public:
	FBackend() = default;
	~FBackend();
	FBackend(const FBackend&) = delete;
	FBackend& operator=(const FBackend&) = delete;
	bool SetFont(std::span<const std::byte> Bytes);
	bool Begin(FServiceRegistry& Services, float Delta, const FUIUpdateOptions& Options);
	void Draw(const FUIViewDesc& View, std::vector<FUINode>& Nodes, const FUILayoutDocument* Layout);
	std::shared_ptr<const FUIDrawPacket> Finish(FServiceRegistry& Services);
	void CloseEditor(FServiceRegistry& Services) noexcept;
	void Discard() noexcept;

	FUIInputCapture Capture;
	std::vector<FUIEvent> Events;
private:
	void ReadInput(FServiceRegistry& Services);
	void Feed(const HAL::FWindowEvent& Event);
	void Cancel(bool All);
	void EndSession();
	void RememberCommit();
	void ShowComposition();
	void FinishInput(FServiceRegistry& Services);
	void InputText(FUINode& Node, const char* Label, FUIEvent& Event);
	void Visit(std::vector<FUINode>& Nodes, const FUILayoutDocument* Layout,
		std::size_t& Index, ImVec2 Origin, std::string_view ViewId, bool Positioned);
	bool Freeze(ImDrawData& Data);
	ImGuiContext* Context = nullptr;
	std::vector<std::byte> Font;
	std::shared_ptr<FUIDrawPacket> Packet;
	std::unordered_map<const ImTextureData*, std::shared_ptr<const FUIDrawAtlas>> Atlases;
	std::uint64_t Version = 0, AtlasVersion = 0, NextSession = 0;
	bool Valid = true;

	HAL::FWindowId Window = 0;
	HAL::FWindowMetrics Metrics{};
	bool Locked = false, Focused = true;
	std::optional<std::uint64_t> Contact;
	std::bitset<256> Held, Pressed, CapturedKeys;
	std::bitset<5> Buttons, ButtonDowns, CapturedButtons;
	std::uint64_t Cursor = 0;

	ImGuiID Editing = 0;
	bool EditorVisible = false, Submit = false;
	HAL::FTextInputState Editor;
	std::optional<HAL::FTextInputState> Replacement;
	ImGuiID CommittedId = 0;
	std::u16string CommittedText;
	std::u16string Composition;
	std::optional<HAL::FTextInputState> Published;
	HAL::FWindowId PublishedWindow = 0;
};
}
