#pragma once
#include <Input/IInputFrames.h>
#include <UI/IUIBackend.h>
#include <imgui.h>

#include <atomic>
#include <optional>
#include <thread>
#include <unordered_map>

namespace Maho::UIPrivate
{
class FBackend;

// One module can serve multiple contexts on its driver thread. Native editors
// are exclusive per window and their session tags must not alias across worlds.
struct FBackendState
{
	FServiceRegistry* Services = nullptr;
	std::thread::id Driver;
	std::atomic<bool> Stopping{false};
	std::uint64_t NextSession = 0;
	std::unordered_map<HAL::FWindowId, FBackend*> Editors;

	bool OnDriver() const noexcept { return Driver == std::this_thread::get_id(); }
};

class FBackend final : public IUIBackendContext
{
public:
	explicit FBackend(FBackendState& State) : Owner(State) {}
	~FBackend() override;
	FBackend(const FBackend&) = delete;
	FBackend& operator=(const FBackend&) = delete;
	bool SetFont(std::span<const std::byte> Bytes) noexcept override;
	bool Update(FUIBackendFrame& Frame) noexcept override;
	bool IsUpdating() const noexcept { return Updating; }

private:
	bool Begin(FUIBackendFrame& Frame);
	struct FEdit
	{
		FUINode& Node;
		std::size_t Event;
		std::string Text;
	};
	void Draw(const FUIBackendView& View, std::vector<FUIEvent>& Events, std::vector<FEdit>& Edits);
	void CloseEditor() noexcept;
	void Discard() noexcept;
	void ReadInput(FServiceRegistry& Services);
	void Feed(const HAL::FWindowEvent& Event);
	void Cancel(bool All);
	void EndSession();
	void RememberCommit();
	void ShowComposition();
	void FinishInput();
	void InputText(const FUINode& Node, const char* Label, FUIEvent& Event);
	void Visit(std::vector<FUINode>& Nodes, const FUILayoutDocument* Layout,
		std::size_t& Index, ImVec2 Origin, std::string_view ViewId, bool Positioned, std::vector<FUIEvent>& Events, std::vector<FEdit>& Edits);
	bool Freeze(ImDrawData& Data, FUIBackendFrame& Frame);
	FBackendState& Owner;
	FUIInputCapture Capture;
	ImGuiContext* Context = nullptr;
	std::vector<std::byte> Font;
	std::unordered_map<const ImTextureData*, std::shared_ptr<const FUIDrawAtlas>> Atlases;
	std::uint64_t AtlasVersion = 0;
	bool Updating = false, HasVisibleView = false, Valid = true;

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
