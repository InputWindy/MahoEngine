#pragma once

#include <Core/HAL/Network.h>
#include <Core/Base/Platform.h>
#include <memory>
#include <new>
#include <utility>

#if MAHO_PLATFORM_WINDOWS
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#else
#  include <arpa/inet.h>
#  include <cerrno>
#  include <fcntl.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

namespace Maho::HAL::Net
{
using E = ESocketError;

#if MAHO_PLATFORM_WINDOWS
using FHandle = SOCKET;
using FLength = int;
using FPoll = WSAPOLLFD;
constexpr FHandle Invalid = INVALID_SOCKET;
constexpr int WriteHalf = SD_SEND;
inline int LastError() noexcept { return ::WSAGetLastError(); }
inline int Poll(FPoll* fds, std::size_t count, int ms) noexcept
{
    return ::WSAPoll(fds, static_cast<ULONG>(count), ms);
}
#else
using FHandle = int;
using FLength = socklen_t;
using FPoll = pollfd;
constexpr FHandle Invalid = -1;
constexpr int WriteHalf = SHUT_WR;
inline int LastError() noexcept { return errno; }
inline int Poll(FPoll* fds, std::size_t count, int ms) noexcept
{
    return ::poll(fds, static_cast<nfds_t>(count), ms);
}
#endif

#if MAHO_PLATFORM_LINUX || MAHO_PLATFORM_ANDROID
constexpr int SendFlags = MSG_NOSIGNAL;
constexpr int CreateFlags = SOCK_CLOEXEC | SOCK_NONBLOCK;
#else
constexpr int SendFlags = 0;
constexpr int CreateFlags = 0;
#endif

E Map(int error) noexcept;
inline E Error() noexcept { return Map(LastError()); }

// Each system lookup or socket lifetime owns a matching Winsock reference.
// No global initializer/destructor and no interaction with DllMain.
struct FNetworkLease
{
    FNetworkLease() noexcept;
    ~FNetworkLease();
    FNetworkLease(const FNetworkLease&) = delete;
    FNetworkLease& operator=(const FNetworkLease&) = delete;

    E Status = E::None;
};

struct FNativeSocket
{
    FNativeSocket() = default;
    ~FNativeSocket()
    {
        if (Handle != Invalid)
        {
#if MAHO_PLATFORM_WINDOWS
            ::closesocket(Handle);
#else
            ::close(Handle);
#endif
        }
    }
    FNativeSocket(const FNativeSocket&) = delete;
    FNativeSocket& operator=(const FNativeSocket&) = delete;

    E Open(EIPFamily family, ESocketType type) noexcept;
    E Configure() const noexcept;
    FHandle Handle = Invalid;
};

struct FAddress
{
    sockaddr_storage Storage{};
    FLength Length = sizeof(Storage);
    sockaddr* Data() noexcept { return reinterpret_cast<sockaddr*>(&Storage); }
    bool Set(const FEndpoint& endpoint) noexcept;
    bool Get(FEndpoint& out) noexcept;
};

enum class EState { Fresh, Bound, Listening, Connecting, Connected, Failed };
} // namespace Maho::HAL::Net

namespace Maho::HAL
{
struct FSocket::FImpl
{
    Net::FNetworkLease Lease;
    Net::FNativeSocket Native;
    EIPFamily Family = EIPFamily::IPv4;
    ESocketType Type = ESocketType::TCP;
    Net::EState State = Net::EState::Fresh;
    ESocketError Failure = ESocketError::None;
    bool WriteClosed = false;

    ESocketError Complete(ESocketError error) noexcept;
};
} // namespace Maho::HAL
