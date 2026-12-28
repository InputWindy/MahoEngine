// Copyright (c) 2026 Maho Engine contributors.
#include <Network/IGameTransport.h>
#include <Core/Diagnostics/Fatal.h>
#include <Core/Module/Module.h>

#include <steam/steamnetworkingsockets.h>
#if defined(MAHO_TEST_IMPAIRED_PATH)
#include <steam/isteamnetworkingutils.h>
#endif
#if MAHO_MODULAR
#include <google/protobuf/stubs/common.h>
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <limits>

namespace Maho::GameTransportPrivate
{
using R = ENetworkResult;
// Above this threshold the pinned SDK silently promotes unreliable messages
// to reliable. Reserve one byte for a protocol tag in either direction.
constexpr std::size_t IndependentLimit = 15 * 1100 - 1;
// The SDK checks the undecoded stream *before* consuming a complete message.
// Allow a tag, the largest reliable header and one segment crossing its end.
constexpr std::size_t StreamHeadroom = 1 + 16 + 1300;
constexpr std::size_t MaxBuffer = 0x10000000;
constexpr unsigned Active = 1, Stopping = 2;
static std::atomic_flag LibraryInUse{};

#if MAHO_MODULAR
// Descriptors belong to this private library image. Closing a session or a
// module instance is too early: another manager can still use the same DLL.
// No SDK calls, locks shared with the host or thread joins during unload.
struct FDescriptorLifetime
{
    ~FDescriptorLifetime() { google::protobuf::ShutdownProtobufLibrary(); }
};
static FDescriptorLifetime Descriptors;
#endif

static bool Valid(const FGameTransportConfig& C) noexcept
{
    // Reject limits that would be silently clamped by the SDK.
    return C.MaxPeers && C.MaxPeers <= 0x1fff &&
        C.MaxMessageBytes >= 63 && C.MaxMessageBytes < k_cbMaxSteamNetworkingSocketsMessageSizeSend &&
        C.SendBufferBytes >= 4096 && C.SendBufferBytes <= MaxBuffer &&
        C.SendBufferBytes > C.MaxMessageBytes &&
        C.ReceiveBufferBytes >= 4096 && C.ReceiveBufferBytes <= MaxBuffer &&
        C.ReceiveBufferBytes >= C.MaxMessageBytes + StreamHeadroom &&
        C.ReceiveBufferMessages >= 2 && C.ReceiveBufferMessages <= MaxBuffer &&
        C.ConnectTimeoutMs > 0 && C.IdleTimeoutMs > 0;
}

static bool Address(const HAL::FEndpoint& In, SteamNetworkingIPAddr& Out) noexcept
{
    if (!In.Port || In.ScopeId) return false;
    const auto& A = In.Address;
    if (In.Family == HAL::EIPFamily::IPv6)
    {
        Out.SetIPv6(A.data(), In.Port);
        return !Out.IsIPv4();
    }
    if (In.Family != HAL::EIPFamily::IPv4 ||
        std::any_of(A.begin() + 4, A.end(), [](auto V) { return V != 0; })) return false;
    Out.SetIPv4((std::uint32_t(A[0]) << 24) | (std::uint32_t(A[1]) << 16) |
        (std::uint32_t(A[2]) << 8) | A[3], In.Port);
    return true;
}

static HAL::FEndpoint Address(const SteamNetworkingIPAddr& In) noexcept
{
    HAL::FEndpoint Out;
    Out.Port = In.m_port;
    if (In.IsIPv4()) std::copy_n(In.m_ipv6 + 12, 4, Out.Address.begin());
    else
    {
        Out.Family = HAL::EIPFamily::IPv6;
        std::copy_n(In.m_ipv6, 16, Out.Address.begin());
    }
    return Out;
}

class FSession final : public IGameSession
{
    enum class EState { Incoming, Connecting, Connected, Closed };
    struct FSlot
    {
        HSteamNetConnection Handle{};
        FPeerId Id{};
        HAL::FEndpoint Remote{};
        EState State = EState::Closed;
        EPeerClose Reason{};
        bool Pending = false;
        bool Authenticated = false;
    };

public:
    FSession(std::atomic_uint& Gate, const FGameTransportConfig& C)
        : Life(Gate), Config(C), Peers(C.MaxPeers), Ready(C.MaxPeers)
    {
        Free.reserve(C.MaxPeers);
        for (auto N = C.MaxPeers; N; --N) Free.push_back(N - 1);
        // GNS queues status changes on its own thread. Only RunCallbacks
        // dispatches this callback, synchronously on our driver.
        Options[0].SetPtr(k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged,
            reinterpret_cast<void*>(&FSession::Status));
        Options[1].SetInt32(k_ESteamNetworkingConfig_SendBufferSize, int(C.SendBufferBytes));
        Options[2].SetInt32(k_ESteamNetworkingConfig_RecvBufferSize, int(C.ReceiveBufferBytes));
        Options[3].SetInt32(k_ESteamNetworkingConfig_RecvBufferMessages, int(C.ReceiveBufferMessages));
        Options[4].SetInt32(k_ESteamNetworkingConfig_RecvMaxMessageSize, int(C.MaxMessageBytes + 1));
        Options[5].SetInt32(k_ESteamNetworkingConfig_TimeoutInitial, C.ConnectTimeoutMs);
        Options[6].SetInt32(k_ESteamNetworkingConfig_TimeoutConnected, C.IdleTimeoutMs);
        Options[7].SetInt32(k_ESteamNetworkingConfig_Unencrypted, 0);
    }

    bool Start() noexcept
    {
        SteamNetworkingErrMsg Error{};
        if (!GameNetworkingSockets_Init(nullptr, Error))
        {
            ReportError(Error);
            return false;
        }
        Net = SteamNetworkingSockets();
#if defined(MAHO_TEST_IMPAIRED_PATH)
        // Dedicated test process only. Perturb packets below the SDK's
        // retransmission layer, including ordered commands and acknowledgments.
        auto* Utils = SteamNetworkingUtils();
        if (!Utils->SetGlobalConfigValueFloat(k_ESteamNetworkingConfig_FakePacketLoss_Send, 8.0f) ||
            !Utils->SetGlobalConfigValueInt32(k_ESteamNetworkingConfig_FakePacketLag_Send, 8) ||
            !Utils->SetGlobalConfigValueFloat(k_ESteamNetworkingConfig_FakePacketReorder_Send, 10.0f) ||
            !Utils->SetGlobalConfigValueFloat(k_ESteamNetworkingConfig_FakePacketDup_Send, 4.0f)) return false;
#endif
        Group = Net->CreatePollGroup();
        return Group != k_HSteamNetPollGroup_Invalid;
    }

    ~FSession() override
    {
        if (Net)
        {
            for (const auto& P : Peers)
                if (P.Handle) Net->CloseConnection(P.Handle, 0, nullptr, false);
            if (Listener) Net->CloseListenSocket(Listener);
            if (Group) Net->DestroyPollGroup(Group);
            // Completes the internal thread join before the module can be Ready.
            GameNetworkingSockets_Kill();
        }
        LibraryInUse.clear();
        Life.fetch_and(~Active);
    }

    R Listen(const HAL::FEndpoint& Local) noexcept override
    {
        if (Stopped()) return R::Stopping;
        if (Listener) return R::AlreadyOpen;
        SteamNetworkingIPAddr IP;
        if (!Address(Local, IP)) return R::InvalidArgument;
        Listener = Net->CreateListenSocketIP(IP, int(Options.size()), Options.data());
        return Listener ? R::Ok : R::SocketError;
    }

    R Connect(const HAL::FEndpoint& Remote, FPeerId& Out) noexcept override
    {
        if (Stopped()) return R::Stopping;
        SteamNetworkingIPAddr IP;
        if (!Address(Remote, IP)) return R::InvalidArgument;
        if (Free.empty()) return R::ResourceExhausted;
        const auto H = Net->ConnectByIPAddress(IP, int(Options.size()), Options.data());
        if (!H) return R::SocketError;
        auto* P = Bind(H, Remote, EState::Connecting);
        if (!P) return R::ResourceExhausted;
        Out = P->Id;
        return R::Ok;
    }

    R Accept(FPeerId Id) noexcept override
    {
        if (Stopped()) return R::Stopping;
        auto* P = Find(Id);
        if (!P) return R::UnknownConnection;
        if (P->State != EState::Incoming || P->Pending) return R::InvalidArgument;
        if (Net->AcceptConnection(P->Handle) != k_EResultOK)
        {
            Close(*P, EPeerClose::Transport);
            return R::SocketError;
        }
        P->State = EState::Connecting;
        return R::Ok;
    }

    R Disconnect(FPeerId Id) noexcept override
    {
        auto* P = Find(Id);
        if (!P) return R::UnknownConnection;
        Close(*P, EPeerClose::Local);
        return R::Ok;
    }

    R Pump() noexcept override
    {
        if (Stopped()) return R::Stopping;
        Current = this;
        Net->RunCallbacks();
        Current = nullptr;
        return R::Ok;
    }

    bool PollEvent(FPeerEvent& Out) noexcept override
    {
        if (Count) return PopStatus(Out);
        if (Stopped()) return false;
        SteamNetworkingMessage_t* Message = nullptr;
        if (Net->ReceiveMessagesOnPollGroup(Group, &Message, 1) != 1) return false;
        const auto Slot = static_cast<std::size_t>(Message->m_nConnUserData);
        if (Slot >= Peers.size() || Peers[Slot].Handle != Message->m_conn)
        {
            Message->Release();
            return false;
        }
        auto& P = Peers[Slot];
        const bool Reliable = (Message->m_nFlags & k_nSteamNetworkingSend_Reliable) != 0;
        const auto Delivery = Reliable ? EDelivery::Ordered : EDelivery::Independent;
        const auto Bytes = static_cast<std::size_t>(Message->m_cbSize);
        EPeerClose Reason = EPeerClose::InvalidMessage;
        if (Bytes > 1 && Bytes <= Limit(Delivery) + 1)
        {
            try
            {
                auto* First = static_cast<const std::byte*>(Message->m_pData);
                Out.Body.assign(First + 1, First + Bytes);
                Out.Type = EPeerEvent::Message;
                Out.Peer = P.Id;
                Out.Remote = P.Remote;
                Out.Delivery = Delivery;
                Out.Tag = *First;
                Out.Reason = EPeerClose::None;
                Message->Release();
                return true;
            }
            catch (...) { Reason = EPeerClose::ResourceExhausted; }
        }
        Message->Release();
        // Never lose an ordered message and pretend the path is still live.
        Close(P, Reason);
        return PopStatus(Out);
    }

    FDeliveryWindow Window(FPeerId Id, EDelivery D) const noexcept override
    {
        if (Stopped()) return {R::Stopping};
        if (D != EDelivery::Ordered && D != EDelivery::Independent) return {R::InvalidArgument};
        FPeerStats S;
        if (!Stats(Id, S)) return {R::UnknownConnection};
        if (!S.Connected) return {R::Connecting};
        const auto Pending = S.PendingOrdered + S.PendingIndependent;
        const auto Available = Pending + 1 < Config.SendBufferBytes ? Config.SendBufferBytes - Pending - 1 : 0;
        return {R::Ok, (std::min)(Limit(D), Available),
            Available < Limit(D) ? R::BackPressure : R::TooLarge, true};
    }

    R Send(FPeerId Id, FMessageView Message) noexcept override
    {
        if (Stopped()) return R::Stopping;
        const auto* P = Find(Id);
        if (!P) return R::UnknownConnection;
        if (P->State != EState::Connected) return R::Connecting;
        if (Message.Body.empty() || (Message.Delivery != EDelivery::Ordered &&
            Message.Delivery != EDelivery::Independent)) return R::InvalidArgument;
        if (Message.Body.size() > Limit(Message.Delivery)) return R::TooLarge;
        try { Scratch.resize(Message.Body.size() + 1); }
        catch (...) { return R::ResourceExhausted; }
        Scratch[0] = Message.Tag;
        std::copy(Message.Body.begin(), Message.Body.end(), Scratch.begin() + 1);
        const auto Flags = Message.Delivery == EDelivery::Ordered ?
            k_nSteamNetworkingSend_ReliableNoNagle : k_nSteamNetworkingSend_UnreliableNoNagle;
        switch (Net->SendMessageToConnection(P->Handle, Scratch.data(), uint32(Scratch.size()), Flags, nullptr))
        {
        case k_EResultOK: return R::Ok;
        case k_EResultLimitExceeded: return R::BackPressure;
        case k_EResultNoConnection: return R::UnknownConnection;
        case k_EResultInvalidParam: return R::InvalidArgument;
        default: return R::SocketError;
        }
    }

    bool Stats(FPeerId Id, FPeerStats& Out) const noexcept override
    {
        const auto* P = Find(Id);
        if (!P) return false;
        Out = {};
        if (P->State != EState::Connected) return true;
        SteamNetConnectionRealTimeStatus_t StatusInfo{};
        if (Net->GetConnectionRealTimeStatus(P->Handle, &StatusInfo, 0, nullptr) != k_EResultOK) return false;
        Out.Connected = StatusInfo.m_eState == k_ESteamNetworkingConnectionState_Connected;
        Out.Encrypted = Out.Connected;
        Out.Authenticated = P->Authenticated;
        Out.PingMs = StatusInfo.m_nPing;
        Out.SendRateBytesPerSecond = StatusInfo.m_nSendRateBytesPerSecond;
        Out.PendingOrdered = std::size_t((std::max)(0, StatusInfo.m_cbPendingReliable));
        Out.PendingIndependent = std::size_t((std::max)(0, StatusInfo.m_cbPendingUnreliable));
        Out.UnacknowledgedBytes = std::size_t((std::max)(0, StatusInfo.m_cbSentUnackedReliable));
        return true;
    }

private:
    bool Stopped() const noexcept { return (Life.load() & Stopping) != 0; }
    std::size_t Limit(EDelivery Delivery) const noexcept
    {
        return Delivery == EDelivery::Independent ?
            (std::min)(IndependentLimit, Config.MaxMessageBytes) : Config.MaxMessageBytes;
    }

    FSlot* Bind(HSteamNetConnection H, const HAL::FEndpoint& Remote, EState State) noexcept
    {
        if (Free.empty() || Next > (std::numeric_limits<std::uint64_t>::max() - Peers.size()) ||
            !Net->SetConnectionUserData(H, static_cast<int64>(Free.back())))
        {
            Net->CloseConnection(H, 0, nullptr, false);
            return nullptr;
        }
        const auto Index = Free.back();
        Free.pop_back();
        auto& P = Peers[Index];
        P = {H, {Next + Index}, Remote, State};
        Next += Peers.size();
        return &P;
    }

    FSlot* Find(FPeerId Id) noexcept
    {
        if (!Id) return nullptr;
        auto& P = Peers[(Id.Value - 1) % Peers.size()];
        return P.Id == Id && P.Handle ? &P : nullptr;
    }
    const FSlot* Find(FPeerId Id) const noexcept
    {
        return const_cast<FSession*>(this)->Find(Id);
    }

    // At most one unread status per live slot. A close supersedes an
    // unobserved connection. Its slot stays reserved until the close is read.
    void Notify(FSlot& P) noexcept
    {
        if (P.Pending) return;
        Ready[(Head + Count) % Ready.size()] = std::size_t(&P - Peers.data());
        ++Count;
        P.Pending = true;
    }
    void Close(FSlot& P, EPeerClose Reason) noexcept
    {
        Net->CloseConnection(P.Handle, 0, nullptr, false);
        P.Handle = {};
        P.State = EState::Closed;
        P.Reason = Reason;
        Notify(P);
    }
    bool PopStatus(FPeerEvent& Out) noexcept
    {
        const auto Index = Ready[Head];
        Head = (Head + 1) % Ready.size();
        --Count;
        auto& P = Peers[Index];
        P.Pending = false;
        Out.Body.clear();
        Out.Peer = P.Id;
        Out.Remote = P.Remote;
        Out.Reason = P.Reason;
        Out.Tag = {};
        Out.Delivery = {};
        if (P.State == EState::Closed)
        {
            Out.Type = EPeerEvent::Disconnected;
            Free.push_back(Index);
        }
        else Out.Type = P.State == EState::Incoming ? EPeerEvent::Incoming : EPeerEvent::Connected;
        return true;
    }

    static void Status(SteamNetConnectionStatusChangedCallback_t* Change) noexcept
    {
        if (Current) Current->OnStatus(Change->m_hConn, Change->m_info);
    }
    void OnStatus(HSteamNetConnection H, const SteamNetConnectionInfo_t& Info) noexcept
    {
        if (Info.m_eState == k_ESteamNetworkingConnectionState_Connecting)
        {
            if (Listener && Info.m_hListenSocket == Listener)
            {
                if (auto* P = Bind(H, Address(Info.m_addrRemote), EState::Incoming)) Notify(*P);
            }
            return;
        }
        // The callback was queued earlier. Do not rely on its stale user data.
        const auto Index = static_cast<std::size_t>(Net->GetConnectionUserData(H));
        if (Index >= Peers.size() || Peers[Index].Handle != H) return;
        auto& P = Peers[Index];
        switch (Info.m_eState)
        {
        case k_ESteamNetworkingConnectionState_Connected:
            if ((Info.m_nFlags & k_nSteamNetworkConnectionInfoFlags_Unencrypted) ||
                !Net->SetConnectionPollGroup(H, Group))
            {
                Close(P, EPeerClose::Transport);
                return;
            }
            P.State = EState::Connected;
            P.Authenticated = !(Info.m_nFlags & k_nSteamNetworkConnectionInfoFlags_Unauthenticated);
            Notify(P);
            break;
        case k_ESteamNetworkingConnectionState_ClosedByPeer:
            Close(P, EPeerClose::Remote);
            break;
        case k_ESteamNetworkingConnectionState_ProblemDetectedLocally:
            Close(P, Info.m_eEndReason == k_ESteamNetConnectionEnd_Misc_Timeout ||
                Info.m_eEndReason == k_ESteamNetConnectionEnd_Remote_Timeout ?
                EPeerClose::Timeout : EPeerClose::Transport);
            break;
        default: break;
        }
    }

    static inline thread_local FSession* Current = nullptr;
    std::atomic_uint& Life;
    const FGameTransportConfig Config;
    std::vector<FSlot> Peers;
    std::vector<std::size_t> Ready, Free;
    std::size_t Head = 0, Count = 0;
    std::uint64_t Next = 1;
    std::vector<std::byte> Scratch;
    std::array<SteamNetworkingConfigValue_t, 8> Options{};
    ISteamNetworkingSockets* Net = nullptr;
    HSteamListenSocket Listener{};
    HSteamNetPollGroup Group{};
};

class FGameTransport final : public IModule, public IGameTransport
{
public:
    bool Startup(FModuleContext& Context) override { return Context.Services.Register<IGameTransport>(this); }
    void RequestStop(FModuleContext&) noexcept override { Life.fetch_or(Stopping); }
    EModuleStopStatus PollStop(FModuleContext&) noexcept override
    {
        return (Life.load() & Active) ? EModuleStopStatus::Pending : EModuleStopStatus::Ready;
    }
    void Shutdown(FModuleContext& Context) noexcept override
    {
        try { Context.Services.Unregister<IGameTransport>(this); }
        catch (...) { ReportError("GameTransport: failed to unregister service"); }
    }

    std::unique_ptr<IGameSession> Open(const FGameTransportConfig& C) noexcept override
    {
        unsigned Expected = 0;
        if (!Valid(C) || !Life.compare_exchange_strong(Expected, Active)) return {};
        // Process-global SDK. Also exclude sessions in another module manager.
        if (LibraryInUse.test_and_set())
        {
            Life.fetch_and(~Active);
            return {};
        }
        std::unique_ptr<FSession> Session;
        try { Session = std::make_unique<FSession>(Life, C); }
        catch (...)
        {
            LibraryInUse.clear();
            Life.fetch_and(~Active);
            return {};
        }
        if (!Session->Start() || (Life.load() & Stopping)) return {};
        return Session;
    }
private:
    std::atomic_uint Life{0};
};
} // namespace Maho::GameTransportPrivate

MAHO_IMPLEMENT_MODULE(Maho::GameTransportPrivate::FGameTransport, "GameTransport", nullptr)
