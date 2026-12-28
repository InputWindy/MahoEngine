#include <Core/HAL/Network.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <cstdio>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

using namespace Maho::HAL;
using namespace std::chrono_literals;
using namespace std::string_view_literals;
using E = ESocketError;

static_assert(!std::is_copy_constructible_v<FSocket> && std::is_nothrow_move_constructible_v<FSocket>);
static_assert(!std::is_copy_constructible_v<FSocketWaiter>);

namespace
{
void Check(bool ok, const char* expression, int line)
{
    if (ok) return;
    std::fprintf(stderr, "NetworkTests line %d failed: %s\n", line, expression);
    throw std::runtime_error("network test failure");
}
#define EXPECT(expr) Check((expr), #expr, __LINE__)
#define STATUS(expr, expected) do { const auto actual = (expr); \
    if (actual != (expected)) std::fprintf(stderr, "Socket error %d, expected %s\n", int(actual), #expected); \
    Check(actual == (expected), #expr, __LINE__); } while (false)

void Addresses()
{
    FEndpoint endpoint;
    for (const auto family : {EIPFamily::IPv4, EIPFamily::IPv6})
    {
        const auto loop = FEndpoint::Loopback(family, 65535);
        const auto host = family == EIPFamily::IPv4 ? "127.0.0.1" : "::1";
        STATUS(ParseAddress(host, 65535, endpoint), E::None);
        EXPECT(endpoint == loop);
        std::string formatted;
        STATUS(FormatAddress(endpoint, formatted), E::None);
        EXPECT(formatted == host);
        std::vector<FEndpoint> resolved;
        STATUS(ResolveEndpoints(host, 65535, resolved), E::None);
        EXPECT(resolved.size() == 1 && resolved.front() == loop);
    }
    STATUS(ParseAddress("::1%42", 5, endpoint), E::None);
    EXPECT(endpoint.ScopeId == 42 && endpoint.Port == 5);
    std::string formatted;
    STATUS(FormatAddress(endpoint, formatted), E::None);
    EXPECT(formatted == "::1%42");
    const auto saved = endpoint;
    for (const auto invalid : {""sv, "[::1]"sv, "::1%"sv, "::1%-1"sv, "::1%4294967296"sv,
                               "127.0.0.1%1"sv, "127.0.0.1:80"sv, "::1\0bad"sv, "localhost"sv})
    {
        STATUS(ParseAddress(invalid, 1, endpoint), E::InvalidArgument);
        EXPECT(endpoint == saved);
    }
    endpoint = FEndpoint::Loopback(EIPFamily::IPv4);
    endpoint.Address[4] = 1;
    STATUS(FormatAddress(endpoint, formatted), E::InvalidArgument);
    EXPECT(formatted == "::1%42");
    std::vector<FEndpoint> results{saved};
    STATUS(ResolveEndpoints("localhost\0bad"sv, 6, results), E::InvalidArgument);
    EXPECT(results.size() == 1 && results.front() == saved);
    STATUS(ResolveEndpoints("localhost", 6, results), E::None);
    EXPECT(!results.empty());
    for (const auto& entry : results)
        EXPECT(entry.Port == 6 && std::count(results.begin(), results.end(), entry) == 1);
}

void WakeAndTimeout()
{
    FSocketWaiter waiter;
    bool woke = false;
    STATUS(waiter.Wake(), E::InvalidState);
    STATUS(waiter.Wait({}, 0ms, woke), E::InvalidState);
    STATUS(waiter.Open(), E::None);
    STATUS(waiter.Open(), E::InvalidState);
    STATUS(waiter.Wait({}, -1ms, woke), E::InvalidArgument);
    STATUS(waiter.Wait({}, std::chrono::milliseconds{INT_MAX} + 1ms, woke), E::InvalidArgument);
    std::array entries{FSocketWait{}};
    STATUS(waiter.Wait(entries, 0ms, woke), E::InvalidArgument);
    const auto start = std::chrono::steady_clock::now();
    STATUS(waiter.Wait({}, 10ms, woke), E::TimedOut);
    EXPECT(!woke && std::chrono::steady_clock::now() - start >= 5ms);
    for (int i = 0; i < 10000; ++i)
        STATUS(waiter.Wake(), E::None);
    STATUS(waiter.Wait({}, 0ms, woke), E::None);
    EXPECT(woke);
    STATUS(waiter.Wait({}, 0ms, woke), E::TimedOut);
    EXPECT(!woke);
    // One producer and one blocking consumer. A stale notification from
    // an earlier cycle cannot take the place of a new request.
    std::atomic<unsigned> consumed{0};
    std::atomic<bool> stop{false};
    E status = E::None;
    std::thread producer([&] {
        std::this_thread::sleep_for(10ms);
        for (unsigned i = 0; i < 200; ++i)
        {
            while (consumed.load() != i)
            {
                if (stop.load()) return;
                std::this_thread::yield();
            }
            const auto result = waiter.Wake();
            if (result != E::None)
            {
                status = result;
                return;
            }
        }
    });
    for (unsigned i = 0; i < 200; ++i)
    {
        if (waiter.Wait({}, 2s, woke) != E::None || !woke) break;
        ++consumed;
    }
    stop = true;
    producer.join();
    EXPECT(status == E::None && consumed.load() == 200);
    STATUS(waiter.Wait({}, 5ms, woke), E::TimedOut);
    waiter.Close();
    waiter.Close();
    STATUS(waiter.Open(), E::None);
    STATUS(waiter.Wait({}, 0ms, woke), E::TimedOut);
}

void Readable(FSocketWaiter& waiter, const FSocket& socket)
{
    std::array interest{FSocketWait{&socket, true, false}};
    bool woke = false;
    STATUS(waiter.Wait(interest, 2s, woke), E::None);
    EXPECT(!woke && (interest[0].Readable || interest[0].Error));
}

void Datagram(EIPFamily family)
{
    FSocketWaiter waiter;
    STATUS(waiter.Open(), E::None);
    FSocket receiver, source;
    FEndpoint local, peer, sender;
    STATUS(receiver.Open(family, ESocketType::UDP), E::None);
    STATUS(receiver.Open(family, ESocketType::TCP), E::InvalidState);
    STATUS(receiver.LocalEndpoint(local), E::InvalidState);
    STATUS(receiver.Bind(FEndpoint::Loopback(family)), E::None);
    STATUS(receiver.Bind(FEndpoint::Loopback(family)), E::InvalidState);
    STATUS(receiver.LocalEndpoint(local), E::None);
    EXPECT(local.Port != 0 && local == FEndpoint::Loopback(family, local.Port));
    STATUS(receiver.Listen(4), E::InvalidState);
    STATUS(receiver.SetNoDelay(true), E::InvalidState);
    STATUS(source.Open(family, ESocketType::UDP), E::None);
    STATUS(source.Bind(local), E::AddressInUse);
    STATUS(source.Bind(FEndpoint::Loopback(family)), E::None);
    STATUS(source.LocalEndpoint(sender), E::None);
    FSocket moved(std::move(source));
    EXPECT(!source.IsOpen() && moved.IsOpen());
    const std::array data{std::byte{31}, std::byte{9}, std::byte{255}, std::byte{91}};
    std::array<std::byte, 4> buffer{};
    STATUS(receiver.ReceiveFrom(buffer, peer).Error, E::WouldBlock);
    STATUS(receiver.ReceiveFrom({}, peer).Error, E::InvalidArgument);
    STATUS(receiver.Send(data).Error, E::InvalidState);
    STATUS(moved.SendTo(data, FEndpoint::Loopback(family)).Error, E::InvalidArgument);
    const auto wrongFamily = family == EIPFamily::IPv4 ? EIPFamily::IPv6 : EIPFamily::IPv4;
    STATUS(moved.SendTo(data, FEndpoint::Loopback(wrongFamily, local.Port)).Error, E::InvalidArgument);
    std::vector<std::byte> oversized(65536);
    STATUS(moved.SendTo(oversized, local).Error, E::MessageTooLarge);
    STATUS(moved.SendTo({}, local).Error, E::None);
    Readable(waiter, receiver);
    const auto empty = receiver.ReceiveFrom(buffer, peer);
    EXPECT(empty.Error == E::None && empty.Bytes == 0 && peer == sender);
    peer = {};
    const auto first = moved.SendTo(data, local);
    EXPECT(first.Error == E::None && first.Bytes == data.size());
    Readable(waiter, receiver);
    STATUS(waiter.Wake(), E::None);
    std::array interest{FSocketWait{&receiver, true, false}};
    bool woke = false;
    STATUS(waiter.Wait(interest, 0ms, woke), E::None);
    EXPECT(woke && interest[0].Readable);
    const auto shortPacket = receiver.ReceiveFrom(std::span(buffer).first(3), peer);
    EXPECT(shortPacket.Error == E::Truncated && shortPacket.Bytes == 3 && peer == sender);
    EXPECT(std::equal(buffer.begin(), buffer.begin() + 3, data.begin()));
    STATUS(waiter.Wait(interest, 0ms, woke), E::TimedOut);
    EXPECT(!woke && !interest[0].Readable);
    STATUS(receiver.ReceiveFrom(buffer, peer).Error, E::WouldBlock);
    STATUS(moved.SendTo(data, local).Error, E::None);
    Readable(waiter, receiver);
    const auto exact = receiver.ReceiveFrom(buffer, peer);
    EXPECT(exact.Error == E::None && exact.Bytes == data.size() && buffer == data && peer == sender);
    receiver = std::move(moved);
    EXPECT(!moved.IsOpen() && receiver.IsOpen());
    FEndpoint after;
    STATUS(receiver.LocalEndpoint(after), E::None);
    EXPECT(after == sender);
    STATUS(source.Open(family, ESocketType::UDP), E::None);
    STATUS(source.Bind(local), E::None); // previous owner was closed on move assignment
    receiver.Close();
    STATUS(waiter.Wait(interest, 0ms, woke), E::InvalidArgument);
}
E Connect(FSocketWaiter& waiter, FSocket& client, const FEndpoint& local)
{
    auto result = client.Connect(local);
    const auto deadline = std::chrono::steady_clock::now() + 6s;
    while (result == E::WouldBlock)
    {
        EXPECT(std::chrono::steady_clock::now() < deadline);
        std::array interest{FSocketWait{&client, false, true}};
        bool woke = false;
        const auto wait = waiter.Wait(interest, 100ms, woke);
        EXPECT(!woke && (wait == E::TimedOut ||
            (wait == E::None && (interest.front().Writable || interest.front().Error))));
        result = client.FinishConnect();
    }
    STATUS(client.FinishConnect(), result);
    return result;
}

void Refused()
{
    // Reserve a loopback port without listening. It cannot be reassigned
    // between choosing the port and attempting the connection.
    FSocketWaiter waiter;
    STATUS(waiter.Open(), E::None);
    FSocket reserved, client;
    STATUS(reserved.Open(EIPFamily::IPv4, ESocketType::TCP), E::None);
    STATUS(reserved.Bind(FEndpoint::Loopback(EIPFamily::IPv4)), E::None);
    FEndpoint local;
    STATUS(reserved.LocalEndpoint(local), E::None);
    STATUS(client.Open(EIPFamily::IPv4, ESocketType::TCP), E::None);
    STATUS(Connect(waiter, client, local), E::ConnectionRefused);
    STATUS(client.FinishConnect(), E::ConnectionRefused); // SO_ERROR was consumed
    STATUS(client.Connect(local), E::InvalidState);
    client.Close();
    STATUS(client.FinishConnect(), E::InvalidState);
}

void Stream(EIPFamily family)
{
    FSocketWaiter waiter;
    STATUS(waiter.Open(), E::None);
    FSocket listener, client, peer;
    FEndpoint local, clientLocal, acceptedPeer;
    STATUS(listener.Open(family, ESocketType::TCP), E::None);
    STATUS(listener.Listen(1), E::InvalidState);
    STATUS(listener.Bind(FEndpoint::Loopback(family)), E::None);
    STATUS(listener.LocalEndpoint(local), E::None);
    EXPECT(local.Port != 0 && local == FEndpoint::Loopback(family, local.Port));
    STATUS(listener.Listen(0), E::InvalidArgument);
    STATUS(listener.Listen(2), E::None);
    STATUS(listener.Accept(peer, acceptedPeer), E::WouldBlock);
    EXPECT(!peer.IsOpen());
    STATUS(client.Open(family, ESocketType::TCP), E::None);
    STATUS(client.FinishConnect(), E::InvalidState);
    STATUS(client.Connect(FEndpoint::Loopback(family)), E::InvalidArgument);
    STATUS(Connect(waiter, client, local), E::None);
    STATUS(client.LocalEndpoint(clientLocal), E::None);
    Readable(waiter, listener);
    STATUS(listener.Accept(client, acceptedPeer), E::InvalidState);
    STATUS(listener.Accept(peer, acceptedPeer), E::None);
    EXPECT(clientLocal == acceptedPeer);
    listener.Close();
    STATUS(client.SetNoDelay(true), E::None);
    STATUS(peer.SetNoDelay(true), E::None);
    STATUS(peer.Receive({}).Error, E::InvalidArgument);
    STATUS(client.Send({}).Error, E::InvalidArgument);

    // Delay the reader while issuing large writes, then consume using
    // deliberately different chunk sizes. Kernel buffer limits vary by OS.
    std::vector<std::byte> payload(8 * 1024 * 1024 + 7);
    for (std::size_t i = 0; i < payload.size(); ++i)
        payload[i] = std::byte((i * 31u + (i >> 15)) & 255u);
    std::vector<std::byte> input(131071);
    STATUS(peer.Receive(input).Error, E::WouldBlock);
    std::size_t sent = 0, received = 0;
    unsigned partial = 0, stalls = 0;
    const auto deadline = std::chrono::steady_clock::now() + 6s;
    while (received < payload.size())
    {
        EXPECT(std::chrono::steady_clock::now() < deadline);
        bool progressed = false;
        while (sent < payload.size())
        {
            const auto tail = std::span(payload).subspan(sent, std::min<std::size_t>(payload.size() - sent, 262147));
            const auto result = client.Send(tail);
            if (result.Error == E::WouldBlock)
            {
                EXPECT(!result.Bytes);
                ++stalls;
                break;
            }
            STATUS(result.Error, E::None);
            EXPECT(result.Bytes && result.Bytes <= tail.size());
            if (result.Bytes < tail.size()) ++partial;
            sent += result.Bytes;
            progressed = true;
            if (sent == payload.size())
            {
                STATUS(client.ShutdownWrite(), E::None);
                STATUS(client.ShutdownWrite(), E::None);
                STATUS(client.Send(payload).Error, E::Closed);
            }
        }
        const auto result = peer.Receive(input);
        if (result.Error == E::None)
        {
            EXPECT(result.Bytes && result.Bytes <= input.size() && received + result.Bytes <= sent);
            EXPECT(std::equal(input.data(), input.data() + result.Bytes, payload.data() + received));
            received += result.Bytes;
        }
        else
        {
            STATUS(result.Error, E::WouldBlock);
            EXPECT(!result.Bytes);
            if (!progressed)
            {
                std::array entries{FSocketWait{&peer, true, false}, FSocketWait{&client, false, true}};
                bool woke = false;
                STATUS(waiter.Wait(std::span(entries).first(sent < payload.size() ? 2u : 1u), 2s, woke), E::None);
            }
        }
    }
    std::printf("IPv%d TCP %zu bytes, %u partial sends, %u would-block sends\n",
                family == EIPFamily::IPv4 ? 4 : 6, sent, partial, stalls);
    Readable(waiter, peer);
    STATUS(peer.Receive(input).Error, E::Closed);
    const auto reply = peer.Send(std::span(payload).first(1));
    EXPECT(reply.Error == E::None && reply.Bytes == 1);
    STATUS(peer.ShutdownWrite(), E::None);
    Readable(waiter, client);
    const auto response = client.Receive(input);
    EXPECT(response.Error == E::None && response.Bytes == 1 && input.front() == payload.front());
    Readable(waiter, client);
    STATUS(client.Receive(input).Error, E::Closed);
    peer.Close();
    peer.Close();
    STATUS(peer.Receive(input).Error, E::InvalidState);
}
} // namespace

int main()
{
    try
    {
        Addresses();
        WakeAndTimeout();
        for (const auto family : {EIPFamily::IPv4, EIPFamily::IPv6})
        {
            Datagram(family);
            Stream(family);
        }
        Refused();
    }
    catch (const std::exception&) { return 1; }
    return 0;
}
