// Copyright (c) 2026 Maho Engine contributors.
#include "Endpoint.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace Maho::NetworkPrivate
{
namespace
{
bool Due(FTime Now, FTime Since, std::chrono::milliseconds Limit) noexcept
{
    return Limit.count() && std::chrono::duration_cast<std::chrono::milliseconds>(Now - Since) >= Limit;
}

// A big-endian uint32 payload size. Zero is a transport heartbeat.
std::uint32_t ReadSize(const std::byte* Header) noexcept
{
    std::uint32_t Size = 0;
    for (std::size_t I = 0; I < HeaderBytes; ++I)
        Size = (Size << 8) | std::to_integer<std::uint32_t>(Header[I]);
    return Size;
}

void Encode(FFrame& Frame, std::span<const std::byte> Payload)
{
    Frame.Wire.resize(HeaderBytes + Payload.size());
    auto Size = static_cast<std::uint32_t>(Payload.size());
    for (std::size_t I = HeaderBytes; I > 0; --I)
    {
        Frame.Wire[I - 1] = std::byte(Size & 0xffu);
        Size >>= 8;
    }
    std::memcpy(Frame.Wire.data() + HeaderBytes, Payload.data(), Payload.size());
}

HAL::FSocketResult Transmit(FPeer& Peer, std::span<const std::byte> Bytes, FTime Now) noexcept
{
    ++Peer.Stats.SendCalls;
    const auto Result = Peer.Socket.Send(Bytes);
    if (Result.Error == EError::WouldBlock) ++Peer.Stats.WouldBlockSends;
    if (Result.Error == EError::None)
    {
        if (Result.Bytes < Bytes.size()) ++Peer.Stats.PartialSends;
        Peer.Stats.BytesSent += Result.Bytes;
        Peer.LastSent = Now;
    }
    return Result;
}
} // namespace

EResult FEndpoint::Send(FConnectionId Id, std::span<const std::byte> Payload, FSendOptions Options) noexcept
{
    if (State.Stopping.load()) return EResult::Stopping;
    const auto It = Peers.find(Id.Value);
    if (It == Peers.end()) return EResult::UnknownConnection;
    auto& Peer = It->second;
    if (!Peer.Stats.Connected) return EResult::Connecting;
    if (Payload.empty() || (!Options.ReplaceKey && Options.ExpiresAt != FTime::max()))
        return EResult::InvalidArgument;
    if (Payload.size() > Config.MaxMessageBytes || Payload.size() > Config.MaxQueuedBytes - HeaderBytes)
        return EResult::TooLarge;
    const auto Now = FClock::now();
    if (Options.ExpiresAt <= Now) return EResult::Expired;
    Expire(Peer, Now);

    auto Replace = Peer.Frames.end();
    if (Options.ReplaceKey)
    {
        Replace = std::find_if(Peer.Frames.begin(), Peer.Frames.end(), [Options](const FFrame& Frame)
        {
            return Frame.Offset == 0 && Frame.Options.ReplaceKey == Options.ReplaceKey;
        });
    }
    const bool Replacing = Replace != Peer.Frames.end();
    const auto Freed = Replacing ? Replace->Wire.size() : 0;
    const auto Cost = Payload.size() + HeaderBytes;
    if ((!Replacing && Peer.Frames.size() >= Config.MaxQueuedMessages)
        || Cost > Config.MaxQueuedBytes - (Peer.Stats.QueuedBytes - Freed))
    {
        ++Peer.Stats.SendBackPressure;
        return EResult::BackPressure;
    }

    try
    {
        FFrame Frame;
        Frame.Options = Options;
        Encode(Frame, Payload);
        Peer.Frames.push_back(std::move(Frame));
    }
    catch (...) { return EResult::ResourceExhausted; }

    // Commit replacement only after all allocations succeeded. Later reliable
    // messages must not be overtaken by a newly accepted replacement.
    if (Replacing)
    {
        Peer.Frames.erase(Replace);
        ++Peer.Stats.Replaced;
    }
    Peer.Stats.QueuedBytes = Peer.Stats.QueuedBytes - Freed + Cost;
    Peer.Stats.PeakQueuedBytes = std::max(Peer.Stats.PeakQueuedBytes, Peer.Stats.QueuedBytes);
    Peer.Stats.QueuedMessages = Peer.Frames.size();
    Peer.NextExpiry = std::min(Peer.NextExpiry, Options.ExpiresAt);
    return EResult::Ok;
}

void FEndpoint::Expire(FPeer& Peer, FTime Now) noexcept
{
    // NextExpiry can be conservative after replacement or a successful
    // write. Ordered queues without a deadline never need a linear scan.
    if (Peer.NextExpiry > Now) return;
    Peer.NextExpiry = FTime::max();
    for (auto It = Peer.Frames.begin(); It != Peer.Frames.end();)
    {
        if (!It->Offset && It->Options.ExpiresAt <= Now)
        {
            Peer.Stats.QueuedBytes -= It->Wire.size();
            ++Peer.Stats.Expired;
            It = Peer.Frames.erase(It);
        }
        else
        {
            if (!It->Offset) Peer.NextExpiry = std::min(Peer.NextExpiry, It->Options.ExpiresAt);
            ++It;
        }
    }
    Peer.Stats.QueuedMessages = Peer.Frames.size();
}

EError FEndpoint::Write(FPeer& Peer, FTime Now) noexcept
{
    const auto Budget = Config.BytesPerConnectionPerPump;
    if (Peer.HeartbeatOffset || Peer.Frames.empty())
    {
        if (!Peer.HeartbeatOffset && !Due(Now, Peer.LastSent, Config.HeartbeatInterval)) return EError::None;
        constexpr std::array<std::byte, HeaderBytes> Heartbeat{};
        const auto Result = Transmit(Peer, std::span(Heartbeat).first(
            std::min(Budget, HeaderBytes - Peer.HeartbeatOffset)), Now);
        if (Result.Error != EError::None) return Result.Error;
        Peer.HeartbeatOffset = (Peer.HeartbeatOffset + Result.Bytes) % HeaderBytes;
        if (!Peer.HeartbeatOffset) ++Peer.Stats.HeartbeatsSent;
        return EError::None;
    }

    const auto& First = Peer.Frames.front();
    auto Bytes = std::span(First.Wire).subspan(First.Offset);
    Bytes = Bytes.first(std::min(Budget, Bytes.size()));
#if !defined(MAHO_NETWORK_SINGLE_SEND)
    // Coalesce only in scratch space. An unsent tail stays replaceable if
    // send() accepts just a prefix or reports WouldBlock.
    if (Peer.Frames.size() > 1 && Bytes.size() < std::min(Budget, Scratch.size()))
    {
        const auto Capacity = std::min(Budget, Scratch.size());
        std::size_t Filled = 0, Count = 0;
        for (const auto& Frame : Peer.Frames)
        {
            const auto N = std::min(Capacity - Filled, Frame.Wire.size() - Frame.Offset);
            std::memcpy(Scratch.data() + Filled, Frame.Wire.data() + Frame.Offset, N);
            Filled += N;
            if (Filled == Capacity || ++Count == Config.MessagesPerConnectionPerPump) break;
        }
        Bytes = std::span(Scratch).first(Filled);
    }
#endif
    const auto Result = Transmit(Peer, Bytes, Now);
    if (Result.Error != EError::None) return Result.Error;
    auto Written = Result.Bytes;
    while (Written)
    {
        auto& Frame = Peer.Frames.front();
        const auto N = std::min(Written, Frame.Wire.size() - Frame.Offset);
        Written -= N;
        Frame.Offset += N;
        if (Frame.Offset == Frame.Wire.size())
        {
            Peer.Stats.QueuedBytes -= Frame.Wire.size();
            ++Peer.Stats.MessagesSent;
            Peer.Frames.pop_front();
        }
    }
    Peer.Stats.QueuedMessages = Peer.Frames.size();
    return EError::None;
}

bool FEndpoint::Read(FPeerIt It, FTime Now)
{
    auto& Peer = It->second;
    auto& Input = Peer.Input;
    bool ReadOnce = false;
    for (std::size_t N = 0; N < Config.MessagesPerConnectionPerPump;)
    {
        const auto Available = Input.size() - Peer.Consumed;
        if (Available >= HeaderBytes)
        {
            const auto* Start = Input.data() + Peer.Consumed;
            const auto Size = ReadSize(Start);
            if (Size > Config.MaxMessageBytes)
            {
                Retire(It, EDisconnectReason::InvalidFrame);
                return false;
            }
            if (Available - HeaderBytes >= Size)
            {
                if (Size)
                {
                    if (!Room(Size))
                    {
                        ++Peer.Stats.ReceiveBackPressure;
                        break;
                    }
                    FNetworkEvent Event;
                    Event.Type = ENetworkEvent::Message;
                    Event.Connection = {It->first};
                    Event.Remote = Peer.Remote;
                    Event.Payload.assign(Start + HeaderBytes, Start + HeaderBytes + Size);
                    Publish(std::move(Event));
                    ++Peer.Stats.MessagesReceived;
                }
                else ++Peer.Stats.HeartbeatsReceived;
                Peer.Consumed += HeaderBytes + Size;
                ++N;
                continue;
            }
        }
        if (ReadOnce) break;
        if (!Room())
        {
            ++Peer.Stats.ReceiveBackPressure;
            break;
        }
        const auto Capacity = std::min(Config.BytesPerConnectionPerPump,
                                       Config.MaxMessageBytes + HeaderBytes - Available);
        const auto Result = Peer.Socket.Receive(std::span(Scratch).first(Capacity));
        if (Result.Error == EError::WouldBlock)
        {
            // Inbox pressure and a local framing budget are not evidence
            // that the remote timed out. Probe the socket before deciding.
            if (Due(Now, Peer.LastReceived, Config.IdleTimeout))
            {
                Retire(It, EDisconnectReason::Timeout);
                return false;
            }
            break;
        }
        if (Result.Error != EError::None)
        {
            auto Reason = EDisconnectReason::SocketError;
            if (Result.Error == EError::Closed)
                Reason = Available ? EDisconnectReason::InvalidFrame : EDisconnectReason::Remote;
            Retire(It, Reason, Result.Error);
            return false;
        }
        if (Peer.Consumed)
        {
            if (Available) std::memmove(Input.data(), Input.data() + Peer.Consumed, Available);
            Input.resize(Available);
            Peer.Consumed = 0;
        }
        Input.insert(Input.end(), Scratch.data(), Scratch.data() + Result.Bytes);
        Peer.LastReceived = Now;
        Peer.Stats.BytesReceived += Result.Bytes;
        ReadOnce = true;
    }
    Peer.Stats.BufferedReceiveBytes = Input.size() - Peer.Consumed;
    return true;
}

void FEndpoint::Visit(FPeerIt It, FTime Now)
{
    auto& Peer = It->second;
    if (!Peer.Stats.Connected)
    {
        if (Peer.Connecting)
        {
            const auto Error = Peer.Socket.FinishConnect();
            if (Error == EError::WouldBlock)
            {
                if (Due(Now, Peer.LastReceived, Config.ConnectTimeout)) Retire(It, EDisconnectReason::Timeout);
                return;
            }
            if (Error != EError::None)
            {
                Retire(It, EDisconnectReason::SocketError, Error);
                return;
            }
            Peer.Connecting = false;
        }
        if (!Room()) return;
        const auto Error = Peer.Socket.SetNoDelay(true);
        if (Error != EError::None)
        {
            Retire(It, EDisconnectReason::SocketError, Error);
            return;
        }
        Peer.Stats.Connected = true;
        Peer.LastSent = Peer.LastReceived = Now;
        FNetworkEvent Event;
        Event.Type = ENetworkEvent::Connected;
        Event.Connection = {It->first};
        Event.Remote = Peer.Remote;
        Publish(std::move(Event));
    }

    if (!Read(It, Now)) return;
    const auto SendTime = FClock::now();
    Expire(Peer, SendTime);
    const auto Error = Write(Peer, SendTime);
    if (Error != EError::None && Error != EError::WouldBlock)
        Retire(It, EDisconnectReason::SocketError, Error);
}
} // namespace Maho::NetworkPrivate
