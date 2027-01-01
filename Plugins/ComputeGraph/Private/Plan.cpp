// Copyright (c) 2026 Maho Engine contributors.
#include "Execution.h"

#include <limits>
#include <set>

namespace Maho::Compute
{
FGraph::FGraph() : Definition(std::make_shared<Detail::FDefinition>()) {}

FPort FGraph::Declare(FKernelDesc Desc, const std::type_info& Type, std::span<const FPort> Inputs,
                      FKernel Kernel, bool External, bool PerView)
{
    if (!Definition || Definition->Compiled) { throw std::logic_error("Compute definition is sealed"); }
    auto& Graph = *Definition;
    Detail::FNode Node{std::string(Desc.Name), Type, Desc.Revision, Desc.TemporaryBytes,
                       External, PerView, Desc.Policy == EPolicy::Transient, Desc.Policy == EPolicy::Batch,
                       Desc.Policy == EPolicy::Evolution, Desc.Transfer,
                       std::move(Kernel), {}, Desc.AllowOverride, std::string(Desc.Semantic), Desc.Width};
    for (const auto& Input : Inputs)
    {
        if (!Graph.Owns(Input))
        {
            Graph.Error = Node.Name + ": foreign or undeclared input";
            return {};
        }
        Node.Parents.push_back(Input.Index);
    }
    FPort Port;
    Port.Index = Graph.Nodes.size();
    Port.Owner = Definition;
    Graph.Nodes.push_back(std::move(Node));
    return Port;
}

bool FGraph::Compile(std::string& Error, FCapabilities Capabilities)
{
    Error.clear();
    if (!Definition) { Error = "Missing graph"; return false; }
    auto& Graph = *Definition;
    if (!Graph.Error.empty()) { Error = Graph.Error; return false; }
    if (Graph.Compiled)
    {
        for (const auto& Node : Graph.Nodes)
            if ((!Capabilities.Recording && Node.Transient) || Node.TemporaryBytes > Capabilities.MaxKernelBytes)
            { Error = Node.Name + ": unsupported kernel"; return false; }
        return true;
    }
    std::set<std::string_view> Names;
    for (std::size_t I = 0; I < Graph.Nodes.size(); ++I)
    {
        auto& Node = Graph.Nodes[I];
        if (Node.Name.empty() || !Names.insert(Node.Name).second || (!Node.External && !Node.Kernel))
        {
            Error = Node.Name + ": missing name, duplicate producer or missing kernel";
            return false;
        }
        for (const auto P : Node.Parents)
        {
            if (P >= I) { Error = Node.Name + ": cyclic input"; return false; }
            Node.PerView |= Graph.Nodes[P].PerView;
            Node.Transient |= Graph.Nodes[P].Transient;
        }
        if (Node.Evolution && (Node.PerView || Node.Transient || Node.Parents.empty()
            || !Graph.Nodes[Node.Parents.front()].External || Graph.Nodes[Node.Parents.front()].Type != Node.Type))
        { Error = Node.Name + ": evolution requires a view-independent state input of the output type"; return false; }
        if ((!Capabilities.Recording && Node.Transient) || Node.TemporaryBytes > Capabilities.MaxKernelBytes
            || (Node.Transfer != ETransfer::None && !Node.Transient))
        { Error = Node.Name + ": unsupported kernel"; return false; }
    }
    Graph.Compiled = true;
    return true;
}

bool FGraph::IsCompiled() const noexcept { return Definition && Definition->Compiled; }

std::optional<FKernelDesc> FGraph::Describe(FPort Port) const noexcept
{
    if (!Definition || !Definition->Owns(Port)) return {};
    const auto& N = Definition->Nodes[Port.Index];
    const auto Policy = N.Transient ? EPolicy::Transient : N.Evolution ? EPolicy::Evolution
        : N.Batch ? EPolicy::Batch : EPolicy::Reusable;
    return FKernelDesc{N.Name, N.Revision, Policy, N.TemporaryBytes, N.Transfer,
                       N.AllowOverride && !N.Transient && !N.Evolution, N.Semantic, N.Width};
}

bool FGraph::Supports(FPort Port, EDeadline Deadline) const noexcept
{
    return IsCompiled() && Definition->Owns(Port)
        && (Deadline == EDeadline::Recording || (Deadline == EDeadline::Host && !Definition->Nodes[Port.Index].Transient));
}

bool FGraph::Evolves(FPort Previous, FPort Next) const noexcept
{
    if (!IsCompiled() || !Definition->Owns(Previous) || !Definition->Owns(Next)) return false;
    const auto& Node = Definition->Nodes[Next.Index];
    return Node.Evolution && !Node.Parents.empty() && Node.Parents.front() == Previous.Index;
}

namespace Detail
{
bool FExecution::Reject(std::string Message)
{
    if (Error.empty()) Error = std::move(Message);
    Phase = EPhase::Aborted;
    return false;
}

bool FExecution::IsCurrent(const FState& State) const noexcept
{
    if (State.Confirmed == Base) return true;
    // A presentation-only cache update must not invalidate an outstanding step.
    return Advances && State.Confirmed && State.Confirmed->Graph == Graph && State.Confirmed->Step == Step-1;
}

bool FExecution::Prepare()
{
    if (Phase != EPhase::Open && Phase != EPhase::Prepared) return false;
    auto State = Owner.lock();
    if (!State || !IsCurrent(*State)) return Reject("Instance has changed");
    if (Phase == EPhase::Prepared) return true;
    if (!Graph || !Graph->Compiled) return Reject("Graph is not compiled");
    if (Base && Base->Graph && Base->Graph != Graph) return Reject("Reset instance before switching plans");
    if (Advances && Roots.empty()) return Reject("Advancing an empty demand set");

    // Demand traversal stops at a supplied output. No recursion, even on a long chain.
    std::vector<FKey> Stack = Roots;
    while (!Stack.empty())
    {
        const FKey K = Stack.back();
        Stack.pop_back();
        auto [It, New] = Work.try_emplace(K);
        if (!New) continue;
        if (Work.size() > Limits.MaxWorkItems) return Reject("Work item limit exceeded");
        auto& Job = It->second;
        const auto& Node = Graph->Nodes[K.Node];
        Job.Node = &Node;
        Job.Execution = this;
        Job.Key = K;
        if (auto Supplied = Bindings.find(K); Supplied != Bindings.end())
        {
            Job.Output = Supplied->second;
            Job.Succeeded = true;
            Job.Reason = EDecision::Bound;
            ++Stats.Bound;
            continue;
        }
        if (Node.External) return Reject(Node.Name + ": missing input version");
        for (auto P : Node.Parents) Stack.push_back(Key(P, K.View));
    }

    // Port order is topological. Version tuples are compared exactly, not by hash.
    Serial = State->NextRevision;
    std::vector<FWork*> Recording;
    for (auto& [K, Job] : Work)
    {
        if (Job.Succeeded) continue;
        const auto& Node = *Job.Node;
        if (Node.Transient) Job.Reason = EDecision::Transient;
        for (auto P : Node.Parents) Job.Parents.push_back(&Work.at(Key(P, K.View)));
        if (!Node.Transient && !Node.Evolution && Base)
        {
            auto Old = Base->Entries.find(K);
            if (Old != Base->Entries.end())
            {
                Job.Reason = EDecision::InputsChanged;
                const auto& Stamps = Old->second.Inputs;
                bool Same = Stamps.size() == Job.Parents.size();
                for (std::size_t I = 0; Same && I < Stamps.size(); ++I)
                    Same = Stamps[I] == Job.Parents[I]->Output.Stamp;
                if (Same)
                {
                    Job.Output = Old->second.Result;
                    Job.Succeeded = true;
                    Job.Reason = EDecision::Reused;
                    ++Stats.Reused;
                    continue;
                }
            }
        }
        if (Serial == std::numeric_limits<FRevision>::max()) return Reject("Version space exhausted");
        if (Node.TemporaryBytes > Limits.MaxTemporaryBytes - Stats.TemporaryBytes)
            return Reject(Node.Name + ": temporary memory budget exceeded");
        Stats.TemporaryBytes += Node.TemporaryBytes;
        // The oldest time-dependent input limits freshness. Timeless inputs (for
        // example immutable bind poses) do not make a timed projection stale.
        std::optional<std::uint64_t> Oldest, Newest;
        for (const auto* Source : Job.Parents)
        {
            const auto& Stamp = Source->Output.Stamp;
            if (Stamp.Step && (!Oldest || *Stamp.Step < *Oldest)) Oldest = Stamp.Step;
            if (Stamp.Newest && (!Newest || *Stamp.Newest > *Newest)) Newest = Stamp.Newest;
        }
        if (Node.Evolution)
        {
            const auto& Prior = Job.Parents.front()->Output.Stamp;
            if (!Advances || Prior.Step != Step - 1 || Prior.Newest != Step - 1)
                return Reject(Node.Name + ": missing exact previous step");
            for (std::size_t I=1; I<Job.Parents.size(); ++I)
            {
                const auto& Input = Job.Parents[I]->Output.Stamp;
                if (Input.Step && (Input.Step != Step || Input.Newest != Step))
                    return Reject(Node.Name + ": expected target-step context");
            }
            Oldest = Newest = Step;
        }
        Job.Output.Stamp = {++Serial, false, Oldest, Newest};
        Job.Scheduled = true;
        Job.TaskIndex = Pending.size();
        (Node.Transient ? Recording : Pending).push_back(&Job);
    }
    for (const auto& [K, Time] : Constraints)
    {
        // An older input must not mask a future sample in a sibling branch.
        const auto& Actual = Work.at(K).Output.Stamp;
        if (!Actual.Step || !Actual.Newest || !Time.Accepts(*Actual.Step) || *Actual.Newest > Time.Step)
            return Reject(Graph->Nodes[K.Node].Name + ": sample outside demand window");
    }
    // Transience is propagated to all descendants, so this partition preserves
    // the topological order and guarantees that host failures precede recording.
    Pending.insert(Pending.end(),Recording.begin(),Recording.end());
    State->NextRevision = Serial;
    Phase = EPhase::Prepared;
    return true;
}
} // namespace Detail
} // namespace Maho::Compute
