#include "NetworkNative.h"
#include <algorithm>
#include <atomic>
#include <climits>

namespace Maho::HAL
{
using namespace Net;
using namespace std::chrono;

struct FSocketWaiter::FImpl
{
    FNetworkLease Lease;
    FNativeSocket Reader, Writer;
    std::atomic<bool> Pending{false};
    std::vector<FPoll> Descriptors;

    E OpenPair() noexcept
    {
#if MAHO_PLATFORM_WINDOWS
        // WSAPoll requires sockets. Restrict the private pair to loopback,
        // with both endpoints connected to discard unrelated datagrams.
        FAddress readAddress, writeAddress;
        const auto bind = [](FNativeSocket& socket, FAddress& address) {
            if (const auto status = socket.Open(EIPFamily::IPv4, ESocketType::UDP); status != E::None)
                return status;
            address.Set(FEndpoint::Loopback(EIPFamily::IPv4));
            if (::bind(socket.Handle, address.Data(), address.Length) != 0 ||
                ::getsockname(socket.Handle, address.Data(), &address.Length) != 0)
                return Error();
            return E::None;
        };
        if (const auto status = bind(Reader, readAddress); status != E::None) return status;
        if (const auto status = bind(Writer, writeAddress); status != E::None) return status;
        if (::connect(Reader.Handle, writeAddress.Data(), writeAddress.Length) != 0 ||
            ::connect(Writer.Handle, readAddress.Data(), readAddress.Length) != 0)
            return Error();
#else
        int pair[2];
        if (::socketpair(AF_UNIX, SOCK_DGRAM | CreateFlags, 0, pair) != 0)
            return Error();
        Reader.Handle = pair[0];
        Writer.Handle = pair[1];
        if (const auto status = Reader.Configure(); status != E::None) return status;
        if (const auto status = Writer.Configure(); status != E::None) return status;
#endif
        return E::None;
    }
};

FSocketWaiter::~FSocketWaiter() { Close(); }
void FSocketWaiter::Close() noexcept { delete std::exchange(Impl, nullptr); }

ESocketError FSocketWaiter::Open() noexcept
{
    if (Impl) return E::InvalidState;
    std::unique_ptr<FImpl> waiter(new (std::nothrow) FImpl);
    if (!waiter) return E::ResourceExhausted;
    if (waiter->Lease.Status != E::None) return waiter->Lease.Status;
    if (const auto status = waiter->OpenPair(); status != E::None) return status;
    Impl = waiter.release();
    return E::None;
}

ESocketError FSocketWaiter::Wake() noexcept
{
    if (!Impl) return E::InvalidState;
    if (Impl->Pending.exchange(true)) return E::None;
    // The atomic request is authoritative. The byte only shortens poll,
    // and may arrive after a zero-time wait consumed the request.
    if (::send(Impl->Writer.Handle, "!", 1, SendFlags) < 0)
        return Error();
    return E::None;
}

ESocketError FSocketWaiter::Wait(std::span<FSocketWait> sockets, milliseconds timeout, bool& woke) noexcept
{
    woke = false;
    if (timeout.count() < 0 || timeout.count() > INT_MAX || sockets.size() >= INT_MAX)
        return E::InvalidArgument;
    const auto deadline = steady_clock::now() + timeout;
    for (auto& entry : sockets)
        entry.Readable = entry.Writable = entry.Error = false;
    if (!Impl) return E::InvalidState;
    auto& fds = Impl->Descriptors;
    try { fds.resize(sockets.size() + 1); }
    catch (...) { return E::ResourceExhausted; }
    fds[0] = {Impl->Reader.Handle, POLLIN, 0};
    for (std::size_t i = 0; i < sockets.size(); ++i)
    {
        const auto& entry = sockets[i];
        if (!entry.Socket || !entry.Socket->IsOpen() || (!entry.Read && !entry.Write))
            return E::InvalidArgument;
        const auto events = static_cast<short>((entry.Read ? POLLIN : 0) | (entry.Write ? POLLOUT : 0));
        fds[i + 1] = {entry.Socket->Impl->Native.Handle, events, 0};
    }

    constexpr int errors = POLLERR | POLLHUP | POLLNVAL;
    do
    {
        // Bound the fallback if a wake byte is lost, e.g. a dropped loopback
        // datagram. Interrupted or stale notifications never restart timeout.
        const auto left = ceil<milliseconds>(deadline - steady_clock::now());
        const int ms = Impl->Pending.load() ? 0 : static_cast<int>(std::clamp(left.count(),
            milliseconds::rep{0}, milliseconds::rep{250}));
        const int count = Poll(fds.data(), fds.size(), ms);
        if (count < 0)
        {
            const auto status = Error();
            if (status != E::WouldBlock) return status;
            continue;
        }
        if (fds[0].revents & errors) return E::Failed;
        if (fds[0].revents & POLLIN)
        {
            char byte;
            if (::recv(Impl->Reader.Handle, &byte, 1, 0) < 0)
            {
                const auto status = Error();
                if (status != E::WouldBlock) return status;
            }
        }
        woke = Impl->Pending.exchange(false);
        if (count <= (fds[0].revents ? 1 : 0) && !woke)
            continue;
        for (std::size_t i = 0; i < sockets.size(); ++i)
        {
            auto& entry = sockets[i];
            const auto flags = fds[i + 1].revents;
            entry.Readable = entry.Read && (flags & POLLIN);
            entry.Writable = entry.Write && (flags & POLLOUT);
            entry.Error = (flags & errors) != 0;
        }
        return E::None;
    } while (steady_clock::now() < deadline);
    return E::TimedOut;
}
} // namespace Maho::HAL
