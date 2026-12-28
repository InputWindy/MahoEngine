// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <UI/UI.h>
#include <Core/Diagnostics/Fatal.h>

#include <cmath>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>

namespace Maho
{
namespace
{
// Accepted actions never leave before a drain. Their count is a bounded position
// for each continuous sample, so discarding the oldest sample never scans actions.
struct FViewEvents
{
    struct FSample
    {
        std::size_t PriorActions;
        FUIEvent Event;
    };
    std::vector<FUIEvent> Actions;
    std::deque<FSample> Samples;
    FUIEventLoss Loss;
};

bool ValidEvent(const FUIEvent& Event) noexcept
{
    return Event.Type > EUIEventType::None && Event.Type <= EUIEventType::WindowClosed;
}

struct FBindingEntry
{
    FUIPropertyBinding Binding;
    FUIPropertyValue   Staged;
    bool               bDirty = false;
};

struct FLayerEntry
{
    std::string LayerId;
    std::string FocusWhenPushed;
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

[[nodiscard]] bool IsFinite(const FUIVal3& Value) noexcept
{
    return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z);
}

[[nodiscard]] bool IsFinite(const FUIVal4& Value) noexcept
{
    return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z) && std::isfinite(Value.W);
}

// Validate once when accepting the tree. Only inspect fields consumed by this widget.
[[nodiscard]] bool ValidWidgetValues(const FUINode& Node) noexcept
{
    using W = EUIWidgetType;
    switch (Node.Type)
    {
    case W::SliderFloat:
    {
        // Leave room for the difference of the endpoints, including reversed sliders.
        constexpr float Limit = (std::numeric_limits<float>::max)() / 2;
        return std::isfinite(Node.FloatValue) && std::abs(Node.MinValue) <= Limit && std::abs(Node.MaxValue) <= Limit;
    }
    case W::DragFloat:
        return std::isfinite(Node.FloatValue) && std::isfinite(Node.Speed)
            && std::isfinite(Node.MinValue) && std::isfinite(Node.MaxValue);
    case W::DragFloat3:
        return IsFinite(Node.Vec3Value) && std::isfinite(Node.Speed);
    case W::ProgressBar:
        return std::isfinite(Node.FloatValue);
    case W::ColorEdit4:
        return IsFinite(Node.Vec4Value);
    case W::Image:
        if (!Node.Texture.IsValid()) return false;
        [[fallthrough]];
    case W::Text:
        return !Node.bHasColorTint || IsFinite(Node.Vec4Value);
    case W::Grid:
        return Node.GridColumnCount <= 65536;
    default:
        return true;
    }
}

// An interaction or a replaced tree can change a field independently of the
// last flush. Only pending writes take precedence over the current node.
[[nodiscard]] bool MatchesBoundValue(const FBindingEntry& Slot, std::vector<FUINode>& Children,
    const FUIPropertyValue& Value) noexcept
{
    const FUINode* Node = Slot.bDirty ? nullptr : UIFindNodeById(Children, Slot.Binding.NodeId);
    if (!Slot.bDirty && !Node) return false;
    switch (Slot.Binding.Type)
    {
    case EUIBoundPropertyType::Label:
        return (Node ? Node->Label : Slot.Staged.StringValue) == Value.StringValue;
    case EUIBoundPropertyType::TextValue:
        return (Node ? Node->TextValue : Slot.Staged.StringValue) == Value.StringValue;
    case EUIBoundPropertyType::FloatValue:
        return (Node ? Node->FloatValue : Slot.Staged.FloatValue) == Value.FloatValue;
    case EUIBoundPropertyType::BoolValue:
        return (Node ? Node->BoolValue : Slot.Staged.BoolValue) == Value.BoolValue;
    case EUIBoundPropertyType::Vec3Value:
        return (Node ? Node->Vec3Value : Slot.Staged.Vec3Value) == Value.Vec3Value;
    case EUIBoundPropertyType::Vec4Value:
        return (Node ? Node->Vec4Value : Slot.Staged.Vec4Value) == Value.Vec4Value;
    default:
        return false;
    }
}

} // namespace

struct FUIViews::FViewEntry
{
    std::unique_ptr<FViewEvents>   Events;
    FUIViewDesc                    Desc;
    std::vector<FUINode>           Children;
    FUIInvalidationCache           LayoutCache;
    bool                                 Active = true;
    bool                                 PendingActive = true;
    bool                                 NeedsLayout = false;
    bool                                 TreeDirty = true;
    FUILayoutContext               LayoutContext;
    std::vector<FUIFontFaceDesc>   LayoutFaces;
    FUIFocusRouter                 Router;
    std::vector<FLayerEntry>             Layers;
    std::map<std::string, FBindingEntry> Bindings;
    std::uint64_t                        FlushCount   = 0u;
    std::uint64_t                        NodesTouched = 0u;
};

struct FUIViews::FState
{
    TServiceLease<IUIBackend> Backend;
    IUIBackendContext* Instance = nullptr;
    std::thread::id Driver;
    bool Updating = false;

    mutable std::shared_mutex Mutex;
    std::unordered_map<std::string, FViewEntry> Views;
    std::vector<std::string> ViewOrder;
    std::vector<FUIFontFaceDesc> FontFaces;
    std::vector<FUIBackendView> Visible;
    std::vector<FUIEvent> Events;
    FUIDrawSnapshot Output;
    FUIInputCapture Capture;
};

FUIViews::FUIViews() : State(std::make_unique<FState>()) {}
FUIViews::~FUIViews() = default;
FUIContext::~FUIContext()
{
    if (!Shutdown()) ReportFatal("UI context destroyed outside its driver or within an update");
}

bool FUIContext::Initialize(const FServiceRegistry& Services)
{
    if (State->Instance) return false;
    auto Backend = Services.Acquire<IUIBackend>();
    if (!Backend) return false;

    auto Faces = UIMakeDefaultFontFallbackChain();
    auto* Instance = Backend->CreateContext();
    if (!Instance) return false;
    State->Backend = std::move(Backend);
    State->Instance = Instance;
    State->FontFaces = std::move(Faces);
    State->Driver = std::this_thread::get_id();
    return true;
}

bool FUIContext::IsInitialized() const noexcept { return State->Instance != nullptr; }

bool FUIContext::Shutdown() noexcept
{
    if (!State->Instance) return true;
    if (std::this_thread::get_id() != State->Driver || State->Updating) return false;
    State->Backend->DestroyContext(State->Instance);
    State->Instance = nullptr;
    State->Backend.Reset();
    State->Output.reset();
    State->Visible.clear();
    State->ViewOrder.clear();
    State->Views.clear();
    State->Events.clear();
    State->FontFaces.clear();
    State->Capture = {};
    return true;
}

bool FUIViews::IsStopping() const noexcept
{
    return !State->Instance || State->Backend->IsStopping();
}

bool FUIViews::SetFontData(std::span<const std::byte> Bytes)
{
    if (IsStopping() || std::this_thread::get_id() != State->Driver || State->Updating) return false;
    const std::unique_lock Lock(State->Mutex);
    return State->Instance->SetFont(Bytes);
}

FUIDrawSnapshot FUIViews::GetDrawPacket() const
{
    const std::shared_lock Lock(State->Mutex);
    return State->Output;
}

FUIInputCapture FUIViews::GetInputCapture() const
{
    const std::shared_lock Lock(State->Mutex);
    return State->Capture;
}

bool FUIContext::Update(float Delta, const FUIUpdateOptions& Options, std::span<const std::uint64_t> VisibleKeys)
{
    if (IsStopping() || std::this_thread::get_id() != State->Driver || State->Updating
        || !std::isfinite(Delta) || Delta <= 0
        || !std::isfinite(Options.Width) || !std::isfinite(Options.Height)
        || Options.Width <= 0 || Options.Height <= 0 || !std::isfinite(Options.FontSize)
        || Options.FontSize < 1 || Options.FontSize > 256
        || !std::is_sorted(VisibleKeys.begin(), VisibleKeys.end())) return false;

    const std::unique_lock Lock(State->Mutex);
    auto& S = *State;
    // No borrowed node or layout pointers survive this synchronous call, even on failure.
    struct FClear
    {
        FState& S;
        ~FClear() { S.Visible.clear(); S.Events.clear(); S.Updating = false; }
    } Clear{S};
    S.Updating = true;
    const auto Supplied = [&](const FViewEntry& Entry)
    {
        return Entry.PendingActive && Entry.Desc.bVisible
            && IsScopeCompatible(Entry.Desc.RenderScope, Options.RenderScope);
    };
    S.Visible.reserve(S.ViewOrder.size());
    for (const auto& Key : S.ViewOrder)
    {
        auto& Entry = S.Views.at(Key);
        const auto& Desc = Entry.Desc;
        Entry.PendingActive = !Desc.ActivationKey || std::binary_search(VisibleKeys.begin(), VisibleKeys.end(), Desc.ActivationKey);
        if (!Supplied(Entry)) continue;
        const FUILayoutDocument* Layout = nullptr;
        if (Entry.NeedsLayout)
        {
            FUILayoutContext LayoutContext;
            LayoutContext.ViewportWidth = Desc.DefaultWidth;
            LayoutContext.ViewportHeight = Desc.DefaultHeight;
            LayoutContext.FontPixelSize = Options.FontSize;
            LayoutContext.FontFaces = &S.FontFaces;
            if (Entry.TreeDirty || !Entry.LayoutCache.ReuseUnchangedTree(LayoutContext))
            {
                if (Entry.LayoutCache.Evaluate(Entry.Children, LayoutContext)) RebuildRouterLocked(Entry);
                if (!Entry.LayoutCache.HasDocument()) return false;
                Entry.TreeDirty = false;
            }
            Layout = &Entry.LayoutCache.GetDocument();
        }
        S.Visible.push_back({Desc, Entry.Children, Layout});
    }

    // Allocate both kinds of shared control blocks in the resident consumer.
    // A render graph or a weak cache may still refer to them after unloading UI.
    auto Next = std::make_shared<FUIDrawPacket>();
    FUIInputCapture Capture{};
    FUIBackendFrame Frame{Delta, Options, S.Visible, *Next, Capture, S.Events,
        [] { return std::make_shared<FUIDrawAtlas>(); }};
    if (!S.Instance->Update(Frame)) return false;
    for (const auto& Event : S.Events)
    {
        const auto It = S.Views.find(Event.ViewId);
        if (!ValidEvent(Event) || It == S.Views.end() || !Supplied(It->second)) return false;
    }
    for (auto& [Id, Entry] : S.Views)
    {
        Entry.Active = Entry.PendingActive;
        Entry.TreeDirty |= Frame.NodesChanged;
    }
    // Capacity refusals are reported per view at DrainEvents, independent of drawing.
    for (auto& Event : S.Events) (void)PushEventLocked(std::move(Event));
    Next->Revision = S.Output ? S.Output->Revision + 1 : 1;
    S.Output = std::move(Next);
    S.Capture = Capture;
    return true;
}

std::size_t FUIViews::ReadViews(std::string_view Scope, std::vector<FUIViewInfo>& Out) const
{
    const std::shared_lock Lock(State->Mutex);
    for (const auto& Key : State->ViewOrder)
    {
        const auto& View = State->Views.at(Key);
        const auto& Desc = View.Desc;
        if (View.Active && Desc.bVisible && IsScopeCompatible(Desc.RenderScope, Scope))
            Out.push_back({Desc.Id, Desc.Title, View.Router.GetFocusedNodeId(), View.Children.size()});
    }
    return State->Views.size();
}

bool FUIViews::RegisterView(const FUIViewDesc& Desc)
{
    if (IsStopping() || Desc.Id.empty() || Desc.Id.find('\0') != std::string::npos
        || !std::isfinite(Desc.DefaultPosX) || !std::isfinite(Desc.DefaultPosY)
        || !std::isfinite(Desc.DefaultWidth) || !std::isfinite(Desc.DefaultHeight)
        || Desc.DefaultWidth <= 0 || Desc.DefaultHeight <= 0)
    {
        return false;
    }

    const std::unique_lock Lock(State->Mutex);
    if (IsStopping())
    {
        return false;
    }
    const auto [It, bInserted] = State->Views.try_emplace(Desc.Id);
    if (!bInserted)
    {
        return false;
    }

    try
    {
        It->second.Desc = Desc;
        It->second.Active = !Desc.ActivationKey;
        State->ViewOrder.push_back(Desc.Id);
    }
    catch (...)
    {
        State->Views.erase(It);
        throw;
    }
    It->second.LayoutContext.FontFaces = nullptr;
    return true;
}

bool FUIViews::UnregisterView(std::string_view ViewId)
{
    if (IsStopping())
    {
        return false;
    }

    const std::string      Key(ViewId);
    const std::unique_lock Lock(State->Mutex);
    if (IsStopping())
    {
        return false;
    }
    std::erase(State->ViewOrder, Key);
    return State->Views.erase(Key) != 0u;
}

bool FUIViews::SetViewVisible(std::string_view ViewId, bool bVisible)
{
    if (IsStopping())
    {
        return false;
    }

    const std::unique_lock Lock(State->Mutex);
    if (IsStopping())
    {
        return false;
    }
    const auto It = State->Views.find(std::string(ViewId));
    if (It == State->Views.end())
    {
        return false;
    }
    It->second.Desc.bVisible = bVisible;
    return true;
}

bool FUIViews::UpdateViewTree(std::string_view ViewId, std::vector<FUINode> Children)
{
    if (IsStopping())
    {
        return false;
    }

    const std::unique_lock Lock(State->Mutex);
    if (IsStopping())
    {
        return false;
    }
    const auto It = State->Views.find(std::string(ViewId));
    if (It == State->Views.end())
    {
        return false;
    }
    // Limit recursion before the backend sees any part of this tree.
    bool NeedsLayout = false;
    const auto Valid = [&NeedsLayout](auto& Self, const auto& List, unsigned Depth) -> bool
    {
        if (Depth > KUILayoutMaxDepth) return false;
        for (const auto& Node : List)
        {
            using W = EUIWidgetType;
            const bool Container = UIIsLayoutContainer(Node.Type);
            NeedsLayout |= Container;
            if (!Node.Children.empty() && !Container && Node.Type != W::TreeNode && Node.Type != W::CollapsingHeader)
                return false;
            if (Node.Type > W::ScrollBox || Node.Id.find('\0') != std::string::npos
                || !std::isfinite(Node.Width) || !std::isfinite(Node.Height)
                || !ValidWidgetValues(Node)
                || (!Node.Children.empty() && !Self(Self, Node.Children, Depth + 1))) return false;
        }
        return true;
    };
    if (!Valid(Valid, Children, 0)) return false;
    It->second.NeedsLayout = NeedsLayout;
    It->second.Children = std::move(Children);
    It->second.LayoutCache.Invalidate();
    It->second.Router.Reset();
    return true;
}

bool FUIViews::PushEvent(FUIEvent Event)
{
    if (IsStopping() || !ValidEvent(Event)) return false;
    const std::unique_lock Lock(State->Mutex);
    return !IsStopping() && PushEventLocked(std::move(Event));
}

bool FUIViews::PushEventLocked(FUIEvent&& Event)
{
    const auto It = State->Views.find(Event.ViewId);
    if (It == State->Views.end()) return false;
    auto& Slot = It->second.Events;
    if (!Slot) Slot = std::make_unique<FViewEvents>();
    auto& Q = *Slot;
    using E = EUIEventType;
    const bool Sample = Event.Type == E::FloatChanged || Event.Type == E::Vec3Changed
        || Event.Type == E::ColorChanged || Event.Type == E::ViewportResized;
    if (Q.Actions.size() == MaxEventsPerView)
    {
        if (Sample) ++Q.Loss.DroppedSamples;
        else ++Q.Loss.RejectedActions;
        return false;
    }
    if (Sample) Q.Samples.push_back({Q.Actions.size(), std::move(Event)});
    else Q.Actions.push_back(std::move(Event));
    if (Q.Actions.size() + Q.Samples.size() > MaxEventsPerView)
    {
        Q.Samples.pop_front();
        ++Q.Loss.DroppedSamples;
    }
    return true;
}

FUIEventLoss FUIViews::DrainEvents(std::string_view ViewId, std::vector<FUIEvent>& OutEvents)
{
    const std::unique_lock Lock(State->Mutex);
    const auto It = State->Views.find(std::string(ViewId));
    if (It == State->Views.end() || !It->second.Events) return {};
    auto& Q = *It->second.Events;
    OutEvents.reserve(OutEvents.size() + Q.Actions.size() + Q.Samples.size());
    std::size_t Next = 0;
    for (auto& Sample : Q.Samples)
    {
        while (Next < Sample.PriorActions) OutEvents.push_back(std::move(Q.Actions[Next++]));
        OutEvents.push_back(std::move(Sample.Event));
    }
    while (Next < Q.Actions.size()) OutEvents.push_back(std::move(Q.Actions[Next++]));
    const auto Loss = Q.Loss;
    It->second.Events.reset();
    return Loss;
}

void FUIViews::SnapshotViewsForScope(std::string_view RenderScope,
    std::vector<FUIViewSnapshot>& OutViews) const
{
    const std::shared_lock Lock(State->Mutex);

    for (const auto& [Id, Entry] : State->Views)
    {
        (void)Id;
        if (!Entry.Active || !Entry.Desc.bVisible)
        {
            continue;
        }
        if (!IsScopeCompatible(Entry.Desc.RenderScope, RenderScope))
        {
            continue;
        }

        FUIViewSnapshot Snapshot;
        Snapshot.Desc     = Entry.Desc;
        Snapshot.Children = Entry.Children;
        OutViews.push_back(std::move(Snapshot));
    }
}

std::size_t FUIViews::GetViewCount() const noexcept
{
    try
    {
        const std::shared_lock Lock(State->Mutex);
        return State->Views.size();
    }
    catch (...)
    {
        return 0u;
    }
}

bool FUIViews::IsScopeCompatible(std::string_view ViewScope, std::string_view RenderScope) noexcept
{
    return RenderScope.empty() || ViewScope.empty() || ViewScope == RenderScope;
}

bool FUIViews::ComputeViewLayout(std::string_view ViewId, const FUILayoutContext& Context)
{
    if (IsStopping())
    {
        return false;
    }

    const std::unique_lock Lock(State->Mutex);
    if (IsStopping())
    {
        return false;
    }
    const auto It = State->Views.find(std::string(ViewId));
    if (It == State->Views.end())
    {
        return false;
    }

    FViewEntry& Entry            = It->second;
    Entry.LayoutContext          = Context;
    Entry.LayoutFaces            = (Context.FontFaces != nullptr) ? *Context.FontFaces : State->FontFaces;
    Entry.LayoutContext.FontFaces = &Entry.LayoutFaces;

    const bool bRecomputed       = Entry.LayoutCache.Evaluate(Entry.Children, Entry.LayoutContext);
    Entry.LayoutContext.FontFaces = nullptr;
    if (bRecomputed)
    {
        RebuildRouterLocked(Entry);
    }
    return bRecomputed;
}

bool FUIViews::CopyViewLayout(std::string_view ViewId, FUILayoutDocument& OutLayout) const
{
    const std::shared_lock Lock(State->Mutex);
    const auto             It = State->Views.find(std::string(ViewId));
    if (It == State->Views.end() || !It->second.LayoutCache.HasDocument())
    {
        return false;
    }
    OutLayout = It->second.LayoutCache.GetDocument();
    return true;
}

bool FUIViews::GetViewLayoutStats(std::string_view ViewId,
    FUIInvalidationCacheStats& OutStats) const
{
    const std::shared_lock Lock(State->Mutex);
    const auto             It = State->Views.find(std::string(ViewId));
    if (It == State->Views.end())
    {
        return false;
    }
    OutStats = It->second.LayoutCache.GetStats();
    return true;
}

bool FUIViews::InvalidateViewLayout(std::string_view ViewId)
{
    if (IsStopping())
    {
        return false;
    }

    const std::unique_lock Lock(State->Mutex);
    if (IsStopping())
    {
        return false;
    }
    const auto It = State->Views.find(std::string(ViewId));
    if (It == State->Views.end())
    {
        return false;
    }
    It->second.LayoutCache.Invalidate();
    return true;
}

bool FUIViews::EnsureLayoutLocked(FViewEntry& Entry)
{
    if (Entry.LayoutCache.HasDocument())
    {
        return true;
    }
    Entry.LayoutFaces             = State->FontFaces;
    Entry.LayoutContext.FontFaces = &Entry.LayoutFaces;
    const bool bRecomputed        = Entry.LayoutCache.Evaluate(Entry.Children, Entry.LayoutContext);
    Entry.LayoutContext.FontFaces = nullptr;
    if (bRecomputed)
    {
        RebuildRouterLocked(Entry);
    }
    return Entry.LayoutCache.HasDocument();
}

void FUIViews::RebuildRouterLocked(FViewEntry& Entry)
{
    const bool bHasFocusable = Entry.Router.Rebuild(Entry.LayoutCache.GetDocument());
    (void)bHasFocusable;
}

bool FUIViews::PushActivatableLayer(std::string_view ViewId, std::string_view LayerId)
{
    if (IsStopping() || LayerId.empty())
    {
        return false;
    }

    const std::unique_lock Lock(State->Mutex);
    if (IsStopping())
    {
        return false;
    }
    const auto It = State->Views.find(std::string(ViewId));
    if (It == State->Views.end())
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

bool FUIViews::PopActivatableLayer(std::string_view ViewId, std::string& OutLayerId)
{
    if (IsStopping())
    {
        return false;
    }

    const std::unique_lock Lock(State->Mutex);
    if (IsStopping())
    {
        return false;
    }
    const auto It = State->Views.find(std::string(ViewId));
    if (It == State->Views.end() || It->second.Layers.empty())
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

std::size_t FUIViews::GetActivatableLayerDepth(std::string_view ViewId) const
{
    const std::shared_lock Lock(State->Mutex);
    const auto             It = State->Views.find(std::string(ViewId));
    if (It == State->Views.end())
    {
        return 0u;
    }
    return It->second.Layers.size();
}

bool FUIViews::NavigateFocus(std::string_view ViewId, EUINavDirectionType Direction)
{
    if (IsStopping())
    {
        return false;
    }

    const std::unique_lock Lock(State->Mutex);
    if (IsStopping())
    {
        return false;
    }
    const auto It = State->Views.find(std::string(ViewId));
    if (It == State->Views.end())
    {
        return false;
    }

    FViewEntry& Entry = It->second;
    if (!EnsureLayoutLocked(Entry) || Entry.Router.IsEmpty())
    {
        return false;
    }

    if (Direction == EUINavDirectionType::Back)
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

    if (Direction == EUINavDirectionType::Confirm)
    {
        const std::string& Focused = Entry.Router.GetFocusedNodeId();
        if (Focused.empty())
        {
            return false;
        }
        FUIEvent Event;
        Event.Type   = EUIEventType::Clicked;
        Event.ViewId = It->first;
        Event.NodeId = Focused;
        return PushEventLocked(std::move(Event));
    }

    std::string MovedTo;
    return Entry.Router.Navigate(Direction, MovedTo);
}

std::string FUIViews::GetFocusedNodeId(std::string_view ViewId) const
{
    const std::shared_lock Lock(State->Mutex);
    const auto             It = State->Views.find(std::string(ViewId));
    if (It == State->Views.end())
    {
        return {};
    }
    return It->second.Router.GetFocusedNodeId();
}

bool FUIViews::SetFocusedNodeId(std::string_view ViewId, std::string_view NodeId)
{
    if (IsStopping())
    {
        return false;
    }

    const std::unique_lock Lock(State->Mutex);
    if (IsStopping())
    {
        return false;
    }
    const auto It = State->Views.find(std::string(ViewId));
    if (It == State->Views.end() || !EnsureLayoutLocked(It->second))
    {
        return false;
    }
    return It->second.Router.SetFocusedNodeId(NodeId);
}

bool FUIViews::BindProperty(std::string_view ViewId, const FUIPropertyBinding& Binding)
{
    if (IsStopping() || Binding.NodeId.empty())
    {
        return false;
    }

    EUIBoundPropertyType Property = EUIBoundPropertyType::Label;
    if (!UIParseBoundPropertyName(Binding.PropertyName, Property))
    {
        return false;
    }

    const std::unique_lock Lock(State->Mutex);
    if (IsStopping())
    {
        return false;
    }
    const auto It = State->Views.find(std::string(ViewId));
    if (It == State->Views.end())
    {
        return false;
    }

    FBindingEntry Slot;
    Slot.Binding = Binding;
    Slot.Binding.Type = Property;
    It->second.Bindings.insert_or_assign(MakeBindingKey(Binding.NodeId, Binding.PropertyName), std::move(Slot));
    return true;
}

bool FUIViews::UnbindProperty(std::string_view ViewId, std::string_view NodeId,
    std::string_view PropertyName)
{
    if (IsStopping())
    {
        return false;
    }

    const std::unique_lock Lock(State->Mutex);
    if (IsStopping())
    {
        return false;
    }
    const auto It = State->Views.find(std::string(ViewId));
    if (It == State->Views.end())
    {
        return false;
    }
    return It->second.Bindings.erase(MakeBindingKey(NodeId, PropertyName)) != 0u;
}

bool FUIViews::UpdateBoundValue(std::string_view ViewId, std::string_view NodeId,
    std::string_view PropertyName, const FUIPropertyValue& Value)
{
    if (IsStopping())
    {
        return false;
    }

    const std::unique_lock Lock(State->Mutex);
    if (IsStopping())
    {
        return false;
    }
    const auto It = State->Views.find(std::string(ViewId));
    if (It == State->Views.end())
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
    // The bound property selects the field that will be written, even if Value.Type differs.
    using P = EUIBoundPropertyType;
    if ((Slot.Binding.Type == P::FloatValue && !std::isfinite(Value.FloatValue))
        || (Slot.Binding.Type == P::Vec3Value && !IsFinite(Value.Vec3Value))
        || (Slot.Binding.Type == P::Vec4Value && !IsFinite(Value.Vec4Value))) return false;
    if (MatchesBoundValue(Slot, Entry.Children, Value)) return false;
    FUIPropertyValue Normalized = Value;
    Normalized.Type = Slot.Binding.Type;
    Slot.Staged = std::move(Normalized);
    Slot.bDirty = true;
    return true;
}

std::size_t FUIViews::FlushDirtyBindings(std::string_view ViewId)
{
    if (IsStopping())
    {
        return 0u;
    }

    const std::unique_lock Lock(State->Mutex);
    if (IsStopping())
    {
        return 0u;
    }
    const auto It = State->Views.find(std::string(ViewId));
    if (It == State->Views.end())
    {
        return 0u;
    }

    FViewEntry& Entry = It->second;
    if (Entry.Bindings.empty())
    {
        return 0u;
    }

    std::vector<FUINode*> TouchedNodes;
    for (auto& [Key, Slot] : Entry.Bindings)
    {
        (void)Key;
        if (!Slot.bDirty)
        {
            continue;
        }
        Slot.bDirty = false;

        FUINode* Node = UIFindNodeById(Entry.Children, Slot.Binding.NodeId);
        if (Node == nullptr)
        {
            continue;
        }
        if (!UIApplyBoundProperty(*Node, Slot.Binding.Type, Slot.Staged))
        {
            continue;
        }

        Entry.TreeDirty = true;
        bool bAlreadyCounted = false;
        for (const FUINode* Counted : TouchedNodes)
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

bool FUIViews::GetBindingStats(std::string_view ViewId, FUIBindingStats& OutStats) const
{
    const std::shared_lock Lock(State->Mutex);
    const auto             It = State->Views.find(std::string(ViewId));
    if (It == State->Views.end())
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

void FUIViews::SetFontFallbackFaces(const std::vector<FUIFontFaceDesc>& Faces)
{
    if (IsStopping() || Faces.empty())
    {
        return;
    }

    const std::unique_lock Lock(State->Mutex);
    if (IsStopping())
    {
        return;
    }
    State->FontFaces = Faces;
    for (auto& [Id, Entry] : State->Views)
    {
        (void)Id;
        Entry.LayoutCache.Invalidate();
    }
}

std::vector<FUIFontFaceDesc> FUIViews::GetFontFallbackFaces() const
{
    const std::shared_lock Lock(State->Mutex);
    return State->FontFaces;
}

} // namespace Maho
