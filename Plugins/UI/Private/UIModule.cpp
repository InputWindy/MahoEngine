// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <UI/IUI.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{

inline constexpr std::size_t KMaxQueuedEventsPerView = 4096u;

// Optional service: acquire only for this line and never let logging fail UI or escape Shutdown.
void LogMessage(Maho::FServiceRegistry& Services, Maho::ELogLevel Level, std::string_view Message) noexcept
{
#if MAHO_WITH_LOGGING
	try
	{
		if (auto Log = Services.Acquire<Maho::ILog>())
		{
			Log->LogRaw(Level, "UI", Message);
		}
	}
	catch (...) {}
#else
	(void)Services;
	(void)Level;
	(void)Message;
#endif
}

struct FBindingEntry
{
	Maho::FUIPropertyBinding Binding;
	Maho::FUIPropertyValue   Staged;
	Maho::FUIPropertyValue   Applied;
	bool                     bDirty = false;
};

struct FLayerEntry
{
	std::string LayerId;
	std::string FocusWhenPushed;
};

struct FViewEntry
{
	Maho::FUIViewDesc                    Desc;
	std::vector<Maho::FUINode>           Children;
	Maho::FUIInvalidationCache           LayoutCache;
	Maho::FUILayoutContext               LayoutContext;
	std::vector<Maho::FUIFontFaceDesc>   LayoutFaces;
	Maho::FUIFocusRouter                 Router;
	std::vector<FLayerEntry>             Layers;
	std::map<std::string, FBindingEntry> Bindings;
	std::uint64_t                        FlushCount   = 0u;
	std::uint64_t                        NodesTouched = 0u;
};

[[nodiscard]] std::string MakeBindingKey(std::string_view NodeId, std::string_view PropertyName)
{
	std::string Key;
	Key.reserve(NodeId.size() + PropertyName.size() + 1u);
	Key.append(NodeId);
	Key.push_back('\x1F');
	Key.append(PropertyName);
	return Key;
}

[[nodiscard]] bool ArePropertyValuesEqual(const Maho::FUIPropertyValue& Left,
	const Maho::FUIPropertyValue& Right) noexcept
{
	if (Left.Type != Right.Type)
	{
		return false;
	}
	switch (Left.Type)
	{
	case Maho::EUIBoundPropertyType::Label:
	case Maho::EUIBoundPropertyType::TextValue:
		return Left.StringValue == Right.StringValue;
	case Maho::EUIBoundPropertyType::FloatValue:
		return Left.FloatValue == Right.FloatValue;
	case Maho::EUIBoundPropertyType::BoolValue:
		return Left.BoolValue == Right.BoolValue;
	case Maho::EUIBoundPropertyType::Vec3Value:
		return Left.Vec3Value == Right.Vec3Value;
	case Maho::EUIBoundPropertyType::Vec4Value:
		return Left.Vec4Value == Right.Vec4Value;
	default:
		return false;
	}
}

class FUIModule final : public Maho::IModule, public Maho::IUIService
{
public:
	bool Startup(Maho::FModuleContext& Context) override;
	void RequestStop(Maho::FModuleContext& Context) noexcept override;
	void Shutdown(Maho::FModuleContext& Context) noexcept override;

	bool RegisterView(const Maho::FUIViewDesc& Desc) override;
	bool UnregisterView(std::string_view ViewId) override;
	bool SetViewVisible(std::string_view ViewId, bool bVisible) override;
	bool UpdateViewTree(std::string_view ViewId, std::vector<Maho::FUINode> Children) override;

	void PushEvent(Maho::FUIEvent Event) override;
	void DrainEvents(std::string_view ViewId, std::vector<Maho::FUIEvent>& OutEvents) override;

	void SnapshotViewsForScope(std::string_view RenderScope,
		std::vector<Maho::FUIViewSnapshot>& OutViews) const override;

	[[nodiscard]] std::size_t GetViewCount() const noexcept override;

	bool ComputeViewLayout(std::string_view ViewId, const Maho::FUILayoutContext& Context) override;
	[[nodiscard]] bool CopyViewLayout(std::string_view ViewId,
		Maho::FUILayoutDocument& OutLayout) const override;
	[[nodiscard]] bool GetViewLayoutStats(std::string_view ViewId,
		Maho::FUIInvalidationCacheStats& OutStats) const override;
	bool InvalidateViewLayout(std::string_view ViewId) override;

	bool PushActivatableLayer(std::string_view ViewId, std::string_view LayerId) override;
	bool PopActivatableLayer(std::string_view ViewId, std::string& OutLayerId) override;
	[[nodiscard]] std::size_t GetActivatableLayerDepth(std::string_view ViewId) const override;
	bool NavigateFocus(std::string_view ViewId, Maho::EUINavDirectionType Direction) override;
	[[nodiscard]] std::string GetFocusedNodeId(std::string_view ViewId) const override;
	bool SetFocusedNodeId(std::string_view ViewId, std::string_view NodeId) override;

	bool BindProperty(std::string_view ViewId, const Maho::FUIPropertyBinding& Binding) override;
	bool UnbindProperty(std::string_view ViewId, std::string_view NodeId,
		std::string_view PropertyName) override;
	bool UpdateBoundValue(std::string_view ViewId, std::string_view NodeId,
		std::string_view PropertyName, const Maho::FUIPropertyValue& Value) override;
	std::size_t FlushDirtyBindings(std::string_view ViewId) override;
	[[nodiscard]] bool GetBindingStats(std::string_view ViewId,
		Maho::FUIBindingStats& OutStats) const override;

	void SetFontFallbackFaces(const std::vector<Maho::FUIFontFaceDesc>& Faces) override;
	[[nodiscard]] std::vector<Maho::FUIFontFaceDesc> GetFontFallbackFaces() const override;

private:
	[[nodiscard]] bool IsStopping() const noexcept
	{
		return Stopping.load(std::memory_order_acquire);
	}

	[[nodiscard]] static bool IsScopeCompatible(std::string_view ViewScope,
		std::string_view RenderScope) noexcept;

	void PushEventLocked(Maho::FUIEvent&& Event);
	[[nodiscard]] bool EnsureLayoutLocked(FViewEntry& Entry);
	static void RebuildRouterLocked(FViewEntry& Entry);

	std::atomic<bool>                                           Stopping{ false };
	mutable std::shared_mutex                                   Mutex;
	std::unordered_map<std::string, FViewEntry>                 Views;
	std::unordered_map<std::string, std::deque<Maho::FUIEvent>> Queues;
	std::vector<Maho::FUIFontFaceDesc>                          FontFaces;
};

bool FUIModule::Startup(Maho::FModuleContext& Context)
{
	{
		const std::unique_lock Lock(Mutex);
		Stopping.store(false, std::memory_order_release);
		FontFaces = Maho::UIMakeDefaultFontFallbackChain();
	}

	if (!Context.Services.Register<Maho::IUIService>(this))
	{
		LogMessage(Context.Services, Maho::ELogLevel::Error,
			"IUIService registration rejected by service registry");
		return false;
	}

	LogMessage(Context.Services, Maho::ELogLevel::Info,
		"declarative UI registry installed (renderer backend detached)");
	return true;
}

void FUIModule::RequestStop(Maho::FModuleContext&) noexcept
{
	Stopping.store(true, std::memory_order_release);
}

void FUIModule::Shutdown(Maho::FModuleContext& Context) noexcept
{
	try
	{
		Stopping.store(true, std::memory_order_release);
		(void)Context.Services.Unregister<Maho::IUIService>(this);
		{
			const std::unique_lock Lock(Mutex);
			Views.clear();
			Queues.clear();
			FontFaces.clear();
		}
		LogMessage(Context.Services, Maho::ELogLevel::Info, "declarative UI registry shut down");
	}
	catch (...) {}
}

bool FUIModule::RegisterView(const Maho::FUIViewDesc& Desc)
{
	if (IsStopping() || Desc.Id.empty())
	{
		return false;
	}

	const std::unique_lock Lock(Mutex);
	if (IsStopping())
	{
		return false;
	}
	const auto [It, bInserted] = Views.try_emplace(Desc.Id);
	if (!bInserted)
	{
		return false;
	}

	It->second.Desc                    = Desc;
	It->second.Desc.Id                 = It->first;
	It->second.LayoutContext.FontFaces = nullptr;
	return true;
}

bool FUIModule::UnregisterView(std::string_view ViewId)
{
	if (IsStopping())
	{
		return false;
	}

	const std::string      Key(ViewId);
	const std::unique_lock Lock(Mutex);
	if (IsStopping())
	{
		return false;
	}
	Queues.erase(Key);
	return Views.erase(Key) != 0u;
}

bool FUIModule::SetViewVisible(std::string_view ViewId, bool bVisible)
{
	if (IsStopping())
	{
		return false;
	}

	const std::unique_lock Lock(Mutex);
	if (IsStopping())
	{
		return false;
	}
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return false;
	}
	It->second.Desc.bVisible = bVisible;
	return true;
}

bool FUIModule::UpdateViewTree(std::string_view ViewId, std::vector<Maho::FUINode> Children)
{
	if (IsStopping())
	{
		return false;
	}

	const std::unique_lock Lock(Mutex);
	if (IsStopping())
	{
		return false;
	}
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return false;
	}
	It->second.Children = std::move(Children);
	It->second.LayoutCache.Invalidate();
	It->second.Router.Reset();
	return true;
}

void FUIModule::PushEvent(Maho::FUIEvent Event)
{
	if (IsStopping() || Event.ViewId.empty())
	{
		return;
	}

	const std::unique_lock Lock(Mutex);
	if (IsStopping())
	{
		return;
	}
	PushEventLocked(std::move(Event));
}

void FUIModule::PushEventLocked(Maho::FUIEvent&& Event)
{
	std::deque<Maho::FUIEvent>& Queue = Queues[Event.ViewId];
	if (Queue.size() >= KMaxQueuedEventsPerView)
	{
		Queue.pop_front();
	}
	Queue.push_back(std::move(Event));
}

void FUIModule::DrainEvents(std::string_view ViewId, std::vector<Maho::FUIEvent>& OutEvents)
{
	const std::unique_lock Lock(Mutex);
	const auto             It = Queues.find(std::string(ViewId));
	if (It == Queues.end())
	{
		return;
	}

	OutEvents.reserve(OutEvents.size() + It->second.size());
	for (Maho::FUIEvent& Event : It->second)
	{
		OutEvents.push_back(std::move(Event));
	}

	Queues.erase(It);
}

void FUIModule::SnapshotViewsForScope(std::string_view RenderScope,
	std::vector<Maho::FUIViewSnapshot>& OutViews) const
{
	const std::shared_lock Lock(Mutex);

	for (const auto& [Id, Entry] : Views)
	{
		(void)Id;
		if (!Entry.Desc.bVisible)
		{
			continue;
		}
		if (!IsScopeCompatible(Entry.Desc.RenderScope, RenderScope))
		{
			continue;
		}

		Maho::FUIViewSnapshot Snapshot;
		Snapshot.Desc     = Entry.Desc;
		Snapshot.Children = Entry.Children;
		OutViews.push_back(std::move(Snapshot));
	}
}

std::size_t FUIModule::GetViewCount() const noexcept
{
	try
	{
		const std::shared_lock Lock(Mutex);
		return Views.size();
	}
	catch (...)
	{
		return 0u;
	}
}

bool FUIModule::IsScopeCompatible(std::string_view ViewScope, std::string_view RenderScope) noexcept
{
	return RenderScope.empty() || ViewScope.empty() || ViewScope == RenderScope;
}

bool FUIModule::ComputeViewLayout(std::string_view ViewId, const Maho::FUILayoutContext& Context)
{
	if (IsStopping())
	{
		return false;
	}

	const std::unique_lock Lock(Mutex);
	if (IsStopping())
	{
		return false;
	}
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return false;
	}

	FViewEntry& Entry            = It->second;
	Entry.LayoutContext          = Context;
	Entry.LayoutFaces            = (Context.FontFaces != nullptr) ? *Context.FontFaces : FontFaces;
	Entry.LayoutContext.FontFaces = &Entry.LayoutFaces;

	const bool bRecomputed       = Entry.LayoutCache.Evaluate(Entry.Children, Entry.LayoutContext);
	Entry.LayoutContext.FontFaces = nullptr;
	if (bRecomputed)
	{
		RebuildRouterLocked(Entry);
	}
	return bRecomputed;
}

bool FUIModule::CopyViewLayout(std::string_view ViewId, Maho::FUILayoutDocument& OutLayout) const
{
	const std::shared_lock Lock(Mutex);
	const auto             It = Views.find(std::string(ViewId));
	if (It == Views.end() || !It->second.LayoutCache.HasDocument())
	{
		return false;
	}
	OutLayout = It->second.LayoutCache.GetDocument();
	return true;
}

bool FUIModule::GetViewLayoutStats(std::string_view ViewId,
	Maho::FUIInvalidationCacheStats& OutStats) const
{
	const std::shared_lock Lock(Mutex);
	const auto             It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return false;
	}
	OutStats = It->second.LayoutCache.GetStats();
	return true;
}

bool FUIModule::InvalidateViewLayout(std::string_view ViewId)
{
	if (IsStopping())
	{
		return false;
	}

	const std::unique_lock Lock(Mutex);
	if (IsStopping())
	{
		return false;
	}
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return false;
	}
	It->second.LayoutCache.Invalidate();
	return true;
}

bool FUIModule::EnsureLayoutLocked(FViewEntry& Entry)
{
	if (Entry.LayoutCache.HasDocument())
	{
		return true;
	}
	Entry.LayoutFaces             = FontFaces;
	Entry.LayoutContext.FontFaces = &Entry.LayoutFaces;
	const bool bRecomputed        = Entry.LayoutCache.Evaluate(Entry.Children, Entry.LayoutContext);
	Entry.LayoutContext.FontFaces = nullptr;
	if (bRecomputed)
	{
		RebuildRouterLocked(Entry);
	}
	return Entry.LayoutCache.HasDocument();
}

void FUIModule::RebuildRouterLocked(FViewEntry& Entry)
{
	const bool bHasFocusable = Entry.Router.Rebuild(Entry.LayoutCache.GetDocument());
	(void)bHasFocusable;
}

bool FUIModule::PushActivatableLayer(std::string_view ViewId, std::string_view LayerId)
{
	if (IsStopping() || LayerId.empty())
	{
		return false;
	}

	const std::unique_lock Lock(Mutex);
	if (IsStopping())
	{
		return false;
	}
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return false;
	}

	FViewEntry& Entry = It->second;
	FLayerEntry Layer;
	Layer.LayerId         = std::string(LayerId);
	Layer.FocusWhenPushed = Entry.Router.GetFocusedNodeId();
	Entry.Layers.push_back(std::move(Layer));
	Entry.Router.ClearFocus();
	return true;
}

bool FUIModule::PopActivatableLayer(std::string_view ViewId, std::string& OutLayerId)
{
	if (IsStopping())
	{
		return false;
	}

	const std::unique_lock Lock(Mutex);
	if (IsStopping())
	{
		return false;
	}
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end() || It->second.Layers.empty())
	{
		return false;
	}

	FViewEntry& Entry  = It->second;
	FLayerEntry Popped = std::move(Entry.Layers.back());
	Entry.Layers.pop_back();

	OutLayerId = Popped.LayerId;
	if (!Popped.FocusWhenPushed.empty())
	{
		(void)Entry.Router.SetFocusedNodeId(Popped.FocusWhenPushed);
	}
	return true;
}

std::size_t FUIModule::GetActivatableLayerDepth(std::string_view ViewId) const
{
	const std::shared_lock Lock(Mutex);
	const auto             It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return 0u;
	}
	return It->second.Layers.size();
}

bool FUIModule::NavigateFocus(std::string_view ViewId, Maho::EUINavDirectionType Direction)
{
	if (IsStopping())
	{
		return false;
	}

	const std::unique_lock Lock(Mutex);
	if (IsStopping())
	{
		return false;
	}
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return false;
	}

	FViewEntry& Entry = It->second;
	if (!EnsureLayoutLocked(Entry) || Entry.Router.IsEmpty())
	{
		return false;
	}

	if (Direction == Maho::EUINavDirectionType::Back)
	{
		if (Entry.Layers.empty())
		{
			return false;
		}
		FLayerEntry Popped = std::move(Entry.Layers.back());
		Entry.Layers.pop_back();
		if (!Popped.FocusWhenPushed.empty())
		{
			(void)Entry.Router.SetFocusedNodeId(Popped.FocusWhenPushed);
		}
		return true;
	}

	if (Direction == Maho::EUINavDirectionType::Confirm)
	{
		const std::string& Focused = Entry.Router.GetFocusedNodeId();
		if (Focused.empty())
		{
			return false;
		}
		Maho::FUIEvent Event;
		Event.Type   = Maho::EUIEventType::Clicked;
		Event.ViewId = It->first;
		Event.NodeId = Focused;
		PushEventLocked(std::move(Event));
		return true;
	}

	std::string MovedTo;
	return Entry.Router.Navigate(Direction, MovedTo);
}

std::string FUIModule::GetFocusedNodeId(std::string_view ViewId) const
{
	const std::shared_lock Lock(Mutex);
	const auto             It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return {};
	}
	return It->second.Router.GetFocusedNodeId();
}

bool FUIModule::SetFocusedNodeId(std::string_view ViewId, std::string_view NodeId)
{
	if (IsStopping())
	{
		return false;
	}

	const std::unique_lock Lock(Mutex);
	if (IsStopping())
	{
		return false;
	}
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end() || !EnsureLayoutLocked(It->second))
	{
		return false;
	}
	return It->second.Router.SetFocusedNodeId(NodeId);
}

bool FUIModule::BindProperty(std::string_view ViewId, const Maho::FUIPropertyBinding& Binding)
{
	if (IsStopping() || Binding.NodeId.empty())
	{
		return false;
	}

	Maho::EUIBoundPropertyType Property = Maho::EUIBoundPropertyType::Label;
	if (!Maho::UIParseBoundPropertyName(Binding.PropertyName, Property))
	{
		return false;
	}

	const std::unique_lock Lock(Mutex);
	if (IsStopping())
	{
		return false;
	}
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return false;
	}

	FViewEntry&       Entry = It->second;
	const std::string Key   = MakeBindingKey(Binding.NodeId, Binding.PropertyName);
	FBindingEntry&    Slot  = Entry.Bindings[Key];
	Slot.Binding            = Binding;
	Slot.Binding.Type       = Property;
	Slot.Applied            = Maho::FUIPropertyValue{};
	Slot.Applied.Type       = Property;
	Slot.Staged             = Slot.Applied;

	if (Maho::FUINode* Node = Maho::UIFindNodeById(Entry.Children, Binding.NodeId))
	{
		switch (Property)
		{
		case Maho::EUIBoundPropertyType::Label:
			Slot.Applied = Maho::FUIPropertyValue::MakeLabel(Node->Label);
			break;
		case Maho::EUIBoundPropertyType::TextValue:
			Slot.Applied = Maho::FUIPropertyValue::MakeText(Node->TextValue);
			break;
		case Maho::EUIBoundPropertyType::FloatValue:
			Slot.Applied = Maho::FUIPropertyValue::MakeFloat(Node->FloatValue);
			break;
		case Maho::EUIBoundPropertyType::BoolValue:
			Slot.Applied = Maho::FUIPropertyValue::MakeBool(Node->BoolValue);
			break;
		case Maho::EUIBoundPropertyType::Vec3Value:
			Slot.Applied = Maho::FUIPropertyValue::MakeVec3(Node->Vec3Value);
			break;
		case Maho::EUIBoundPropertyType::Vec4Value:
			Slot.Applied = Maho::FUIPropertyValue::MakeVec4(Node->Vec4Value);
			break;
		}
		Slot.Staged = Slot.Applied;
	}
	Slot.bDirty = false;
	return true;
}

bool FUIModule::UnbindProperty(std::string_view ViewId, std::string_view NodeId,
	std::string_view PropertyName)
{
	if (IsStopping())
	{
		return false;
	}

	const std::unique_lock Lock(Mutex);
	if (IsStopping())
	{
		return false;
	}
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return false;
	}
	return It->second.Bindings.erase(MakeBindingKey(NodeId, PropertyName)) != 0u;
}

bool FUIModule::UpdateBoundValue(std::string_view ViewId, std::string_view NodeId,
	std::string_view PropertyName, const Maho::FUIPropertyValue& Value)
{
	if (IsStopping())
	{
		return false;
	}

	const std::unique_lock Lock(Mutex);
	if (IsStopping())
	{
		return false;
	}
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return false;
	}

	FViewEntry& Entry     = It->second;
	const auto  BindingIt = Entry.Bindings.find(MakeBindingKey(NodeId, PropertyName));
	if (BindingIt == Entry.Bindings.end())
	{
		return false;
	}

	FBindingEntry&         Slot       = BindingIt->second;
	Maho::FUIPropertyValue Normalized = Value;
	Normalized.Type                   = Slot.Binding.Type;
	if (ArePropertyValuesEqual(Slot.Staged, Normalized))
	{
		return false;
	}
	Slot.Staged = std::move(Normalized);
	Slot.bDirty = true;
	return true;
}

std::size_t FUIModule::FlushDirtyBindings(std::string_view ViewId)
{
	if (IsStopping())
	{
		return 0u;
	}

	const std::unique_lock Lock(Mutex);
	if (IsStopping())
	{
		return 0u;
	}
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return 0u;
	}

	FViewEntry& Entry = It->second;
	if (Entry.Bindings.empty())
	{
		return 0u;
	}

	std::vector<Maho::FUINode*> TouchedNodes;
	for (auto& [Key, Slot] : Entry.Bindings)
	{
		(void)Key;
		if (!Slot.bDirty)
		{
			continue;
		}
		Slot.bDirty = false;

		Maho::FUINode* Node = Maho::UIFindNodeById(Entry.Children, Slot.Binding.NodeId);
		if (Node == nullptr)
		{
			continue;
		}
		if (!Maho::UIApplyBoundProperty(*Node, Slot.Binding.Type, Slot.Staged))
		{
			continue;
		}
		Slot.Applied = Slot.Staged;

		bool bAlreadyCounted = false;
		for (const Maho::FUINode* Counted : TouchedNodes)
		{
			if (Counted == Node)
			{
				bAlreadyCounted = true;
				break;
			}
		}
		if (!bAlreadyCounted)
		{
			TouchedNodes.push_back(Node);
		}
	}

	++Entry.FlushCount;
	Entry.NodesTouched += TouchedNodes.size();
	return TouchedNodes.size();
}

bool FUIModule::GetBindingStats(std::string_view ViewId, Maho::FUIBindingStats& OutStats) const
{
	const std::shared_lock Lock(Mutex);
	const auto             It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return false;
	}

	std::size_t Dirty = 0u;
	for (const auto& [Key, Slot] : It->second.Bindings)
	{
		(void)Key;
		Dirty += Slot.bDirty ? 1u : 0u;
	}

	OutStats.BoundProperties = It->second.Bindings.size();
	OutStats.DirtyProperties = Dirty;
	OutStats.FlushCount      = It->second.FlushCount;
	OutStats.NodesTouched    = It->second.NodesTouched;
	return true;
}

void FUIModule::SetFontFallbackFaces(const std::vector<Maho::FUIFontFaceDesc>& Faces)
{
	if (IsStopping() || Faces.empty())
	{
		return;
	}

	const std::unique_lock Lock(Mutex);
	if (IsStopping())
	{
		return;
	}
	FontFaces = Faces;
	for (auto& [Id, Entry] : Views)
	{
		(void)Id;
		Entry.LayoutCache.Invalidate();
	}
}

std::vector<Maho::FUIFontFaceDesc> FUIModule::GetFontFallbackFaces() const
{
	const std::shared_lock Lock(Mutex);
	return FontFaces;
}

} // namespace

MAHO_IMPLEMENT_MODULE(FUIModule, "UI", nullptr)
