// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace Maho::ComputeParticles
{
// Closed-form consumers can use the same identity and event window as stateful ones.
// Steps are half-open. Generation changes on restart, never on render or retry.
struct FIdentity
{
    std::uint64_t Step{}, Sequence{};
    std::uint32_t Ordinal{}, Generation{};
    auto operator<=>(const FIdentity&) const = default;
};

struct FSchedule
{
    std::uint32_t Lifetime{}, MaxPerStep{}, MaxBirths{}, Capacity{};
    [[nodiscard]] bool Valid() const noexcept
    {
        return Lifetime && MaxPerStep && MaxBirths && Capacity/MaxBirths/MaxPerStep>=Lifetime;
    }
    bool operator==(const FSchedule&) const = default;
};

template<class... TColumns>
class TDataSet
{
    static_assert(sizeof...(TColumns)>0);
    // vector reallocation must preserve all existing values if a move throws.
    static_assert(((std::is_copy_constructible_v<TColumns> || std::is_nothrow_move_constructible_v<TColumns>) && ...));
public:
    using FRow=std::tuple<TColumns...>;

    explicit TDataSet(std::size_t Limit=0) : Bound(Limit) {}
    [[nodiscard]] std::size_t Size() const noexcept { return Ids.size(); }
    [[nodiscard]] std::size_t Capacity() const noexcept { return Bound; }
    [[nodiscard]] const auto& Keys() const noexcept { return Ids; }
    // A row index is valid only in this snapshot. Resolve the key again after compaction.
    [[nodiscard]] std::optional<std::size_t> Find(FIdentity Key) const noexcept
    {
        const auto It=std::lower_bound(Ids.begin(),Ids.end(),Key);
        if (It==Ids.end() || *It!=Key) return {};
        return static_cast<std::size_t>(It-Ids.begin());
    }
    template<std::size_t I> [[nodiscard]] const auto& Column() const noexcept { return std::get<I>(Values); }
    [[nodiscard]] FRow Read(std::size_t I) const
    {
        return std::apply([I](const auto&... Column){return FRow{Column.at(I)...};},Values);
    }
    bool Reserve(std::size_t Count)
    {
        if (Count>Bound || Count>Ids.max_size() ||
            !std::apply([Count](const auto&... Column){return ((Count<=Column.max_size()) && ...);},Values))
            return false;
        Ids.reserve(Count);
        std::apply([Count](auto&... Column){ (Column.reserve(Count),...); },Values);
        return true;
    }
    // A failed field construction cannot expose unequal column lengths.
    bool Append(FIdentity Key,FRow Row)
    {
        if (!Key.Generation || Size()>=Bound ||
            (!Ids.empty() && (Ids.back()>=Key || Ids.back().Generation!=Key.Generation))) return false;
        try
        {
            Push(std::move(Row),std::index_sequence_for<TColumns...>{});
            Ids.push_back(Key);
        }
        catch (...)
        {
            Rollback(Size());
            throw;
        }
        return true;
    }
    bool operator==(const TDataSet&) const = default;
private:
    template<class E,class D,class S>
    friend bool EmitBurst(const E&,std::uint32_t,std::uint32_t,D&,S&&);
    void Rollback(std::size_t Count) noexcept
    {
        const auto Trim=[Count](auto& Column){while (Column.size()>Count) Column.pop_back();};
        std::apply([&](auto&... Column){ (Trim(Column),...); },Values);
        Trim(Ids);
    }
    template<std::size_t... I> void Push(FRow&& Row,std::index_sequence<I...>)
    {
        (std::get<I>(Values).push_back(std::get<I>(std::move(Row))),...);
    }
    std::size_t Bound{};
    std::vector<FIdentity> Ids;
    std::tuple<std::vector<TColumns>...> Values;
};

// An event supplies Step, Sequence and value equality, including all algorithm inputs.
// The same key and payload may be redelivered. A conflicting payload is rejected.
// Each incoming span is bounded independently of the retained window.
template<class TEvent>
class TEventHistory
{
public:
    [[nodiscard]] bool Ready() const noexcept { return Initialized; }
    [[nodiscard]] std::uint64_t Now() const noexcept { return Current; }
    [[nodiscard]] const FSchedule& Schedule() const noexcept { return Plan; }
    [[nodiscard]] std::span<const TEvent> Events() const noexcept { return Ordered; }

    bool Merge(FSchedule Rules,std::uint64_t Step,std::span<const TEvent> Batch)
    {
        return Build(Rules,Step,Batch,{},*this);
    }
    bool operator==(const TEventHistory&) const = default;
private:
    template<class E,class D> friend class TSimulation;
    // Sort only the incoming span. Deferred is already ordered by the child sink.
    // Out may alias the source, including its borrowed spans.
    bool Build(FSchedule Rules,std::uint64_t Step,std::span<const TEvent> Batch,
               std::span<const TEvent> Deferred,TEventHistory& Out) const
    {
        if (!Rules.Valid() || (Initialized && (Step<Current || Rules!=Plan)) ||
            Batch.size()>Rules.Capacity/Rules.MaxBirths || Deferred.size()>Rules.MaxPerStep) return false;
        const auto Before=[](const TEvent& A,const TEvent& B){
            return std::tie(A.Step,A.Sequence)<std::tie(B.Step,B.Sequence);
        };
        const auto First=Step>=Rules.Lifetime ? Step-Rules.Lifetime+1 : 0;
        auto Old=std::lower_bound(Ordered.begin(),Ordered.end(),First,
            [](const TEvent& E,std::uint64_t At){return E.Step<At;});
        if (Batch.empty() && Deferred.empty() && Old==Ordered.begin() && &Out==this)
        {
            Out.Current=Step;
            Out.Plan=Rules;
            Out.Initialized=true;
            return true;
        }
        std::vector<TEvent> Delta;
        if (!std::is_sorted(Batch.begin(),Batch.end(),Before))
        {
            Delta.assign(Batch.begin(),Batch.end());
            std::sort(Delta.begin(),Delta.end(),Before);
            Batch=Delta;
        }
        if (!Batch.empty() && Batch.back().Step>Step) return false;
        while (!Batch.empty() && Batch.front().Step<First) Batch=Batch.subspan(1);
        std::vector<TEvent> Work;
        const auto Limit=static_cast<std::size_t>(Rules.Lifetime)*Rules.MaxPerStep;
        auto Count=static_cast<std::size_t>(Ordered.end()-Old);
        Count+=std::min(Batch.size(),Limit-Count);
        Count+=std::min(Deferred.size(),Limit-Count);
        if (Count>Work.max_size()) return false;
        Work.reserve(Count);
        std::uint32_t InStep=0;
        const auto Append=[&](const TEvent& E)
        {
            if (Work.empty() || Work.back().Step!=E.Step) InStep=0;
            else if (Work.back().Sequence==E.Sequence) return Work.back()==E;
            if (InStep==Rules.MaxPerStep) return false;
            ++InStep;
            Work.push_back(E);
            return true;
        };
        while (Old!=Ordered.end() || !Batch.empty() || !Deferred.empty())
        {
            // Deferred events target the new step and cannot precede retained events.
            if (Old!=Ordered.end() && (Batch.empty() || Before(*Old,Batch.front())))
            {
                if (!Append(*Old++)) return false;
            }
            else
            {
                auto& Next=Batch.empty() || (!Deferred.empty() && Before(Deferred.front(),Batch.front()))
                    ? Deferred : Batch;
                if (!Append(Next.front())) return false;
                Next=Next.subspan(1);
            }
        }
        Out.Ordered=std::move(Work);
        Out.Current=Step;
        Out.Plan=Rules;
        Out.Initialized=true;
        return true;
    }
    std::vector<TEvent> Ordered;
    std::uint64_t Current{};
    FSchedule Plan{};
    bool Initialized{};
};

// Spawn initializes the supplied row only. All rows from a failed burst are rolled back.
template<class TEvent,class TData,class TSpawn>
[[nodiscard]] bool EmitBurst(const TEvent& Event,std::uint32_t Generation,std::uint32_t Count,
                             TData& Candidate,TSpawn&& Spawn)
{
    const auto Start=Candidate.Size();
    if (!Generation || Count>Candidate.Capacity()-Start) return false;
    try
    {
        for (std::uint32_t I=0; I<Count; ++I)
        {
            typename TData::FRow Row{};
            const FIdentity Key{Event.Step,Event.Sequence,I,Generation};
            if (!Spawn(Key,Row) || !Candidate.Append(Key,std::move(Row)))
            {
                Candidate.Rollback(Start);
                return false;
            }
        }
    }
    catch (...)
    {
        Candidate.Rollback(Start);
        throw;
    }
    return true;
}
} // namespace Maho::ComputeParticles
