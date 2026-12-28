// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <UI/UITypes.h>

namespace Maho
{
/// Views are validated by FUIContext before dispatch. Direct users must supply
/// equivalent valid input. Backends may only write interactive values to existing
/// nodes on success. Failure must leave the tree intact. Never change structural
/// data, IDs or node storage.
struct FUIBackendView
{
    const FUIViewDesc& Desc;
    std::vector<FUINode>& Nodes;
    const FUILayoutDocument* Layout;
};

/// Synchronous call only. The context owns the data and locks its view tree.
/// Never retain references, call back into the context or submit asynchronous work.
/// CreateAtlas is a synchronous host allocator. It may fail or throw. Recursive
/// Update calls must return false and destruction during Update must be ignored.
/// Packet starts empty. Fill it in place and use CreateAtlas for every new page.
/// Completed atlas pages may be shared but never modified. Only the host assigns
/// Packet.Revision. No provider-owned objects, deleters or control blocks may escape.
/// Append ordered events for supplied views with a non-None event type. The host
/// discards the batch on backend failure and owns the per-view delivery limits.
struct FUIBackendFrame
{
    float DeltaSeconds;
    const FUIUpdateOptions& Options;
    std::span<const FUIBackendView> Views;
    FUIDrawPacket& Packet;
    FUIInputCapture& Capture;
    std::vector<FUIEvent>& Events;
    std::shared_ptr<FUIDrawAtlas> (*CreateAtlas)();
    /// Set false only when every submitted node is unchanged. Providers that
    /// do not track edits get a fresh layout check on the next update.
    bool NodesChanged = true;
};

/// One independent input cursor, focus, font and layout session per context.
/// Driver-thread operations are serial. False reports failure without publishing
/// a new snapshot. Exceptions must be handled within the backend.
class IUIBackendContext
{
public:
    virtual bool SetFont(std::span<const std::byte> Bytes) noexcept = 0;
    virtual bool Update(FUIBackendFrame& Frame) noexcept = 0;
protected:
    virtual ~IUIBackendContext() = default;
};

/// Logical module UI. Keep the service lease through DestroyContext. The provider
/// owns the instances. Create, update, set fonts and destroy on the startup thread.
/// IsStopping may be queried from any thread. After stop, creation fails with
/// nullptr, edits and updates fail, and existing instances can still be destroyed.
class IUIBackend
{
public:
    [[nodiscard]] virtual bool IsStopping() const noexcept = 0;
    [[nodiscard]] virtual IUIBackendContext* CreateContext() noexcept = 0;
    virtual void DestroyContext(IUIBackendContext* Instance) noexcept = 0;
protected:
    virtual ~IUIBackend() = default;
};
} // namespace Maho
