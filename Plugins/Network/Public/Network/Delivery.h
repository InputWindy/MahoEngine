// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <cstddef>
#include <span>

namespace Maho
{
enum class ENetworkResult
{
    Ok, InvalidArgument, AlreadyOpen, NotOpen, UnknownConnection, Connecting,
    BackPressure, TooLarge, Expired, ResourceExhausted, SocketError, Stopping
};

// A route is bound to one admitted peer for a single connection lifetime.
// Ordered messages arrive in order or the route fails. Independent samples
// may be lost, duplicated or reordered. Neither implies remote application.
enum class EDelivery { Ordered, Independent };

struct FMessageView
{
    EDelivery Delivery;
    std::byte Tag;
    std::span<const std::byte> Body;
};

// The window is for the next Send on this driver, excluding route metadata.
// NoSpace distinguishes temporary pressure from a permanent size limit.
struct FDeliveryWindow
{
    ENetworkResult Result;
    std::size_t AvailableBytes = 0;
    ENetworkResult NoSpace = ENetworkResult::TooLarge;
    // For an Independent delivery window, does an Ordered admission consume
    // this credit too? Sharing a connection alone does not imply contention.
    bool SharesOrderedCredit = false;
};
} // namespace Maho
