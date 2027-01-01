// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeParticles/DataSet.h>
#include <limits>
#include <map>
#include <optional>

namespace Maho::ComputeParticles
{
enum class EResponse { Keep, Retire, Reject };

// Capture when queuing input. A ticket is scoped to its simulation owner.
struct FStepTicket
{
    std::uint64_t Step{};
    std::uint32_t Generation{};
    bool operator==(const FStepTicket&) const = default;
};

// The confirmed value is immutable during evaluation. Publish the returned candidate only
// after every consumer accepts it. An FRun may own this decision through Commit/Cancel.
// Kernels receive copies of previous rows and a bounded sink for next-step events.
template<class TEvent,class TData>
class TSimulation
{
    struct FFixedBurst {};
public:
    [[nodiscard]] const TData& Rows() const noexcept { return Active; }
    [[nodiscard]] const auto& Events() const noexcept { return History; }
    [[nodiscard]] std::span<const TEvent> Pending() const noexcept { return Deferred; }
    [[nodiscard]] std::uint32_t Generation() const noexcept { return Epoch; }
    [[nodiscard]] FStepTicket Ticket(std::uint64_t Step) const noexcept { return {Step,Epoch}; }
    bool operator==(const TSimulation&) const = default;

    bool Restart()
    {
        if (Epoch==std::numeric_limits<std::uint32_t>::max()) return false;
        const auto Next=Epoch+1;
        *this=TSimulation{};
        Epoch=Next;
        return true;
    }

    // A bare step identifies only the first generation. After Restart every
    // caller must submit the original ticket, never retag an old event batch.
    template<class TSpawn,class TUpdate>
    [[nodiscard]] bool Advance(FSchedule Rules,std::uint64_t Step,std::span<const TEvent> Batch,
                               TSpawn&& Spawn,TUpdate&& Update,TSimulation& Out) const
    {
        return Advance(Rules,FStepTicket{Step,1},Batch,
                       std::forward<TSpawn>(Spawn),std::forward<TUpdate>(Update),Out);
    }

    template<class TSpawn,class TUpdate>
    [[nodiscard]] bool Advance(FSchedule Rules,FStepTicket At,std::span<const TEvent> Batch,
                               TSpawn&& Spawn,TUpdate&& Update,TSimulation& Out) const
    {
        return Advance(Rules,At,Batch,FFixedBurst{},
                       std::forward<TSpawn>(Spawn),std::forward<TUpdate>(Update),Out);
    }

    // Count is evaluated once for each newly accepted source, including deferred
    // children. Zero consumes the event without emitting a row. Replaying or adding
    // other sources in the same step must never reconsider a consumed zero burst.
    template<class TCount,class TSpawn,class TUpdate>
    [[nodiscard]] bool Advance(FSchedule Rules,FStepTicket At,std::span<const TEvent> Batch,
                               TCount&& Count,TSpawn&& Spawn,TUpdate&& Update,TSimulation& Out) const
    {
        constexpr bool Variable=!std::is_same_v<std::remove_cvref_t<TCount>,FFixedBurst>;
        if (At.Generation!=Epoch) return false;
        const auto Step=At.Step;
        if (!Rules.Valid() || Batch.size()>Rules.Capacity/Rules.MaxBirths) return false;
        if (History.Ready() && (Variable!=CountsPerEvent || Rules!=History.Schedule() ||
            Step<History.Now() || Step-History.Now()>1)) return false;
        for (const auto& E:Batch) if (E.Step!=Step) return false;
        const bool Same=History.Ready() && Step==History.Now();
        if (Same && Batch.empty())
        {
            if (&Out!=this) Out=TSimulation(*this);
            return true;
        }
        TSimulation Next;
        Next.Epoch=Epoch;
        Next.CountsPerEvent=Variable;
        if (!History.Build(Rules,Step,Batch,Same ? std::span<const TEvent>{} : Pending(),Next.History))
            return false;
        if (Same && Next.History.Events().size()==History.Events().size())
        {
            if (&Out!=this) Out=TSimulation(*this);
            return true;
        }
        if (Same)
        {
            Next.Deferred=Deferred;
            Next.DeferredBirths=DeferredBirths;
        }

        bool Accepted=true;
        std::optional<std::map<std::uint64_t,TEvent>> Reordered;
        const auto Queue=[&](TEvent Child)
        {
            if (!Accepted || Step==std::numeric_limits<std::uint64_t>::max() || Child.Step!=Step+1)
                return Accepted=false;
            auto& Children=Next.Deferred;
            if (!Reordered && (Children.empty() || Children.back().Sequence<=Child.Sequence))
            {
                if (!Children.empty() && Children.back().Sequence==Child.Sequence)
                    return Accepted=(Children.back()==Child);
                if (Children.size()>=Rules.MaxPerStep) return Accepted=false;
                Children.push_back(std::move(Child));
                return true;
            }
            // Avoid shifting all existing payloads for each out-of-order child.
            if (!Reordered)
            {
                Reordered.emplace();
                for (auto& E:Children) Reordered->emplace_hint(Reordered->end(),E.Sequence,std::move(E));
                Children.clear();
            }
            const auto It=Reordered->lower_bound(Child.Sequence);
            if (It!=Reordered->end() && It->first==Child.Sequence) return Accepted=(It->second==Child);
            if (Reordered->size()>=Rules.MaxPerStep) return Accepted=false;
            Reordered->emplace_hint(It,Child.Sequence,std::move(Child));
            return true;
        };

        Next.Active=TData(Rules.Capacity);
        const auto Events=Next.History.Events();
        const auto Earlier=[](const auto& Item,std::uint64_t AtStep){return Item.Step<AtStep;};
        const auto BirthBegin=std::lower_bound(Events.begin(),Events.end(),Step,Earlier);
        const auto& Keys=Active.Keys();
        const auto First=Step>=Rules.Lifetime ? Step-Rules.Lifetime+1 : 0;
        const auto Alive=std::lower_bound(Keys.begin(),Keys.end(),First,Earlier);
        const auto PriorEnd=Same ? std::lower_bound(Alive,Keys.end(),Step,Earlier) : Keys.end();
        // Validate before invoking update or spawn. A sparse event stream can have
        // a very high per-source ceiling, so reserve the actual number requested.
        std::vector<std::uint32_t> Counts;
        auto Needed=static_cast<std::size_t>(PriorEnd-Alive);
        if constexpr (Variable)
        {
            const auto Old=History.Events();
            auto Previous=Same ? std::lower_bound(Old.begin(),Old.end(),Step,Earlier) : Old.end();
            std::size_t Child=0;
            Needed+=static_cast<std::size_t>(Keys.end()-PriorEnd);
            Counts.reserve(static_cast<std::size_t>(Events.end()-BirthBegin));
            for (auto It=BirthBegin; It!=Events.end(); ++It)
            {
                if (Previous!=Old.end() && Previous->Sequence==It->Sequence)
                {
                    ++Previous;
                    Counts.push_back(0);
                    continue;
                }
                if (!Same && Child<Deferred.size() && Deferred[Child].Sequence==It->Sequence)
                {
                    // The parent already validated and committed this count.
                    // A matching external redelivery shares the same birth.
                    Counts.push_back(DeferredBirths[Child++]);
                }
                else
                {
                    const auto N=Count(*It);
                    if (!std::in_range<std::uint32_t>(N) || static_cast<std::uint32_t>(N)>Rules.MaxBirths)
                        return false;
                    Counts.push_back(static_cast<std::uint32_t>(N));
                }
                Needed+=Counts.back();
            }
        }
        else Needed+=static_cast<std::size_t>(Events.end()-BirthBegin)*Rules.MaxBirths;
        if (!Next.Active.Reserve(Needed)) return false;
        auto Index=static_cast<std::size_t>(Alive-Keys.begin());
        for (; Index<Active.Size(); ++Index)
        {
            const auto Key=Active.Keys()[Index];
            if (Key.Step==Step) break;
            auto Row=Active.Read(Index);
            if (!Same)
            {
                const auto Decision=Update(Key,Row,Queue);
                if (!Accepted || Decision==EResponse::Reject) return false;
                if (Decision==EResponse::Retire) continue;
                if (Decision!=EResponse::Keep) return false;
            }
            if (!Next.Active.Append(Key,std::move(Row))) return false;
        }

        if (Reordered)
        {
            Next.Deferred.reserve(Reordered->size());
            for (auto& Entry:*Reordered) Next.Deferred.push_back(std::move(Entry.second));
        }
        // Never publish an event whose count would block the next step. Resolve
        // after sorting and deduplication so each child is counted exactly once.
        if constexpr (Variable)
        {
            if (!Same)
            {
                Next.DeferredBirths.reserve(Next.Deferred.size());
                for (const auto& Event:Next.Deferred)
                {
                    const auto N=Count(Event);
                    if (!std::in_range<std::uint32_t>(N) || static_cast<std::uint32_t>(N)>Rules.MaxBirths)
                        return false;
                    Next.DeferredBirths.push_back(static_cast<std::uint32_t>(N));
                }
            }
        }
        // A late event at the confirmed step inserts only its own burst. Existing births
        // retain their columns. Repeating a step never integrates a survivor twice.
        for (auto It=BirthBegin; It!=Events.end(); ++It)
        {
            const auto& Event=*It;
            if (Index<Active.Size() && Active.Keys()[Index].Sequence==Event.Sequence)
            {
                while (Index<Active.Size() && Active.Keys()[Index].Sequence==Event.Sequence)
                {
                    if (!Next.Active.Append(Active.Keys()[Index],Active.Read(Index))) return false;
                    ++Index;
                }
            }
            else
            {
                auto N=Rules.MaxBirths;
                if constexpr (Variable) N=Counts[static_cast<std::size_t>(It-BirthBegin)];
                if (!EmitBurst(Event,Epoch,N,Next.Active,
                    [&](FIdentity Key,typename TData::FRow& Row){return Spawn(Event,Key,Row);}))
                    return false;
            }
        }
        if (Index!=Active.Size()) return false;
        Out=std::move(Next);
        return true;
    }
private:
    TEventHistory<TEvent> History;
    TData Active{};
    std::vector<TEvent> Deferred;
    std::vector<std::uint32_t> DeferredBirths;
    std::uint32_t Epoch{1};
    bool CountsPerEvent{};
};
} // namespace Maho::ComputeParticles
