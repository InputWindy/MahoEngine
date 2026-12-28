// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GameplayFramework/GameplayFramework.h>
#include <Replication/IReplication.h>
#include <Replication/Commands.h>
#include <ReplicationComponent/ReplicationComponent.h>
#include <ReplicationFeature/ReplicationModel.h>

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
struct FReplicationBinding
{
    FReplicationScope Scope;
    EReplicationRole Role;
    FReplicationLimits State{};
    FCommandLimits Commands{};
    // Subscriber only. Bound head-of-line waiting for a temporarily absent
    // target by successful image commits. Zero rejects immediately.
    std::uint32_t MaxEventWaitImages = 64;
};

// One driver, explicit handoff at a successful world barrier. The optional
// model owns callbacks. No automatic I/O or implicit world advancement.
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
    FReplicationFeature(std::uint64_t World, FReplicationModel& InModel, std::size_t MaxPeers = 64) noexcept
        : WorldId(World), Capacity(MaxPeers), Model(&InModel) {}
    std::string_view GetName() const noexcept override { return "Replication"; }
    std::int32_t GetOrder() const noexcept override { return Model ? INT32_MIN + 1 : 0; }
    const void* GetExclusiveKey() const noexcept override { return TypeToken<FReplicationFeature>(); }

    bool OnAttach(const FGameplayContext& Context) override
    {
        if (Registry || !Context.Registry || !Context.Services || !WorldId || !Capacity) return false;
        auto Lease = Context.Services->Acquire<IReplicationService>();
        if (!Lease || !Context.Registry->RegisterComponent<FReplicationComponent>()) return false;
        if (Model && !Model->Attach(*Context.Registry)) return false;
        Service = std::move(Lease);
        Registry = Context.Registry;
        return true;
    }

    bool CanDetachExternal() const noexcept override { return !Model || Peers.empty(); }

    void OnDetach(const FGameplayContext& Context) noexcept override
    {
        if (Context.Registry == Registry)
        {
            if (Model) Model->Detach();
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
        if (It->second.Stream && (!Model || Model->Open(B.Scope, B.Role,
            It->second.Outbox ? &*It->second.Outbox : nullptr, *It->second.Stream,
            B.Commands, B.MaxEventWaitImages))) return true;
        Peers.erase(It);
        return false;
    }

    [[nodiscard]] bool Close(FReplicationScope S) noexcept
    {
        if (Model || !Find(S)) return false;
        Peers.erase(S.Observer);
        return true;
    }

    // A schema subscriber owns ECS replicas. Retire them only at a
    // successful world barrier, never while another feature holds views.
    template<class TWorld>
    [[nodiscard]] bool Close(TWorld& World, FReplicationScope S)
    {
        if (!Model || !Find(S) || !World.IsAttached(*this, Registry)) return false;
        FGuard Guard(Busy);
        bool Done = false;
        return World.WithCompletedTick([&](IECSRegistry&, const FGameplayTickProgress&)
        {
            if (!Model->Close(S)) return;
            Peers.erase(S.Observer);
            Done = true;
        }) && Done;
    }

    // The projector returns owned records or spans of rows backed by storage
    // that remains alive for BuildRows. Missing keys withdraw authorization.
    // Throwing aborts publication. The simulation step is a completed Tick
    // (use a fixed step or domain revision inside records where appropriate).
    template<class TWorld, class TProject = std::nullptr_t>
    [[nodiscard]] EReplicationResult Publish(TWorld& World, FReplicationScope S,
        std::size_t Budget, TProject&& Project = nullptr, bool Full = false)
    {
        auto* P = Find(S);
        if (!P || !P->Inbox) return EReplicationResult::WrongScope;
        return Handoff(World, [&](const FGameplayTickProgress& Progress)
        {
            if constexpr (std::is_null_pointer_v<std::remove_cvref_t<TProject>>)
                return Model ? Model->Project(S, *P->Stream, Progress.CompletedTick,
                    World.GetClock().ElapsedTime, Budget, Full) : EReplicationResult::Invalid;
            else
            {
                if (Model) return EReplicationResult::Invalid;
                decltype(auto) Values = Project(std::as_const(*Registry), std::as_const(S));
                const auto Tick = Progress.CompletedTick;
                if constexpr (std::is_convertible_v<decltype(Values), std::span<const FReplicationRow>>)
                    return P->Stream->BuildRows(Tick, Values, Budget, Full);
                else
                    return P->Stream->Build(Tick, Values, Budget, Full);
            }
        });
    }

    // Prepare validates the entire candidate without writes, returning an
    // optional, owning, no-fail commit operation. It must not retain borrowed
    // rows. No application ACK can escape until that operation has returned.
    // A rejected or throwing preparation leaves the prior baseline usable.
    template<class TWorld, class TPrepare = std::nullptr_t>
    [[nodiscard]] EReplicationResult Apply(TWorld& World, FReplicationScope S,
        std::span<const std::byte> Packet, TPrepare&& Prepare = nullptr)
    {
        auto* P = Find(S);
        if (!P || !P->Outbox) return EReplicationResult::WrongScope;
        return Handoff(World, [&](const FGameplayTickProgress&)
        {
            if constexpr (std::is_null_pointer_v<std::remove_cvref_t<TPrepare>>)
                return Model ? Model->Apply(S, *P->Stream, Packet) : EReplicationResult::Invalid;
            else
                return Model ? EReplicationResult::Invalid : Install(*P->Stream, S, Packet, Prepare);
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
    // Run observers explicitly at a completed world barrier. Neither Stage
    // nor the socket event handler runs gameplay or Lua callbacks.
    template<class TWorld>
    [[nodiscard]] bool Dispatch(TWorld& World)
    {
        if (Busy || !Model || !World.IsAttached(*this, Registry)) return false;
        FGuard Guard(Busy);
        bool Ok = false;
        return World.WithCompletedTick([&](IECSRegistry&, const FGameplayTickProgress&)
            { Ok = Model->Dispatch(); }) && Ok;
    }

    [[nodiscard]] ECommandResult ConfirmCommands(FReplicationScope S,
        std::span<const std::byte> Receipt, FCommandDecisions& Decisions) noexcept
    {
        auto* Out = Commands(S);
        if (!Out) return ECommandResult::WrongScope;
        return Model ? Model->Confirm(*Out, Receipt, Decisions) : Out->Confirm(Receipt, Decisions);
    }

    template<class TWorld>
    [[nodiscard]] bool DecideNext(TWorld& World, FReplicationScope S) noexcept
    {
        if (!Model) return false;
        return DecideImpl(World, S, [&](IECSRegistry&, FReplicationScope Binding, const FCommandView& Command) noexcept
        { return Model->Decide(Binding, Command); });
    }

    // Reverse journal. Event payloads can only be borrowed at a successful
    // world boundary after revalidating this recipient, including on retry.
    struct FEventProgress { std::uint64_t Confirmed = 0; std::size_t Pending = 0; };
    [[nodiscard]] FEventProgress Events(FReplicationScope S) const noexcept
    {
        const auto* Out = Find(S) && Model ? Model->Events(S) : nullptr;
        return Out ? FEventProgress{Out->Confirmed(), Out->Pending()} : FEventProgress{};
    }
    // BasePending leaves the event queued while a partial image restores
    // the target. Continue publishing and processing acknowledgements.
    template<class TWorld>
    [[nodiscard]] EReplicationResult PrepareEvent(TWorld& World, FReplicationScope S,
        std::size_t Index, std::span<const std::byte>& Packet) noexcept
    {
        using R = EReplicationResult;
        Packet = {};
        if (!Model || !Find(S) || !World.IsAttached(*this, Registry)) return R::WrongScope;
        if (Index >= Events(S).Pending) return R::Invalid;
        FGuard Guard(Busy);
        auto Result = R::Invalid;
        try
        {
            if (!World.WithCompletedTick([&](IECSRegistry&, const FGameplayTickProgress&)
                { Result = Model->PrepareEvent(S, Index, Packet); })) return R::Invalid;
        }
        catch (const std::bad_alloc&) { return R::Capacity; }
        catch (...) { return R::Invalid; }
        return Result;
    }
    [[nodiscard]] ECommandResult ReceiveEvent(FReplicationScope S, std::span<const std::byte> Data) noexcept
    {
        return Find(S) && Model ? Model->ReceiveEvent(S, Data) : ECommandResult::WrongScope;
    }
    [[nodiscard]] const FCommandInbox* ReceivedEvents(FReplicationScope S) const noexcept
    {
        return Find(S) && Model ? Model->ReceivedEvents(S) : nullptr;
    }
    [[nodiscard]] ECommandResult ConfirmEvents(FReplicationScope S, std::span<const std::byte> Receipt,
        FCommandDecisions& Decisions) noexcept
    {
        return Find(S) && Model ? Model->ConfirmEvents(S, Receipt, Decisions) : ECommandResult::WrongScope;
    }

    // Evaluate already validated domain actions one at a time. A disengaged
    // result means defer without mutation. Both true and false are terminal.
    // Exactly one decision per sequence within this live in-memory journal.
    template<class TWorld, class TDecide>
    [[nodiscard]] bool DecideNext(TWorld& World, FReplicationScope S, TDecide&& Decide) noexcept
    {
        return !Model && DecideImpl(World, S, std::forward<TDecide>(Decide));
    }
private:
    template<class TWorld, class TDecide>
    bool DecideImpl(TWorld& World, FReplicationScope S, TDecide&& Decide) noexcept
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

public:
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
    FReplicationModel* Model = nullptr;
    IECSRegistry* Registry = nullptr;
    TServiceLease<IReplicationService> Service;
    std::map<std::uint64_t, FPeer> Peers;
    bool Busy = false;
};
} // namespace Maho::Gameplay
