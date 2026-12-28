// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GameplayFramework/GameplayFramework.h>
#include <Replication/IReplication.h>
#include <Replication/Commands.h>
#include <ReplicationComponent/ReplicationComponent.h>

#include <map>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

namespace Maho::Gameplay
{
// Direction is per projection, independent of transport topology. A publisher
// receives commands; a subscriber sends commands. Projects bind an admitted
// observer to a connection outside the world and never trust a wire identity.
enum class EReplicationRole { Publisher, Subscriber };

struct FReplicationBinding
{
    FReplicationScope Scope;
    EReplicationRole Role;
    FReplicationLimits State{};
    FCommandLimits Commands{};
};

// One driver, explicit handoff at a successful world barrier. No callbacks
// retained, automatic I/O, authority inference or implicit world advancement.
// The host keeps each binding across transient disconnects and retires it on
// loss of continuity. Never reuse a retired (world, observer, epoch) tuple.
class FReplicationFeature final : public IGameplayFeature
{
    struct FReleaser
    {
        IReplicationService* Service;
        void operator()(IReplicationStream* P) const noexcept { Service->DestroyStream(P); }
    };
    struct FPeer
    {
        FReplicationScope Scope;
        std::unique_ptr<IReplicationStream, FReleaser> Stream;
        std::optional<FCommandInbox> Inbox;
        std::optional<FCommandOutbox> Outbox;
        FPeer(FReplicationBinding B, IReplicationService& Service)
            : Scope(B.Scope), Stream(Service.CreateStream(Scope, B.State), FReleaser{&Service})
        {
            if (B.Role == EReplicationRole::Publisher) Inbox.emplace(Scope, B.Commands);
            else Outbox.emplace(Scope, B.Commands);
        }
    };
public:
    explicit FReplicationFeature(std::uint64_t World, std::size_t MaxPeers = 64) noexcept
        : WorldId(World), Capacity(MaxPeers) {}
    std::string_view GetName() const noexcept override { return "Replication"; }
    const void* GetExclusiveKey() const noexcept override { return TypeToken<FReplicationFeature>(); }

    bool OnAttach(const FGameplayContext& Context) override
    {
        if (Registry || !Context.Registry || !Context.Services || !WorldId || !Capacity) return false;
        auto Lease = Context.Services->Acquire<IReplicationService>();
        if (!Lease || !Context.Registry->RegisterComponent<FReplicationComponent>()) return false;
        Service = std::move(Lease);
        Registry = Context.Registry;
        return true;
    }

    void OnDetach(const FGameplayContext& Context) noexcept override
    {
        if (Context.Registry == Registry)
        {
            Peers.clear();
            Registry = nullptr;
            Service.Reset();
        }
    }

    [[nodiscard]] bool Open(FReplicationBinding B)
    {
        if (Busy || !Service || B.Scope.World != WorldId || Peers.size() >= Capacity ||
            (B.Role != EReplicationRole::Publisher && B.Role != EReplicationRole::Subscriber) ||
            !B.Commands.MaxPending || B.Commands.MaxPending > 64 ||
            B.Commands.MaxPayloadBytes > UINT32_MAX - KCommandHeaderBytes ||
            B.Commands.MaxBufferedBytes < KCommandHeaderBytes) return false;
        const auto [It, Added] = Peers.try_emplace(B.Scope.Observer, B, *Service);
        if (!Added) return false;
        if (It->second.Stream) return true;
        Peers.erase(It);
        return false;
    }

    [[nodiscard]] bool Close(FReplicationScope S) noexcept
    {
        if (!Find(S)) return false;
        Peers.erase(S.Observer);
        return true;
    }

    // The projector returns owned records or spans of rows backed by storage
    // that remains alive for BuildRows. Missing keys withdraw authorization.
    // Throwing aborts publication. The simulation step is a completed Tick
    // (use a fixed step or domain revision inside records where appropriate).
    template<class TWorld, class TProject>
    [[nodiscard]] EReplicationResult Publish(TWorld& World, FReplicationScope S,
        std::size_t Budget, TProject&& Project, bool Full = false)
    {
        auto* P = Find(S);
        if (!P || !P->Inbox) return EReplicationResult::WrongScope;
        return Handoff(World, [&](const FGameplayTickProgress& Progress)
        {
            decltype(auto) Values = Project(std::as_const(*Registry), std::as_const(S));
            const auto Tick = Progress.CompletedTick;
            if constexpr (std::is_convertible_v<decltype(Values), std::span<const FReplicationRow>>)
                return P->Stream->BuildRows(Tick, Values, Budget, Full);
            else
                return P->Stream->Build(Tick, Values, Budget, Full);
        });
    }

    // Prepare validates the entire candidate without writes, returning an
    // optional, owning, no-fail commit operation. It must not retain borrowed
    // rows. No application ACK can escape until that operation has returned.
    // A rejected or throwing preparation leaves the prior baseline usable.
    template<class TWorld, class TPrepare>
    [[nodiscard]] EReplicationResult Apply(TWorld& World, FReplicationScope S,
        std::span<const std::byte> Packet, TPrepare&& Prepare)
    {
        auto* P = Find(S);
        if (!P || !P->Outbox) return EReplicationResult::WrongScope;
        return Handoff(World, [&](const FGameplayTickProgress&)
        {
            return Install(*P->Stream, S, Packet, Prepare);
        });
    }

private:
    template<class TPrepare>
    EReplicationResult Install(IReplicationStream& Stream, FReplicationScope S,
        std::span<const std::byte> Packet, TPrepare& Prepare)
    {
        auto Status = Stream.Stage(Packet);
        if (Status != EReplicationResult::Success) return Status;
        struct FRollback
        {
            IReplicationStream* Stream;
            ~FRollback() { if (Stream) Stream->Discard(); }
        } Rollback{&Stream};
        auto Plan = Prepare(std::as_const(*Registry), S, Stream.Current(), Stream.Staged());
        static_assert(std::is_nothrow_invocable_r_v<void, decltype(*Plan), IECSRegistry&>);
        static_assert(std::is_void_v<std::invoke_result_t<decltype(*Plan), IECSRegistry&>>);
        if (!Plan) return EReplicationResult::Invalid;
        Status = Stream.Commit();
        if (Status != EReplicationResult::Success) return Status;
        Rollback.Stream = nullptr;
        (*Plan)(*Registry);
        return Status;
    }

public:
    // Evaluate already validated domain actions one at a time. A disengaged
    // result means defer without mutation. Both true and false are terminal.
    // Exactly one decision per sequence within this live in-memory journal.
    template<class TWorld, class TDecide>
    [[nodiscard]] bool DecideNext(TWorld& World, FReplicationScope S, TDecide&& Decide) noexcept
    {
        auto* P = Find(S);
        if (!P || !P->Inbox || !World.IsAttached(*this, Registry)) return false;
        const auto Command = P->Inbox->Next();
        if (!Command.Sequence) return false;
        FGuard Guard(Busy);
        using TResult = std::invoke_result_t<TDecide&, IECSRegistry&, const FReplicationScope&, const FCommandView&>;
        static_assert(std::is_same_v<TResult, bool> || std::is_same_v<TResult, std::optional<bool>>);
        static_assert(std::is_nothrow_invocable_v<TDecide&, IECSRegistry&,
            const FReplicationScope&, const FCommandView&>);
        bool Done = false;
        return World.WithCompletedTick([&](IECSRegistry& W, const FGameplayTickProgress&)
        {
            const std::optional<bool> Accepted = Decide(W, std::as_const(S), Command);
            Done = Accepted && P->Inbox->Decide(Command.Sequence, *Accepted);
        }) && Done;
    }

    // Driver-only borrows until close/detach. Views expire on stream mutation.
    [[nodiscard]] const IReplicationStream* State(FReplicationScope S) const noexcept
    {
        auto* P = Find(S);
        return P ? P->Stream.get() : nullptr;
    }
    [[nodiscard]] EReplicationResult Confirm(FReplicationScope S, std::span<const std::byte> Ack) noexcept
    {
        auto* P = Find(S);
        return P && P->Inbox ? P->Stream->Acknowledge(Ack) : EReplicationResult::WrongScope;
    }
    [[nodiscard]] FCommandOutbox* Commands(FReplicationScope S) noexcept
    {
        auto* P = Find(S);
        return P && P->Outbox ? &*P->Outbox : nullptr;
    }
    [[nodiscard]] ECommandResult ReceiveCommand(FReplicationScope S, std::span<const std::byte> B) noexcept
    {
        auto* P = Find(S);
        return P && P->Inbox ? P->Inbox->Receive(B) : ECommandResult::WrongScope;
    }
    [[nodiscard]] const FCommandInbox* Received(FReplicationScope S) const noexcept
    {
        auto* P = Find(S);
        return P && P->Inbox ? &*P->Inbox : nullptr;
    }
private:
    struct FGuard
    {
        bool& Flag;
        explicit FGuard(bool& Value) noexcept : Flag(Value) { Flag = true; }
        ~FGuard() { Flag = false; }
    };
    template<class TWorld, class TVisit>
    EReplicationResult Handoff(TWorld& World, TVisit&& Visit)
    {
        if (!World.IsAttached(*this, Registry)) return EReplicationResult::Invalid;
        FGuard Guard(Busy);
        EReplicationResult Status = EReplicationResult::Invalid;
        const bool Ran = World.WithCompletedTick([&](IECSRegistry&, const FGameplayTickProgress& Progress)
        { Status = Visit(Progress); });
        return Ran ? Status : EReplicationResult::Invalid;
    }
    const FPeer* Find(FReplicationScope S) const noexcept
    {
        const auto It = Peers.find(S.Observer);
        return !Busy && It != Peers.end() && It->second.Scope == S ? &It->second : nullptr;
    }
    FPeer* Find(FReplicationScope S) noexcept
    { return const_cast<FPeer*>(std::as_const(*this).Find(S)); }

    const std::uint64_t WorldId;
    const std::size_t Capacity;
    IECSRegistry* Registry = nullptr;
    TServiceLease<IReplicationService> Service;
    std::map<std::uint64_t, FPeer> Peers;
    bool Busy = false;
};
} // namespace Maho::Gameplay
