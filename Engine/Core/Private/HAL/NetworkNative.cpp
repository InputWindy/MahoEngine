#include "NetworkNative.h"
#include <algorithm>
#include <charconv>
#include <cstring>

namespace Maho::HAL::Net
{
#if MAHO_PLATFORM_WINDOWS
#  define MAHO_SOCKET_CODE(code) WSA##code
#else
#  define MAHO_SOCKET_CODE(code) code
#endif

E Map(int error) noexcept
{
    switch (error)
    {
    case 0: return E::None;
    case MAHO_SOCKET_CODE(EINTR):
    case MAHO_SOCKET_CODE(EALREADY):
    case MAHO_SOCKET_CODE(EINPROGRESS):
    case MAHO_SOCKET_CODE(EWOULDBLOCK): return E::WouldBlock;
    case MAHO_SOCKET_CODE(EMSGSIZE): return E::MessageTooLarge;
    case MAHO_SOCKET_CODE(EINVAL): return E::InvalidArgument;
    case MAHO_SOCKET_CODE(ENOTSOCK):
    case MAHO_SOCKET_CODE(EISCONN):
    case MAHO_SOCKET_CODE(ENOTCONN): return E::InvalidState;
    case MAHO_SOCKET_CODE(EADDRINUSE): return E::AddressInUse;
    case MAHO_SOCKET_CODE(EADDRNOTAVAIL): return E::AddressUnavailable;
    case MAHO_SOCKET_CODE(ECONNREFUSED): return E::ConnectionRefused;
    case MAHO_SOCKET_CODE(ECONNABORTED):
    case MAHO_SOCKET_CODE(ENETRESET):
    case MAHO_SOCKET_CODE(ECONNRESET): return E::ConnectionReset;
    case MAHO_SOCKET_CODE(ENETDOWN):
    case MAHO_SOCKET_CODE(ENETUNREACH):
    case MAHO_SOCKET_CODE(EHOSTUNREACH): return E::Unreachable;
    case MAHO_SOCKET_CODE(ETIMEDOUT): return E::TimedOut;
    case MAHO_SOCKET_CODE(EACCES): return E::PermissionDenied;
    case MAHO_SOCKET_CODE(EPROTONOSUPPORT):
    case MAHO_SOCKET_CODE(EOPNOTSUPP):
    case MAHO_SOCKET_CODE(ENOPROTOOPT):
    case MAHO_SOCKET_CODE(EAFNOSUPPORT): return E::Unsupported;
    case MAHO_SOCKET_CODE(EMFILE):
    case MAHO_SOCKET_CODE(ENOBUFS): return E::ResourceExhausted;
    case MAHO_SOCKET_CODE(ESHUTDOWN): return E::Closed;
#if MAHO_PLATFORM_WINDOWS
    case WSA_NOT_ENOUGH_MEMORY: return E::ResourceExhausted;
    case WSAVERNOTSUPPORTED: return E::Unsupported;
    case WSASYSNOTREADY: return E::Unreachable;
#else
#  if EAGAIN != EWOULDBLOCK
    case EAGAIN: return E::WouldBlock;
#  endif
    case EPERM: return E::PermissionDenied;
    case ENFILE:
    case ENOMEM: return E::ResourceExhausted;
    case EPIPE: return E::Closed;
#endif
    default: return E::Failed;
    }
}
#undef MAHO_SOCKET_CODE

FNetworkLease::FNetworkLease() noexcept
{
#if MAHO_PLATFORM_WINDOWS
    WSADATA data{};
    Status = Map(::WSAStartup(MAKEWORD(2, 2), &data));
#endif
}

FNetworkLease::~FNetworkLease()
{
#if MAHO_PLATFORM_WINDOWS
    if (Status == E::None)
        ::WSACleanup();
#endif
}

E FNativeSocket::Configure() const noexcept
{
#if MAHO_PLATFORM_WINDOWS
    if (!::SetHandleInformation(reinterpret_cast<HANDLE>(Handle), HANDLE_FLAG_INHERIT, 0))
        return E::Failed;
    u_long mode = 1;
    if (::ioctlsocket(Handle, FIONBIO, &mode) != 0)
        return Error();
#elif MAHO_PLATFORM_MACOS || MAHO_PLATFORM_IOS
    const int flags = ::fcntl(Handle, F_GETFL);
    if (flags < 0 || ::fcntl(Handle, F_SETFL, flags | O_NONBLOCK) < 0 ||
        ::fcntl(Handle, F_SETFD, FD_CLOEXEC) < 0)
        return Error();
    const int enabled = 1;
    if (::setsockopt(Handle, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) != 0)
        return Error();
#endif
    return E::None;
}

E FNativeSocket::Open(EIPFamily family, ESocketType type) noexcept
{
    const int af = family == EIPFamily::IPv4 ? AF_INET : AF_INET6;
    const int mode = type == ESocketType::TCP ? SOCK_STREAM : SOCK_DGRAM;
#if MAHO_PLATFORM_WINDOWS
    Handle = ::WSASocketW(af, mode, 0, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
#else
    Handle = ::socket(af, mode | CreateFlags, 0);
#endif
    if (Handle == Invalid)
        return Error();
    const int enabled = 1;
    if (af == AF_INET6 && ::setsockopt(Handle, IPPROTO_IPV6, IPV6_V6ONLY,
            reinterpret_cast<const char*>(&enabled), sizeof(enabled)) != 0)
        return Error();
    return Configure();
}

bool FAddress::Set(const FEndpoint& endpoint) noexcept
{
    if (endpoint.Family == EIPFamily::IPv4)
    {
        if (endpoint.ScopeId || std::any_of(endpoint.Address.begin() + 4, endpoint.Address.end(),
                                            [](auto value) { return value != 0; }))
            return false;
        sockaddr_in addr{};
#if MAHO_PLATFORM_MACOS || MAHO_PLATFORM_IOS
        addr.sin_len = sizeof(addr);
#endif
        addr.sin_family = AF_INET;
        addr.sin_port = htons(endpoint.Port);
        std::memcpy(&addr.sin_addr, endpoint.Address.data(), sizeof(addr.sin_addr));
        Length = sizeof(addr);
        std::memcpy(&Storage, &addr, sizeof(addr));
        return true;
    }
    if (endpoint.Family != EIPFamily::IPv6)
        return false;
    sockaddr_in6 addr{};
#if MAHO_PLATFORM_MACOS || MAHO_PLATFORM_IOS
    addr.sin6_len = sizeof(addr);
#endif
    addr.sin6_family = AF_INET6;
    addr.sin6_port = htons(endpoint.Port);
    addr.sin6_scope_id = endpoint.ScopeId;
    std::memcpy(&addr.sin6_addr, endpoint.Address.data(), sizeof(addr.sin6_addr));
    Length = sizeof(addr);
    std::memcpy(&Storage, &addr, sizeof(addr));
    return true;
}

static bool Decode(const sockaddr* src, std::size_t length, FEndpoint& out) noexcept
{
    if (src->sa_family == AF_INET && length >= sizeof(sockaddr_in))
    {
        sockaddr_in addr;
        std::memcpy(&addr, src, sizeof(addr));
        out = FEndpoint::Any(EIPFamily::IPv4, ntohs(addr.sin_port));
        std::memcpy(out.Address.data(), &addr.sin_addr, sizeof(addr.sin_addr));
        return true;
    }
    if (src->sa_family == AF_INET6 && length >= sizeof(sockaddr_in6))
    {
        sockaddr_in6 addr;
        std::memcpy(&addr, src, sizeof(addr));
        out = FEndpoint::Any(EIPFamily::IPv6, ntohs(addr.sin6_port));
        out.ScopeId = addr.sin6_scope_id;
        std::memcpy(out.Address.data(), &addr.sin6_addr, sizeof(addr.sin6_addr));
        return true;
    }
    return false;
}

bool FAddress::Get(FEndpoint& out) noexcept
{
    return Decode(Data(), static_cast<std::size_t>(Length), out);
}
} // namespace Maho::HAL::Net

namespace Maho::HAL
{
using namespace Net;

ESocketError ParseAddress(std::string_view address, std::uint16_t port, FEndpoint& out) noexcept
{
    if (address.empty() || address.size() > INET6_ADDRSTRLEN + 10 || address.find('\0') != address.npos)
        return E::InvalidArgument;
    const bool v6 = address.find(':') != address.npos;
    auto result = FEndpoint::Any(v6 ? EIPFamily::IPv6 : EIPFamily::IPv4, port);
    if (const auto separator = address.find('%'); separator != address.npos)
    {
        if (!v6)
            return E::InvalidArgument;
        const auto index = address.substr(separator + 1);
        const auto end = index.data() + index.size();
        const auto parsed = std::from_chars(index.data(), end, result.ScopeId);
        if (parsed.ec != std::errc{} || parsed.ptr != end)
            return E::InvalidArgument;
        address = address.substr(0, separator);
    }
    char text[INET6_ADDRSTRLEN]{};
    if (address.size() >= sizeof(text))
        return E::InvalidArgument;
    std::memcpy(text, address.data(), address.size());
    in6_addr bytes{};
    if (::inet_pton(v6 ? AF_INET6 : AF_INET, text, &bytes) != 1)
        return E::InvalidArgument;
    std::memcpy(result.Address.data(), &bytes, v6 ? sizeof(in6_addr) : sizeof(in_addr));
    out = result;
    return E::None;
}

ESocketError FormatAddress(const FEndpoint& endpoint, std::string& out) noexcept
{
    FAddress checked;
    if (!checked.Set(endpoint))
        return E::InvalidArgument;
    char text[INET6_ADDRSTRLEN]{};
    in6_addr bytes{};
    std::memcpy(&bytes, endpoint.Address.data(), sizeof(bytes));
    if (!::inet_ntop(endpoint.Family == EIPFamily::IPv4 ? AF_INET : AF_INET6, &bytes, text, sizeof(text)))
        return Error();
    try
    {
        std::string address(text);
        if (endpoint.ScopeId)
            address += '%' + std::to_string(endpoint.ScopeId);
        out.swap(address);
        return E::None;
    }
    catch (...) { return E::ResourceExhausted; }
}

ESocketError ResolveEndpoints(std::string_view host, std::uint16_t port, std::vector<FEndpoint>& out) noexcept
{
    if (host.empty() || host.size() > 254 ||
        std::any_of(host.begin(), host.end(), [](unsigned char c) { return c <= 32 || c >= 127; }))
        return E::InvalidArgument;
    try
    {
        std::vector<FEndpoint> result;
        FEndpoint endpoint;
        if (ParseAddress(host, port, endpoint) == E::None)
            result.push_back(endpoint);
        else
        {
            if (host.find_first_of(":%[]/\\") != host.npos)
                return E::InvalidArgument;
            FNetworkLease lease;
            if (lease.Status != E::None)
                return lease.Status;
            addrinfo hints{};
            hints.ai_family = AF_UNSPEC;
            hints.ai_socktype = SOCK_STREAM;
            addrinfo* list = nullptr;
            const std::string name(host);
            const auto status = ::getaddrinfo(name.c_str(), nullptr, &hints, &list);
            if (status != 0)
            {
                if (status == EAI_NONAME) return E::NameNotFound;
                if (status == EAI_AGAIN) return E::WouldBlock;
                if (status == EAI_MEMORY) return E::ResourceExhausted;
                if (status == EAI_FAMILY) return E::Unsupported;
#if MAHO_PLATFORM_WINDOWS
                return Map(status);
#else
                return status == EAI_SYSTEM ? Error() : E::Failed;
#endif
            }
            const std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> owner(list, &::freeaddrinfo);
            for (auto* entry = list; entry; entry = entry->ai_next)
            {
                if (!entry->ai_addr || !Decode(entry->ai_addr, entry->ai_addrlen, endpoint))
                    continue;
                endpoint.Port = port;
                if (std::find(result.begin(), result.end(), endpoint) == result.end())
                    result.push_back(endpoint);
            }
        }
        if (result.empty())
            return E::NameNotFound;
        out.swap(result);
        return E::None;
    }
    catch (...) { return E::ResourceExhausted; }
}
} // namespace Maho::HAL
