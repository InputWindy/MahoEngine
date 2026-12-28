#include "NetworkNative.h"
#include <algorithm>
#include <climits>

namespace Maho::HAL
{
using namespace Net;

FSocket::~FSocket() { Close(); }
FSocket::FSocket(FSocket&& other) noexcept : Impl(std::exchange(other.Impl, nullptr)) {}
FSocket& FSocket::operator=(FSocket&& other) noexcept
{
    if (this != &other)
    {
        Close();
        Impl = std::exchange(other.Impl, nullptr);
    }
    return *this;
}

void FSocket::Close() noexcept { delete std::exchange(Impl, nullptr); }

ESocketError FSocket::Open(EIPFamily family, ESocketType type) noexcept
{
    if (Impl) return E::InvalidState;
    if ((family != EIPFamily::IPv4 && family != EIPFamily::IPv6) ||
        (type != ESocketType::TCP && type != ESocketType::UDP))
        return E::InvalidArgument;
    std::unique_ptr<FImpl> socket(new (std::nothrow) FImpl);
    if (!socket) return E::ResourceExhausted;
    if (socket->Lease.Status != E::None) return socket->Lease.Status;
    if (const auto status = socket->Native.Open(family, type); status != E::None)
        return status;
    socket->Family = family;
    socket->Type = type;
    Impl = socket.release();
    return E::None;
}

ESocketError FSocket::Bind(const FEndpoint& local) noexcept
{
    if (!Impl || Impl->State != EState::Fresh) return E::InvalidState;
    FAddress address;
    if (Impl->Family != local.Family || !address.Set(local)) return E::InvalidArgument;
    if (::bind(Impl->Native.Handle, address.Data(), address.Length) != 0)
        return Error();
    Impl->State = EState::Bound;
    return E::None;
}

ESocketError FSocket::LocalEndpoint(FEndpoint& out) const noexcept
{
    if (!Impl || Impl->State == EState::Fresh || Impl->State == EState::Failed)
        return E::InvalidState;
    FAddress address;
    if (::getsockname(Impl->Native.Handle, address.Data(), &address.Length) != 0)
        return Error();
    return address.Get(out) ? E::None : E::Failed;
}

ESocketError FSocket::Listen(int backlog) noexcept
{
    if (!Impl || Impl->Type != ESocketType::TCP || Impl->State != EState::Bound)
        return E::InvalidState;
    if (backlog < 1) return E::InvalidArgument;
    if (::listen(Impl->Native.Handle, backlog) != 0)
        return Error();
    Impl->State = EState::Listening;
    return E::None;
}

ESocketError FSocket::Accept(FSocket& out, FEndpoint& peer) noexcept
{
    if (!Impl || Impl->State != EState::Listening || out.IsOpen()) return E::InvalidState;
    FAddress address;
    FNativeSocket accepted;
#if MAHO_PLATFORM_LINUX || MAHO_PLATFORM_ANDROID
    accepted.Handle = ::accept4(Impl->Native.Handle, address.Data(), &address.Length, CreateFlags);
#else
    accepted.Handle = ::accept(Impl->Native.Handle, address.Data(), &address.Length);
#endif
    if (accepted.Handle == Invalid) return Error();
    if (const auto status = accepted.Configure(); status != E::None) return status;

    std::unique_ptr<FImpl> socket(new (std::nothrow) FImpl);
    if (!socket) return E::ResourceExhausted;
    if (socket->Lease.Status != E::None) return socket->Lease.Status;
    if (!address.Get(peer)) return E::Failed;
    socket->Family = Impl->Family;
    socket->State = EState::Connected;
    socket->Native.Handle = std::exchange(accepted.Handle, Invalid);
    out.Impl = socket.release();
    return E::None;
}

ESocketError FSocket::FImpl::Complete(ESocketError error) noexcept
{
    Failure = error;
    State = error == E::WouldBlock ? EState::Connecting : error == E::None ? EState::Connected : EState::Failed;
    return error;
}

ESocketError FSocket::Connect(const FEndpoint& remote) noexcept
{
    if (!Impl || Impl->Type != ESocketType::TCP ||
        (Impl->State != EState::Fresh && Impl->State != EState::Bound))
        return E::InvalidState;
    FAddress address;
    if (remote.Port == 0 || remote.Family != Impl->Family || !address.Set(remote))
        return E::InvalidArgument;
    const int rc = ::connect(Impl->Native.Handle, address.Data(), address.Length);
    return Impl->Complete(rc == 0 ? E::None : Error());
}

ESocketError FSocket::FinishConnect() noexcept
{
    if (!Impl) return E::InvalidState;
    if (Impl->State == EState::Connected) return E::None;
    if (Impl->State == EState::Failed) return Impl->Failure;
    if (Impl->State != EState::Connecting) return E::InvalidState;

    // SO_ERROR alone can be zero while a connect is still pending and reads
    // clear it. Check readiness first and remember the terminal result.
    const auto handle = Impl->Native.Handle;
#if MAHO_PLATFORM_WINDOWS
    fd_set ready{}, failed{};
    FD_SET(handle, &ready);
    FD_SET(handle, &failed);
    timeval now{};
    const int rc = ::select(0, nullptr, &ready, &failed, &now);
#else
    FPoll entry{handle, POLLOUT, 0};
    const int rc = Poll(&entry, 1, 0);
#endif
    if (rc == 0) return E::WouldBlock;
    if (rc < 0) return Impl->Complete(Error());
    int error = 0;
    FLength length = sizeof(error);
    if (::getsockopt(handle, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &length) != 0)
        return Impl->Complete(Error());
    if (error != 0) return Impl->Complete(Map(error));
#if MAHO_PLATFORM_WINDOWS
    if (!FD_ISSET(handle, &ready)) return Impl->Complete(E::Failed);
#else
    if (!(entry.revents & POLLOUT)) return Impl->Complete(E::Failed);
#endif
    return Impl->Complete(E::None);
}

ESocketError FSocket::SetNoDelay(bool enabled) noexcept
{
    if (!Impl || Impl->Type != ESocketType::TCP) return E::InvalidState;
    const int flag = enabled ? 1 : 0;
    if (::setsockopt(Impl->Native.Handle, IPPROTO_TCP, TCP_NODELAY,
                     reinterpret_cast<const char*>(&flag), sizeof(flag)) != 0)
        return Error();
    return E::None;
}

ESocketError FSocket::ShutdownWrite() noexcept
{
    if (!Impl || Impl->State != EState::Connected) return E::InvalidState;
    if (Impl->WriteClosed) return E::None;
    if (::shutdown(Impl->Native.Handle, WriteHalf) != 0) return Error();
    Impl->WriteClosed = true;
    return E::None;
}

static int TransferSize(std::size_t size) noexcept
{
    return static_cast<int>(std::min<std::size_t>(size, INT_MAX));
}

FSocketResult FSocket::Send(std::span<const std::byte> bytes) noexcept
{
    if (!Impl || Impl->State != EState::Connected) return {E::InvalidState};
    if (Impl->WriteClosed) return {E::Closed};
    if (bytes.empty()) return {E::InvalidArgument};
    const auto count = ::send(Impl->Native.Handle, reinterpret_cast<const char*>(bytes.data()),
                              TransferSize(bytes.size()), SendFlags);
    if (count < 0) return {Error()};
    if (count == 0) return {E::Closed};
    return {E::None, static_cast<std::size_t>(count)};
}

FSocketResult FSocket::Receive(std::span<std::byte> bytes) noexcept
{
    if (!Impl || Impl->State != EState::Connected) return {E::InvalidState};
    if (bytes.empty()) return {E::InvalidArgument};
    const auto count = ::recv(Impl->Native.Handle, reinterpret_cast<char*>(bytes.data()),
                              TransferSize(bytes.size()), 0);
    if (count < 0) return {Error()};
    if (count == 0) return {E::Closed};
    return {E::None, static_cast<std::size_t>(count)};
}

FSocketResult FSocket::SendTo(std::span<const std::byte> bytes, const FEndpoint& remote) noexcept
{
    if (!Impl || Impl->Type != ESocketType::UDP) return {E::InvalidState};
    FAddress address;
    if (remote.Port == 0 || remote.Family != Impl->Family || !address.Set(remote))
        return {E::InvalidArgument};
    // No IPv6 jumbograms. The OS may impose smaller limits for a route.
    if (bytes.size() > (Impl->Family == EIPFamily::IPv4 ? 65507u : 65527u))
        return {E::MessageTooLarge};
    const auto* data = bytes.empty() ? "" : reinterpret_cast<const char*>(bytes.data());
    const auto count = ::sendto(Impl->Native.Handle, data, static_cast<int>(bytes.size()),
                                SendFlags, address.Data(), address.Length);
    if (count < 0) return {Error()};
    Impl->State = EState::Bound;
    if (static_cast<std::size_t>(count) != bytes.size()) return {E::Failed};
    return {E::None, bytes.size()};
}

FSocketResult FSocket::ReceiveFrom(std::span<std::byte> bytes, FEndpoint& peer) noexcept
{
    if (!Impl || Impl->Type != ESocketType::UDP || Impl->State != EState::Bound)
        return {E::InvalidState};
    if (bytes.empty()) return {E::InvalidArgument};
    FAddress address;
#if MAHO_PLATFORM_WINDOWS
    const auto count = ::recvfrom(Impl->Native.Handle, reinterpret_cast<char*>(bytes.data()),
                                  TransferSize(bytes.size()), 0, address.Data(), &address.Length);
    const bool truncated = count < 0 && LastError() == WSAEMSGSIZE;
    if (count < 0 && !truncated) return {Error()};
#else
    iovec buffer{bytes.data(), static_cast<std::size_t>(TransferSize(bytes.size()))};
    msghdr message{};
    message.msg_name = address.Data();
    message.msg_namelen = address.Length;
    message.msg_iov = &buffer;
    message.msg_iovlen = 1;
    const auto count = ::recvmsg(Impl->Native.Handle, &message, 0);
    if (count < 0) return {Error()};
    const bool truncated = (message.msg_flags & MSG_TRUNC) != 0;
    address.Length = message.msg_namelen;
#endif
    if (!address.Get(peer)) return {E::Failed};
    if (truncated) return {E::Truncated, bytes.size()};
    return {E::None, static_cast<std::size_t>(count)};
}
} // namespace Maho::HAL
