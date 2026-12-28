// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Network/INetwork.h>
#include <algorithm>
#include <optional>

namespace Maho
{
struct FDatagramPath
{
    HAL::FEndpoint Remote;
    std::size_t MaxBytes; // includes tag and generation, excludes IP/UDP overhead
    // Assign a fresh nonzero value over the admitted control path on every
    // rebind, even if the address and application journals survive.
    std::uint64_t Generation;
};

// Single driver. One route per admitted peer. The application associates
// endpoints and events with their owner. A generation rejects late traffic,
// it does not authenticate the sender. Use only on a trusted path.
class FEndpointRoute final
{
public:
    using FEndpoint = INetworkEndpoint;
    using FEvent = FNetworkEvent;

    explicit FEndpointRoute(FConnectionId Id, std::optional<FDatagramPath> Path = {}) noexcept
        : Connection(Id), Datagrams(Path) {}

    [[nodiscard]] bool IsValid() const noexcept
    {
        return Connection && (!Datagrams || (Datagrams->Generation && Datagrams->MaxBytes > PathPrefix &&
            Datagrams->MaxBytes <= 65507 && Datagrams->Remote.Port));
    }
    [[nodiscard]] bool IsMixed() const noexcept { return Datagrams.has_value(); }

    [[nodiscard]] FDeliveryWindow Window(const FEndpoint& Net, EDelivery Delivery) const noexcept
    {
        if (!IsValid() || (Delivery != EDelivery::Ordered && Delivery != EDelivery::Independent))
            return {ENetworkResult::InvalidArgument};
        FConnectionStats Stats;
        if (!Net.ConnectionStats(Connection, Stats)) return {ENetworkResult::UnknownConnection};
        if (!Stats.Connected) return {ENetworkResult::Connecting};
        if (Delivery == EDelivery::Independent)
        {
            if (!Datagrams) return {ENetworkResult::InvalidArgument};
            return {ENetworkResult::Ok, Datagrams->MaxBytes - PathPrefix};
        }
        const auto Available = Stats.AvailablePayloadBytes;
        return {ENetworkResult::Ok, Available ? Available - 1 : 0,
            Stats.QueuedMessages ? ENetworkResult::BackPressure : ENetworkResult::TooLarge};
    }

    // The returned span borrows the input event until that event is changed.
    [[nodiscard]] std::optional<FMessageView> Inspect(const FEvent& Event) const noexcept
    {
        if (!IsValid()) return {};
        const auto Bytes = std::span(Event.Payload);
        if (Event.Type == ENetworkEvent::Message && Event.Connection == Connection && Bytes.size() > 1)
            return FMessageView{EDelivery::Ordered, Bytes.front(), Bytes.subspan(1)};
        if (!Datagrams || Event.Type != ENetworkEvent::Datagram || Event.Remote != Datagrams->Remote ||
            Bytes.size() <= PathPrefix || Bytes.size() > Datagrams->MaxBytes) return {};
        for (unsigned I = 0; I < 8; ++I)
            if (Bytes[1 + I] != std::byte(Datagrams->Generation >> (56 - I * 8))) return {};
        return FMessageView{EDelivery::Independent, Bytes.front(), Bytes.subspan(PathPrefix)};
    }

    // The endpoint consumes the message synchronously or owns a copy on Ok.
    [[nodiscard]] ENetworkResult Send(FEndpoint& Net, FMessageView Message) noexcept
    {
        const bool Raw = Message.Delivery == EDelivery::Independent;
        if (!IsValid() || Message.Body.empty() || (Raw ? !Datagrams : Message.Delivery != EDelivery::Ordered))
            return ENetworkResult::InvalidArgument;
        const auto Prefix = Raw ? PathPrefix : std::size_t{1};
        if (Message.Body.size() > (Raw ? Datagrams->MaxBytes : Scratch.max_size()) - Prefix)
            return ENetworkResult::TooLarge;
        try { Scratch.resize(Prefix + Message.Body.size()); }
        catch (...) { return ENetworkResult::ResourceExhausted; }
        Scratch.front() = Message.Tag;
        std::copy(Message.Body.begin(), Message.Body.end(), Scratch.begin() + Prefix);
        if (!Raw) return Net.Send(Connection, Scratch);
        for (unsigned I = 0; I < 8; ++I)
            Scratch[1 + I] = std::byte(Datagrams->Generation >> (56 - I * 8));
        return Net.SendTo(Datagrams->Remote, Scratch);
    }

private:
    static constexpr std::size_t PathPrefix = 1 + sizeof(std::uint64_t);
    FConnectionId Connection;
    std::optional<FDatagramPath> Datagrams;
    std::vector<std::byte> Scratch;
};
} // namespace Maho
