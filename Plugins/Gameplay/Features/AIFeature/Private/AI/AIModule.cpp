// Copyright (c) 2026 Maho Engine contributors.
#include <AI/IAI.h>
#include <Core/Module/Module.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#if defined(MAHO_AI_SEGMENTED_STORAGE)
#include <deque>
#include <map>
#endif
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace
{
using namespace Maho;
constexpr auto None = std::numeric_limits<std::uint32_t>::max();

struct FState
{
    std::uint32_t Action;
    std::vector<FAITransition> Rules;
};
struct FProgram
{
    std::vector<FState> States;
    std::size_t Users = 0;
};

// State entry can be much later than world creation. Preserve both the
// sub-clock delta and its rounding error when a step is split across ticks.
struct FTime
{
    double Seconds = 0;
    double Remainder = 0;
    double Residual = 0;

    // TwoSum: keep the rounded sum in Value and return the lost part.
    static double Add(double& Value, double Delta) noexcept
    {
        const double Sum = Value + Delta;
        const double Added = Sum - Value;
        const double Lost = (Value - (Sum - Added)) + (Delta - Added);
        Value = Sum;
        return Lost;
    }

    bool Advance(double Delta) noexcept
    {
        if (Delta < 0 || !std::isfinite(Seconds + Delta)) { return false; }
        if (Delta == 0) { return true; }
        auto Next = *this;
        const double Lost = Add(Next.Seconds, Delta);
        Next.Residual += Add(Next.Remainder, Lost);
        Next.Remainder = Add(Next.Seconds, Next.Remainder);
        if (!std::isfinite(Next.Seconds)) { return false; }
        Next.Residual = Add(Next.Remainder, Next.Residual);
        *this = Next;
        return true;
    }

    double Since(const FTime& Start) const noexcept
    {
        // Across a carry, the two remainders can almost cancel a whole
        // clock increment. Apply their rounding error after cancellation.
        double Fraction = Remainder;
        const double Lost = Add(Fraction, -Start.Remainder);
        return ((Seconds - Start.Seconds) + Fraction) + (Lost + (Residual - Start.Residual));
    }
};

struct FAgent
{
    FProgram* Program = nullptr;
    std::uint32_t Generation = 1;
    std::uint32_t State = 0;
    std::uint64_t Facts = 0;
    std::uint64_t Revision = 0;
    std::uint64_t FactsRevision = 0;
    std::uint64_t ConsumedFactsRevision = 0;
    double EvaluatedAt = 0;
    FTime Entered;
    // Intrusive indices allow cancellation and fact coalescing without allocating during Tick.
    std::uint32_t Next = None;
    std::uint32_t Prev = None;
    bool Queued = false;
};

class FAIWorld final : public IAIWorld
{
public:
    FAIWorld(const FAIWorldDesc& Desc, std::uint64_t Id, const std::atomic<bool>& Live)
        : Accepting(Live), World(Id), Dimension(Desc.Dimension), Name(Desc.Name),
          Capacity(Desc.MaxAgents), Budget(Desc.ThinkBudgetMs), Limit(Desc.MaxDecisionsPerTick) {}

    std::string_view GetName() const noexcept override { return Name; }
    ESpaceDimType GetDimension() const noexcept override { return Dimension; }
    std::size_t GetActiveAgentCount() const noexcept override { return Count; }
    FAITickStats GetLastTickStats() const noexcept override { return Stats; }

    FAIProgramHandle CreateProgram(std::span<const FAIStateDesc> States) noexcept override
    {
        if (!Accepting || States.empty() || States.size() > None || !NextProgram) { return {}; }
        try
        {
            FProgram Program;
            Program.States.reserve(States.size());
            for (const auto& State : States)
            {
                for (const auto& Rule : State.Transitions)
                {
                    if (Rule.NextState >= States.size() || (Rule.RequiredFacts & Rule.ForbiddenFacts)
                        || !std::isfinite(Rule.MinimumStateSeconds) || Rule.MinimumStateSeconds < 0)
                    {
                        return {};
                    }
                }
                Program.States.push_back({State.Action, {State.Transitions.begin(), State.Transitions.end()}});
            }
            Programs.emplace(NextProgram, std::move(Program));
            return {World, NextProgram++};
        }
        catch (...) { return {}; }
    }

    bool DestroyProgram(FAIProgramHandle Handle) noexcept override
    {
        if (Handle.World != World) { return false; }
        const auto It = Programs.find(Handle.Id);
        if (It == Programs.end() || It->second.Users) { return false; }
        Programs.erase(It);
        return true;
    }

    FAIAgentHandle CreateAgent(FAIProgramHandle Handle, std::uint64_t Facts,
        std::uint32_t Initial) noexcept override
    {
        if (!Accepting || Handle.World != World || Count >= Capacity) { return {}; }
        const auto It = Programs.find(Handle.Id);
        if (It == Programs.end() || Initial >= It->second.States.size()) { return {}; }
        // Allocate only when increasing the peak possible transition count. An agent
        // advances at most once per tick. No allocation or failure after admission.
        if (Count == Transitions.size() && (!Limit || Count < Limit))
        {
            try { Transitions.emplace_back(); }
            catch (...) { return {}; }
        }
        auto Index = Free;
        if (Free == None)
        {
            if (Agents.size() == None) { return {}; }
            Index = static_cast<std::uint32_t>(Agents.size());
            try { Agents.emplace_back(); }
            catch (...) { return {}; }
        }
        else { Free = Agents[Index].Next; }
        auto& A = Agents[Index];
        A.Program = &It->second;
        ++A.Program->Users;
        ++Count;
        A.Facts = Facts;
        A.Entered = Time;
        A.State = Initial;
        A.Revision = 1;
        A.FactsRevision = 1;
        A.ConsumedFactsRevision = 0;
        A.EvaluatedAt = 0;
        Enqueue(Index);
        return {Index, A.Generation, World};
    }

    bool DestroyAgent(FAIAgentHandle Handle) noexcept override
    {
        if (!Valid(Handle)) { return false; }
        auto& A = Agents[Handle.Index];
        if (A.Queued) { Unlink(A); }
        --A.Program->Users;
        --Count;
        A.Program = nullptr;
        // Exhausted slots remain unbound forever. Creation may still use other slots.
        if (A.Generation != std::numeric_limits<std::uint32_t>::max())
        {
            ++A.Generation;
            A.Next = Free;
            Free = Handle.Index;
        }
        return true;
    }

    bool SetFacts(FAIAgentHandle Handle, std::uint64_t Facts) noexcept override
    {
        if (!Accepting || !Valid(Handle)) { return false; }
        auto& A = Agents[Handle.Index];
        if (A.Facts != Facts)
        {
            if (A.FactsRevision == std::numeric_limits<std::uint64_t>::max()) { return false; }
            ++A.FactsRevision;
            A.Facts = Facts;
            Enqueue(Handle.Index);
        }
        return true;
    }

    bool GetDecision(FAIAgentHandle Handle, FAIDecision& Out) const noexcept override
    {
        if (!Valid(Handle)) { return false; }
        const auto& A = Agents[Handle.Index];
        Out = {A.State, A.Program->States[A.State].Action, A.Revision, Handle,
            A.FactsRevision, A.ConsumedFactsRevision, A.EvaluatedAt};
        return true;
    }

    std::span<const FAIAgentHandle> Tick(const FSimulationClock& Clock) noexcept override
    {
        if (!Accepting) { return {}; }
        Stats = {};
        Stats.Pending = Pending;
        if (!Time.Advance(Clock.DeltaTime))
        {
            Stats.InvalidClock = true;
            return {};
        }
        if (!Pending) { return {}; }
        using FClock = std::chrono::steady_clock;
        const auto Start = Budget > 0 ? FClock::now() : FClock::time_point{};
        // A transition or pending timer can enqueue again, but never runs twice in this tick.
        const auto Available = Pending;
        for (; Stats.Evaluated < Available; ++Stats.Evaluated)
        {
            if ((Limit && Stats.Evaluated >= Limit)
                || (Budget > 0 && Stats.Evaluated
                    && std::chrono::duration<double, std::milli>(FClock::now() - Start).count() >= Budget))
            {
                Stats.BudgetExhausted = true;
                break;
            }
            const auto Index = Head;
            auto& A = Agents[Index];
            Unlink(A);
            A.ConsumedFactsRevision = A.FactsRevision;
            A.EvaluatedAt = Time.Seconds;
            const auto& States = A.Program->States;
            bool Revisit = false;
            for (const auto& Rule : States[A.State].Rules)
            {
                if ((A.Facts & Rule.RequiredFacts) != Rule.RequiredFacts || (A.Facts & Rule.ForbiddenFacts))
                {
                    continue;
                }
                if (Rule.MinimumStateSeconds > 0 && Time.Since(A.Entered) < Rule.MinimumStateSeconds)
                {
                    Revisit = true;
                    continue;
                }
                if (Rule.NextState != A.State)
                {
                    A.State = Rule.NextState;
                    ++A.Revision;
                    A.Entered = Time;
                    Transitions[Stats.Changed++] = {Index, A.Generation, World};
                    Revisit = !States[Rule.NextState].Rules.empty();
                }
                break;
            }
            if (Revisit) { Enqueue(Index); }
        }
        Stats.Pending = Pending;
        return {Transitions.data(), Stats.Changed};
    }

private:
    bool Valid(FAIAgentHandle H) const noexcept
    {
        return H.World == World && H.Index < Agents.size() && Agents[H.Index].Program
            && Agents[H.Index].Generation == H.Generation;
    }

    void Enqueue(std::uint32_t Index) noexcept
    {
        auto& A = Agents[Index];
        if (A.Queued) { return; }
        A.Prev = Tail;
        A.Next = None;
        A.Queued = true;
        if (Tail != None) { Agents[Tail].Next = Index; }
        else { Head = Index; }
        Tail = Index;
        ++Pending;
    }

    void Unlink(FAgent& A) noexcept
    {
        if (A.Prev != None) { Agents[A.Prev].Next = A.Next; }
        else { Head = A.Next; }
        if (A.Next != None) { Agents[A.Next].Prev = A.Prev; }
        else { Tail = A.Prev; }
        A.Queued = false;
        --Pending;
    }

    const std::atomic<bool>& Accepting;
    const std::uint64_t World;
    const ESpaceDimType Dimension;
    const std::string Name;
    const std::uint32_t Capacity;
    const double Budget;
    const std::uint32_t Limit;
    FTime Time;
    std::uint64_t NextProgram = 1;
    std::uint32_t Count = 0, Pending = 0, Head = None, Tail = None, Free = None;
    FAITickStats Stats{};
    std::vector<FAIAgentHandle> Transitions;
#if defined(MAHO_AI_SEGMENTED_STORAGE)
    std::map<std::uint64_t, FProgram> Programs;
    std::deque<FAgent> Agents;
#else
    std::unordered_map<std::uint64_t, FProgram> Programs;
    std::vector<FAgent> Agents;
#endif
};

class FAIModule final : public IModule, public IAIService
{
public:
    bool Startup(FModuleContext& Context) override
    {
        Accepting = true;
        return Context.Services.Register<IAIService>(this);
    }

    void RequestStop(FModuleContext&) noexcept override { Accepting = false; }

    void Shutdown(FModuleContext& Context) noexcept override
    {
        Accepting = false;
        Context.Services.Unregister<IAIService>(this);
        Worlds.clear();
        Count = 0;
    }

    IAIWorld* CreateWorld(const FAIWorldDesc& Desc) noexcept override
    {
        if (!Accepting || !Desc.MaxAgents || !std::isfinite(Desc.ThinkBudgetMs)
            || Desc.ThinkBudgetMs < 0 || Desc.Dimension > ESpaceDimType::Space3D) { return nullptr; }
        try
        {
            std::lock_guard Lock(Mutex);
            if (!Accepting || NextWorld == 0) { return nullptr; }
            auto NewWorld = std::make_unique<FAIWorld>(Desc, NextWorld++, Accepting);
            auto* Result = NewWorld.get();
            Worlds.emplace(Result, std::move(NewWorld));
            Count = Worlds.size();
            return Result;
        }
        catch (...) { return nullptr; }
    }

    bool DestroyWorld(IAIWorld* Instance) noexcept override
    {
        try
        {
            std::lock_guard Lock(Mutex);
            if (!Worlds.erase(Instance)) { return false; }
            Count = Worlds.size();
            return true;
        }
        catch (...) { return false; }
    }

    std::size_t GetWorldCount() const noexcept override { return Count.load(); }

private:
    std::atomic<bool> Accepting{false};
    std::mutex Mutex;
    std::uint64_t NextWorld = 1;
    std::atomic<std::size_t> Count{0};
    std::unordered_map<IAIWorld*, std::unique_ptr<FAIWorld>> Worlds;
};
} // namespace

MAHO_IMPLEMENT_MODULE(FAIModule, "AI", nullptr)
