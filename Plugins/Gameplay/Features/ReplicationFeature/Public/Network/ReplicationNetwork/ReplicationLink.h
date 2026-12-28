// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Network/Delivery.h>
#include <algorithm>
#include <array>
#include <Replication/ReplicationRetry.h>
#include <ReplicationFeature/ReplicationFeature.h>

namespace Maho::Gameplay
{
// One authorized peer per route. Route::Inspect returns a borrowed message
// after checking its origin. Send consumes it synchronously. Only state
// images can use independent delivery. Controls always require ordering.
// Recreate this adapter on transport replacement and keep the world's journals.
// The first publication on a new link always starts from a fresh projection.
// Never use a link past Close/OnDetach or on a newly assigned player.
enum class EReplicationMessage : std::uint8_t { Image = 1, Applied, Command, Decision, Rebuild };

struct FReplicationDelivery
{
    ENetworkResult Transport = ENetworkResult::Ok;
    EReplicationResult State = EReplicationResult::Success;
    ECommandResult Command = ECommandResult::Success;
    FCommandDecisions Decisions{};
    bool Retried = false;

    // Duplicates are reported separately, never converted into new work.
    [[nodiscard]] bool Accepted() const noexcept
    {
        return Transport == ENetworkResult::Ok &&
            (State == EReplicationResult::Success || State == EReplicationResult::Duplicate ||
             State == EReplicationResult::Stale || State == EReplicationResult::Unchanged ||
             (State == EReplicationResult::WindowFull && Retried)) &&
            (Command == ECommandResult::Success || Command == ECommandResult::Duplicate ||
             Command == ECommandResult::Stale);
    }
};

template<class TRoute>
class TReplicationLink final
{
public:
    using FEndpoint = typename TRoute::FEndpoint;
    using FEvent = typename TRoute::FEvent;

    TReplicationLink(FReplicationFeature& Owner, FReplicationScope Binding, TRoute In)
        : Feature(Owner), Session(Binding), Route(std::move(In)) {}
    TReplicationLink(const TReplicationLink&) = delete;
    TReplicationLink& operator=(const TReplicationLink&) = delete;

    // Ordered and independent deliveries may share the same send budget.
    // Yield priority only after an admission blocked the other kind. Calls
    // with no work or no credit must not consume a turn.
    // While a preferred image needs shared byte credit, defer the smaller
    // receipt. Retry through AdvancePublisher to preserve this arbitration.
    struct FProgress
    {
        FReplicationDelivery Image;
        ENetworkResult Decisions;
    };
    template<class TWorld, class TProject = std::nullptr_t>
    [[nodiscard]] FProgress AdvancePublisher(FEndpoint& Net, TWorld& World,
        std::size_t StateBudget, TProject&& Project = nullptr)
    {
        if (ImageTurn)
        {
            const auto Window = ImageWindow(Net);
            const bool Shared = !Route.IsMixed() || Window.SharesOrderedCredit;
            auto Image = PublishInWindow(Net, World, StateBudget, std::forward<TProject>(Project), Window, Shared);
            // A credit-limited build can make progress as the queue drains.
            // A permanent route limit, the caller's own budget, a failed
            // Send or a lack of work cannot reserve space for a future image.
            const bool Reserve = Shared && Image.State == EReplicationResult::Budget &&
                Image.Transport == ENetworkResult::BackPressure && StateBudget >= KReplicationHeaderBytes;
            const auto* Inbox = Reserve ? Feature.Received(Session) : nullptr;
            auto Decisions = Inbox && Inbox->Decided() != LastDecision ? ENetworkResult::BackPressure : Flush(Net, 1);
            const bool Sent = Image.Transport == ENetworkResult::Ok &&
                (Image.State == EReplicationResult::Success || Image.Retried);
            if (Sent && Decisions == ENetworkResult::BackPressure) ImageTurn = false;
            return {Image, Decisions};
        }
        const auto Before = LastDecision; // Flush also returns Ok for an empty inbox.
        auto Decisions = Flush(Net, 1);
        auto Image = Publish(Net, World, StateBudget, std::forward<TProject>(Project));
        if (LastDecision != Before && Image.Transport == ENetworkResult::BackPressure) ImageTurn = true;
        return {Image, Decisions};
    }

    // Call at rest after a successful tick. Re-project after backpressure
    // instead of replaying data whose relevance/permission may have changed.
    template<class TWorld, class TProject = std::nullptr_t>
    [[nodiscard]] FReplicationDelivery Publish(FEndpoint& Net, TWorld& World,
        std::size_t StateBudget, TProject&& Project = nullptr)
    {
        return PublishInWindow(Net, World, StateBudget, std::forward<TProject>(Project), ImageWindow(Net), false);
    }

private:
    FDeliveryWindow ImageWindow(const FEndpoint& Net) const noexcept
    {
        if (!Route.IsValid() || !Feature.Received(Session)) return {ENetworkResult::InvalidArgument};
        return Route.Window(Net, ImageDelivery());
    }

    template<class TWorld, class TProject>
    FReplicationDelivery PublishInWindow(FEndpoint& Net, TWorld& World, std::size_t StateBudget,
        TProject&& Project, FDeliveryWindow Window, bool CheckDemand)
    {
        FReplicationDelivery R;
        if (Window.Result != ENetworkResult::Ok) return {Window.Result};
        // When only a receipt fits, distinguish a pending image from an
        // unchanged projection before withholding that last bit of credit.
        if (Window.AvailableBytes < KReplicationHeaderBytes &&
            (!CheckDemand || Window.NoSpace != ENetworkResult::BackPressure ||
                Window.AvailableBytes < KCommandReceiptBytes)) return {Window.NoSpace};
        const auto Limit = (std::min)(StateBudget, Window.AvailableBytes);
        R.State = Feature.Publish(World, Session, Limit, std::forward<TProject>(Project), Rebuild);
        if (R.State == EReplicationResult::Success)
        {
            Rebuild = true;
            R.Transport = Send(Net, EReplicationMessage::Image, Feature.State(Session)->Packet());
            // Local pressure on the independent path can drop a sample.
            // Keep the flight window for repair.
            if (R.Transport == ENetworkResult::Ok ||
                (Route.IsMixed() && R.Transport == ENetworkResult::BackPressure)) Rebuild = false;
        }
        else if (Route.IsMixed() && (R.State == EReplicationResult::WindowFull ||
            R.State == EReplicationResult::Unchanged))
        {
            // A stable final sample or its ACK can be lost. Publish at the
            // caller's retry cadence. Check the projection again before retry.
            const auto Retry = Retries.Select(*Feature.State(Session), Limit);
            if (!Retry.Packet.empty())
            {
                if (Retry.Packet.size() > Limit) R.State = EReplicationResult::Budget;
                else
                {
                    R.Transport = Send(Net, EReplicationMessage::Image, Retry.Packet);
                    // The advertised credit is not a reservation. A larger
                    // speculative send must not block a usable smaller head.
                    if (R.Transport == ENetworkResult::BackPressure && !Retry.SmallerHead.empty())
                        R.Transport = Send(Net, EReplicationMessage::Image, Retry.SmallerHead);
                    R.Retried = R.Transport == ENetworkResult::Ok;
                    if (R.Retried) Retries.Accepted(Retry.Head);
                }
            }
        }
        if (R.State == EReplicationResult::Budget && Limit < StateBudget)
            R.Transport = Window.NoSpace;
        return R;
    }

public:
    // Publisher receives the reverse path. Decisions remain a domain operation.
    [[nodiscard]] FReplicationDelivery Receive(const FEvent& Event)
    {
        const auto Message = Route.Inspect(Event);
        if (!Message || Message->Delivery != EDelivery::Ordered || Message->Body.empty() ||
            !Feature.Received(Session)) return Invalid();
        FReplicationDelivery R;
        const auto Body = Message->Body;
        switch (EReplicationMessage(Message->Tag))
        {
        case EReplicationMessage::Rebuild:
            if (!std::ranges::equal(Body, SessionBytes())) return Invalid();
            Rebuild = true;
            break;
        case EReplicationMessage::Applied:
            R.State = Feature.Confirm(Session, Body);
            break;
        case EReplicationMessage::Command:
            R.Command = Feature.ReceiveCommand(Session, Body);
            if (R.Command == ECommandResult::Stale) LastDecision = 0;
            break;
        default: return Invalid();
        }
        return R;
    }

    // Subscriber validates and materializes images on the world driver.
    template<class TWorld, class TPrepare = std::nullptr_t>
    [[nodiscard]] FReplicationDelivery Receive(const FEvent& Event, TWorld& World, TPrepare&& Prepare = nullptr)
    {
        const auto Message = Route.Inspect(Event);
        if (!Message || Message->Body.empty()) return Invalid();
        const auto Kind = EReplicationMessage(Message->Tag);
        if (Message->Delivery != DeliveryOf(Kind)) return Invalid();
        auto* Out = Feature.Commands(Session);
        if (!Out) return Invalid();
        FReplicationDelivery R;
        const auto Body = Message->Body;
        switch (Kind)
        {
        case EReplicationMessage::Image:
            R.State = Feature.Apply(World, Session, Body, std::forward<TPrepare>(Prepare));
            if (R.State == EReplicationResult::Duplicate || R.State == EReplicationResult::Stale) LastApplied = 0;
            if (R.State == EReplicationResult::NeedFull) RequestImage = true;
            if (R.State == EReplicationResult::BasePending)
            {
                // On an independent path the base may still be in flight. Preserve
                // the confirmed prefix. A full window or unchanged tail causes
                // the sender to retry the oldest unconfirmed image.
                if (Route.IsMixed()) LastApplied = 0;
                else RequestImage = true;
            }
            if (R.State == EReplicationResult::Success && Feature.State(Session)->Current().Full)
                RequestImage = false;
            break;
        case EReplicationMessage::Decision:
            R.Command = Feature.ConfirmCommands(Session, Body, R.Decisions);
            break;
        default: return Invalid();
        }
        return R;
    }

    // After a rejected application, request recovery when the domain is ready.
    // Missing ordered bases request it automatically. A publisher can always
    // force a fresh image. Neither path reuses an obsolete permission set.
    void RequestRebuild() noexcept
    {
        if (Feature.Received(Session)) Rebuild = true;
        else RequestImage = true;
    }
    [[nodiscard]] bool NeedsPublication() const noexcept { return Rebuild && Feature.Received(Session); }

    // Progress at most Limit messages, independently per peer. A local enqueue
    // does not retire commands. Resume with a new link to resend undecided input.
    [[nodiscard]] ENetworkResult Flush(FEndpoint& Net, std::size_t Limit)
    {
        if (!Route.IsValid() || !Limit) return ENetworkResult::InvalidArgument;
        if (const auto* Inbox = Feature.Received(Session))
        {
            if (Inbox->Decided() == LastDecision) return ENetworkResult::Ok;
            const auto R = Send(Net, EReplicationMessage::Decision, Inbox->Receipt());
            if (R == ENetworkResult::Ok) LastDecision = Inbox->Decided();
            return R;
        }
        const auto* Out = Feature.Commands(Session);
        if (!Out) return ENetworkResult::InvalidArgument;
        if (RequestImage)
        {
            const auto R = Send(Net, EReplicationMessage::Rebuild, SessionBytes());
            if (R != ENetworkResult::Ok) return R;
            RequestImage = false;
            if (!--Limit) return R;
        }
        const auto* State = Feature.State(Session);
        const auto Applied = State->Current().Sequence;
        if (LastCommand < Out->Confirmed()) LastCommand = Out->Confirmed();
        // Reconsider both lanes after every admission, including inside a
        // single batch. Failed sends leave the cursor and next turn intact.
        for (; Limit; --Limit)
        {
            const auto Next = LastCommand - Out->Confirmed();
            const bool HasCommand = Next < Out->Pending();
            if (Applied != LastApplied && (!CommandTurn || !HasCommand))
            {
                const auto R = Send(Net, EReplicationMessage::Applied, State->Ack());
                if (R != ENetworkResult::Ok) return R;
                LastApplied = Applied;
                CommandTurn = true;
                continue;
            }
            if (!HasCommand) break;
            const auto R = Send(Net, EReplicationMessage::Command, Out->Packet(static_cast<std::size_t>(Next)));
            if (R != ENetworkResult::Ok) return R;
            ++LastCommand;
            CommandTurn = false;
        }
        return ENetworkResult::Ok;
    }

private:
    std::array<std::byte, 28> SessionBytes() const noexcept
    {
        std::array<std::byte, 28> Bytes{};
        std::size_t I = 0;
        auto Append = [&](auto V)
        {
            for (std::size_t N = sizeof(V); N; --N) Bytes[I++] = std::byte(V >> ((N - 1) * 8));
        };
        Append(Session.World);
        Append(Session.Epoch);
        Append(Session.Observer);
        Append(Session.Schema);
        return Bytes;
    }
    static FReplicationDelivery Invalid() noexcept { return {ENetworkResult::InvalidArgument}; }
    EDelivery ImageDelivery() const noexcept
    {
        return Route.IsMixed() ? EDelivery::Independent : EDelivery::Ordered;
    }
    EDelivery DeliveryOf(EReplicationMessage Kind) const noexcept
    {
        return Kind == EReplicationMessage::Image ? ImageDelivery() : EDelivery::Ordered;
    }
    ENetworkResult Send(FEndpoint& Net, EReplicationMessage Kind, std::span<const std::byte> Body)
    {
        if (Body.empty()) return ENetworkResult::InvalidArgument;
        return Route.Send(Net, {DeliveryOf(Kind), std::byte(Kind), Body});
    }

    FReplicationFeature& Feature;
    const FReplicationScope Session;
    TRoute Route;
    FReplicationRetryCursor Retries;
    bool Rebuild = true, RequestImage = false, CommandTurn = false, ImageTurn = false;
    std::uint64_t LastApplied = 0, LastDecision = 0, LastCommand = 0;
};
} // namespace Maho::Gameplay
