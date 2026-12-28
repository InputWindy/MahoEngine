// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <UI/IUIBackend.h>

namespace Maho
{
/// Loss since the preceding drain of this view. Retained events stay in arrival order.
struct FUIEventLoss
{
    std::uint64_t DroppedSamples = 0;
    std::uint64_t RejectedActions = 0;

    [[nodiscard]] bool Complete() const noexcept { return !DroppedSamples && !RejectedActions; }
};

/// The owning driver controls the update clock. Applications and gameplay
/// systems edit views or read the last completed snapshot via this narrower API.
/// Edits and queries are synchronized. Allocation failures may propagate.
/// The host serializes initialization and shutdown against all other calls.
class FUIViews : public IUIViewReader
{
public:
    FUIViews(const FUIViews&) = delete;
    FUIViews& operator=(const FUIViews&) = delete;

    std::size_t ReadViews(std::string_view Scope, std::vector<FUIViewInfo>& Out) const override;
    [[nodiscard]] FUIDrawSnapshot GetDrawPacket() const;
    [[nodiscard]] FUIInputCapture GetInputCapture() const;
    // Optional trusted TrueType data (copied). Configure once before the first Update.
    [[nodiscard]] bool SetFontData(std::span<const std::byte> Data);

    bool RegisterView(const FUIViewDesc& Desc);
    bool UnregisterView(std::string_view ViewId);
    bool SetViewVisible(std::string_view ViewId, bool bVisible);
    bool UpdateViewTree(std::string_view ViewId, std::vector<FUINode> Children);

    static constexpr std::size_t MaxEventsPerView = 4096;
    /// Accept only registered views. Under pressure evict the oldest float, vector,
    /// color or viewport sample. A full view of discrete actions rejects new events.
    /// False also reports invalid input or shutdown. Unregister ends the stream.
    [[nodiscard]] bool PushEvent(FUIEvent Event);
    /// Append once and reset the loss counters atomically. A lost action cannot be replayed.
    [[nodiscard]] FUIEventLoss DrainEvents(std::string_view ViewId, std::vector<FUIEvent>& OutEvents);

    void SnapshotViewsForScope(std::string_view RenderScope,
        std::vector<FUIViewSnapshot>& OutViews) const;

    [[nodiscard]] std::size_t GetViewCount() const noexcept;

    // Retained layout
    bool ComputeViewLayout(std::string_view ViewId, const FUILayoutContext& Context);
    [[nodiscard]] bool CopyViewLayout(std::string_view ViewId,
        FUILayoutDocument& OutLayout) const;
    [[nodiscard]] bool GetViewLayoutStats(std::string_view ViewId,
        FUIInvalidationCacheStats& OutStats) const;
    bool InvalidateViewLayout(std::string_view ViewId);

    // Focus routing & activatable layer stack
    bool PushActivatableLayer(std::string_view ViewId, std::string_view LayerId);
    bool PopActivatableLayer(std::string_view ViewId, std::string& OutLayerId);
    [[nodiscard]] std::size_t GetActivatableLayerDepth(std::string_view ViewId) const;
    bool NavigateFocus(std::string_view ViewId, EUINavDirectionType Direction);
    [[nodiscard]] std::string GetFocusedNodeId(std::string_view ViewId) const;
    bool SetFocusedNodeId(std::string_view ViewId, std::string_view NodeId);

    // Dirty-marked property bindings
    bool BindProperty(std::string_view ViewId, const FUIPropertyBinding& Binding);
    bool UnbindProperty(std::string_view ViewId, std::string_view NodeId,
        std::string_view PropertyName);
    bool UpdateBoundValue(std::string_view ViewId, std::string_view NodeId,
        std::string_view PropertyName, const FUIPropertyValue& Value);
    std::size_t FlushDirtyBindings(std::string_view ViewId);
    [[nodiscard]] bool GetBindingStats(std::string_view ViewId,
        FUIBindingStats& OutStats) const;

    // Typography fallback chain
    void SetFontFallbackFaces(const std::vector<FUIFontFaceDesc>& Faces);
    [[nodiscard]] std::vector<FUIFontFaceDesc> GetFontFallbackFaces() const;

protected:
    FUIViews();
    ~FUIViews() override;

private:
    friend class FUIContext;
    struct FViewEntry;
    struct FState;
    std::unique_ptr<FState> State;

    bool IsStopping() const noexcept;
    static bool IsScopeCompatible(std::string_view ViewScope, std::string_view Scope) noexcept;
    bool PushEventLocked(FUIEvent&& Event);
    bool EnsureLayoutLocked(FViewEntry& Entry);
    static void RebuildRouterLocked(FViewEntry& Entry);
};

/// Independent tool or gameplay context. Initialize, update and tear down on
/// the UI module startup thread. Shutdown is idempotent and releases the backend
/// before its service lease. Snapshots are owned by the resident consumer and can
/// outlive the context and UI module. Do not unload the consumer while in use.
class FUIContext final : public FUIViews
{
public:
    ~FUIContext() override;
    [[nodiscard]] bool Initialize(const FServiceRegistry& Services = GetServiceRegistry());
    [[nodiscard]] bool IsInitialized() const noexcept;
    /// Reject the wrong thread or reentry without losing the backend or the lease.
    bool Shutdown() noexcept;

    /// Drive once after Input publication. DeltaSeconds must be finite and positive.
    /// VisibleKeys must be sorted. Failure does not replace the published packet.
    [[nodiscard]] bool Update(float DeltaSeconds, const FUIUpdateOptions& Options = {},
                              std::span<const std::uint64_t> VisibleKeys = {});
};
} // namespace Maho
