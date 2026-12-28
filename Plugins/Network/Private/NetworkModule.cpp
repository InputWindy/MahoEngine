// Copyright (c) 2026 Maho Engine contributors.
#include "Endpoint.h"
#include <Core/Diagnostics/Fatal.h>
#include <Core/Module/Module.h>

#include <limits>

namespace Maho::NetworkPrivate
{
FConnectionId FServiceState::AllocateId() noexcept
{
    auto Next = NextId.load(std::memory_order_relaxed);
    while (Next != 0)
    {
        if (NextId.compare_exchange_weak(Next, Next + 1, std::memory_order_relaxed))
            return {Next};
    }
    return {}; // exhausted; never recycle a previously issued ID
}

static bool Valid(const FNetworkConfig& C) noexcept
{
    constexpr auto Limit = std::numeric_limits<std::size_t>::max();
    return C.MaxConnections > 0 && C.MaxConnections <= static_cast<std::size_t>(std::numeric_limits<int>::max())
        && C.MaxMessageBytes > 0 && C.MaxMessageBytes <= std::numeric_limits<std::uint32_t>::max()
        && C.MaxMessageBytes <= Limit - HeaderBytes
        && C.MaxDatagramBytes > 0 && C.MaxDatagramBytes <= 65507
        && C.MaxQueuedMessages > 0 && C.MaxQueuedBytes > HeaderBytes
        && C.MaxInboxEvents > 0 && C.MaxInboxEvents <= Limit - C.MaxConnections
        && C.MaxInboxBytes >= C.MaxMessageBytes && C.MaxInboxBytes >= C.MaxDatagramBytes
        && C.ConnectionsPerPump > 0 && C.BytesPerConnectionPerPump > 0
        && C.MessagesPerConnectionPerPump > 0 && C.AcceptsPerPump > 0 && C.DatagramsPerPump > 0
        && C.ConnectTimeout.count() >= 0 && C.IdleTimeout.count() >= 0 && C.HeartbeatInterval.count() >= 0;
}

class FNetworkModule final : public IModule, public INetwork
{
public:
    bool Startup(FModuleContext& Context) override { return Context.Services.Register<INetwork>(this); }

    void RequestStop(FModuleContext&) noexcept override { State.Stopping.store(true); }

    void Shutdown(FModuleContext& Context) noexcept override
    {
        try { Context.Services.Unregister<INetwork>(this); }
        catch (...) { ReportError("Network: failed to unregister INetwork"); }
    }

    std::unique_ptr<INetworkEndpoint> CreateEndpoint(const FNetworkConfig& Config) noexcept override
    {
        if (State.Stopping.load() || !Valid(Config)) return {};
        try { return std::make_unique<FEndpoint>(State, Config); }
        catch (...) { return {}; }
    }

private:
    FServiceState State;
};
} // namespace Maho::NetworkPrivate

MAHO_IMPLEMENT_MODULE(Maho::NetworkPrivate::FNetworkModule, "Network", nullptr)
