#pragma once

#include <Core/Base/Export.h>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::HAL
{
enum class EIPFamily { IPv4, IPv6 };
enum class ESocketType { TCP, UDP };
enum class ESocketError
{
    None, WouldBlock, Closed, Truncated, MessageTooLarge,
    InvalidArgument, InvalidState, AddressInUse, AddressUnavailable,
    ConnectionRefused, ConnectionReset, Unreachable, TimedOut,
    PermissionDenied, Unsupported, ResourceExhausted, NameNotFound, Failed
};

// Network-order address bytes, host-order port and IPv6 interface index.
// IPv4 uses the first four bytes. Unused fields must be zero.
struct FEndpoint
{
    EIPFamily Family = EIPFamily::IPv4;
    std::array<std::uint8_t, 16> Address{};
    std::uint16_t Port = 0;
    std::uint32_t ScopeId = 0;

    bool operator==(const FEndpoint&) const = default;
    static constexpr FEndpoint Any(EIPFamily family, std::uint16_t port = 0) noexcept
    {
        return {family, {}, port};
    }
    static constexpr FEndpoint Loopback(EIPFamily family, std::uint16_t port = 0) noexcept
    {
        auto endpoint = Any(family, port);
        if (family == EIPFamily::IPv4)
            endpoint.Address[0] = 127;
        endpoint.Address[family == EIPFamily::IPv4 ? 3 : 15] = 1;
        return endpoint;
    }
};

// Numeric addresses only, without brackets or port. Optional IPv6 %index.
[[nodiscard]] CORE_API ESocketError ParseAddress(std::string_view address, std::uint16_t port,
                                                 FEndpoint& out) noexcept;
[[nodiscard]] CORE_API ESocketError FormatAddress(const FEndpoint& endpoint, std::string& out) noexcept;
// Synchronous system lookup (may block), ASCII host or numeric address.
// Replaces out on success only. No background tasks or callbacks.
[[nodiscard]] CORE_API ESocketError ResolveEndpoints(std::string_view host, std::uint16_t port,
                                                      std::vector<FEndpoint>& out) noexcept;

struct FSocketResult
{
    ESocketError Error = ESocketError::None;
    std::size_t Bytes = 0;
};

// Exclusive owner. Serialize all access including moves, Close and waits.
// Open and Accept require a closed destination. All sockets are nonblocking.
class CORE_API FSocket
{
public:
    FSocket() = default;
    ~FSocket();
    FSocket(FSocket&& other) noexcept;
    FSocket& operator=(FSocket&& other) noexcept;
    FSocket(const FSocket&) = delete;
    FSocket& operator=(const FSocket&) = delete;

    [[nodiscard]] ESocketError Open(EIPFamily family, ESocketType type) noexcept;
    [[nodiscard]] bool IsOpen() const noexcept { return Impl != nullptr; }
    void Close() noexcept;
    [[nodiscard]] ESocketError Bind(const FEndpoint& local) noexcept;
    [[nodiscard]] ESocketError LocalEndpoint(FEndpoint& out) const noexcept;

    // TCP. Connect returns None or WouldBlock for a valid attempt. In the
    // latter case poll FinishConnect until terminal. Close on terminal failure.
    [[nodiscard]] ESocketError Listen(int backlog) noexcept;
    [[nodiscard]] ESocketError Accept(FSocket& out, FEndpoint& peer) noexcept;
    [[nodiscard]] ESocketError Connect(const FEndpoint& remote) noexcept;
    [[nodiscard]] ESocketError FinishConnect() noexcept;
    [[nodiscard]] ESocketError SetNoDelay(bool enabled) noexcept;
    [[nodiscard]] ESocketError ShutdownWrite() noexcept;
    // Require nonempty buffers. Partial transfers are normal. Receive returns
    // Closed on orderly EOF, the write half may still be available.
    [[nodiscard]] FSocketResult Send(std::span<const std::byte> bytes) noexcept;
    [[nodiscard]] FSocketResult Receive(std::span<std::byte> bytes) noexcept;

    // UDP. Empty datagrams are valid. ReceiveFrom needs a nonempty buffer.
    // Truncated consumes the whole datagram and returns the copied prefix
    // length and sender. No bytes are transferred on other errors.
    [[nodiscard]] FSocketResult SendTo(std::span<const std::byte> bytes, const FEndpoint& remote) noexcept;
    [[nodiscard]] FSocketResult ReceiveFrom(std::span<std::byte> bytes, FEndpoint& peer) noexcept;

private:
    friend class FSocketWaiter;
    struct FImpl;
    FImpl* Impl = nullptr;
};

struct FSocketWait
{
    const FSocket* Socket = nullptr;
    bool Read = false, Write = false;
    bool Readable = false, Writable = false, Error = false;
};

// One waiter thread. Only Wake may race with Wait and other Wake calls.
// Keep the waiter and all watched sockets alive until those calls return.
// Wake requests coalesce and may precede Wait. Close after joining callers.
class CORE_API FSocketWaiter
{
public:
    FSocketWaiter() = default;
    ~FSocketWaiter();
    FSocketWaiter(const FSocketWaiter&) = delete;
    FSocketWaiter& operator=(const FSocketWaiter&) = delete;

    [[nodiscard]] ESocketError Open() noexcept;
    [[nodiscard]] bool IsOpen() const noexcept { return Impl != nullptr; }
    void Close() noexcept;
    [[nodiscard]] ESocketError Wake() noexcept;
    // Timeout in [0, INT_MAX] ms. Zero polls. TimedOut means no event.
    // Check Error as well as Readable/Writable. A hang-up may have unread
    // data. Always retry the I/O or FinishConnect for the actual result.
    [[nodiscard]] ESocketError Wait(std::span<FSocketWait> sockets, std::chrono::milliseconds timeout,
                                    bool& woke) noexcept;

private:
    struct FImpl;
    FImpl* Impl = nullptr;
};
} // namespace Maho::HAL
