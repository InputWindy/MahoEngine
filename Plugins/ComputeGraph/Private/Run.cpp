// Copyright (c) 2026 Maho Engine contributors.
#include "Execution.h"
#include <limits>

namespace Maho::Compute
{
FViewKey FContext::View() const noexcept { return Work.Key.View; }

FValueIdentity Detail::FExecution::Identity(const FWork& WorkItem) const noexcept
{
    const auto& Stamp = WorkItem.Output.Stamp;
    if (Stamp.Imported) return *Stamp.Imported;
    FValueIdentity Result;
    Result.Plan = Graph;
    Result.Owner = Owner;
    Result.Port = WorkItem.Key.Node;
    Result.View = WorkItem.Key.View;
    Result.Number = Stamp.Version;
    Result.External = Stamp.Supplied;
    Result.First = Stamp.Step;
    Result.Last = Stamp.Newest;
    return Result;
}

FValueIdentity FContext::InputIdentity(std::size_t Index) const
{
    return Work.Execution->Identity(*Work.Parents.at(Index));
}

bool FContext::Ranges(std::size_t Count, std::size_t Grain, std::span<const std::byte> Source,
                      std::span<std::byte> Dest, const Detail::FWork::FRangeBody& Body)
{
    if (!Count) return true;
    if (Work.Dispatch) return Work.Dispatch(Work.Driver,Work.Node->Name,Count,Grain,Source,Dest,Body);
    Body(0,Count);
    return true;
}

FRevision FContext::InputRevision(std::size_t Index) const
{
    return Work.Parents.at(Index)->Output.Stamp.Version;
}

const std::shared_ptr<const void>& FContext::Input(std::size_t Index, const std::type_info& Type) const
{
    const auto* Source = Work.Parents.at(Index);
    if (Source->Node->Type != Type || !Source->Succeeded || !Source->Output.Data)
        throw std::invalid_argument("Compute input type or state mismatch");
    return Source->Output.Data;
}

bool FContext::Publish(std::shared_ptr<const void> Data, const std::type_info& Type)
{
    if (Work.Published || !Data || Work.Node->Type != Type)
    {
        Work.Error = "Duplicate, null or incorrectly typed output";
        return false;
    }
    Work.Published = true;
    Work.Output.Data = std::move(Data);
    return true;
}

void Detail::FExecution::Evaluate(FWork& Item) noexcept
{
    for (const auto* Parent : Item.Parents)
        if (!Parent->Succeeded) return;
    try
    {
        FContext Context(Item);
        // Callable-local scratch must not be shared by parallel views.
        auto Kernel = Item.Node->Kernel;
        const bool Valid = Kernel(Context);
        Item.Succeeded = Valid && Item.Published && Item.Error.empty();
    }
    catch (...)
    {
        Item.Succeeded = false;
    }
}

bool Detail::FExecution::Finish()
{
    for (const auto* Item : Pending)
    {
        if (!Item->Succeeded)
            return Reject(Item->Node->Name + ": " + (Item->Error.empty() ? "kernel failed or produced no output" : Item->Error));
        ++Stats.Executed;
    }
    Phase = EPhase::Ready;
    return true;
}

FInstance::FInstance() : State(std::make_shared<Detail::FState>()) {}
void FInstance::Reset(std::uint64_t Step)
{
    auto Seed = std::make_shared<Detail::FSnapshot>();
    Seed->Step = Step;
    State = std::make_shared<Detail::FState>(Detail::FState{std::move(Seed)});
}
std::uint64_t FInstance::Step() const noexcept
{
    return State && State->Confirmed ? State->Confirmed->Step : 0;
}

FRun::FRun(const FGraph& Graph, FInstance& Instance, FLimits Limits)
    : Exec(std::make_unique<Detail::FExecution>())
{
    Exec->Graph = Graph.Definition;
    Exec->Owner = Instance.State;
    Exec->Step = Instance.Step();
    if (Instance.State) Exec->Base = Instance.State->Confirmed;
    Exec->Limits = Limits;
}
FRun::~FRun() = default;
FRun::FRun(FRun&&) noexcept = default;
FRun& FRun::operator=(FRun&&) noexcept = default;

bool FRun::Supply(FPort Port, FRevision Revision, FViewKey View, const std::type_info& Type,
                   std::shared_ptr<const void> Data, std::optional<std::uint64_t> Step,
                   std::shared_ptr<const FValueIdentity> Source, std::string_view Semantic, unsigned Width)
{
    using namespace Detail;
    auto& E = *Exec;
    if (E.Phase != EPhase::Open) return E.Reject("Input after preparation");
    if (!E.Graph || !E.Graph->Compiled) return E.Reject("Compile before binding inputs");
    if (!E.Graph->Owns(Port)) return E.Reject("Unknown binding port");
    const auto& Node = E.Graph->Nodes[Port.Index];
    if (!Node.AllowOverride || Node.Transient || Node.Evolution)
        return E.Reject(Node.Name + ": producer does not allow replacement");
    if (!Data || Node.Type != Type || (!Node.PerView && View != 0))
        return E.Reject(Node.Name + ": incompatible input");
    if (Source && (Semantic != Node.Semantic || Width != Node.Width))
        return E.Reject(Node.Name + ": incompatible producer declaration");
    const auto Last = Source ? Source->NewestStep() : Step;
    if (!E.Bindings.emplace(FKey{Port.Index, View},
        FValue{{Revision, true, Step, Last, std::move(Source)}, std::move(Data)}).second)
        return E.Reject(Node.Name + ": duplicate binding");
    return true;
}

bool FRun::Require(FPort Port, FViewKey View)
{
    using namespace Detail;
    auto& E = *Exec;
    if (E.Phase != EPhase::Open) return E.Reject("Demand after preparation");
    if (!E.Graph || !E.Graph->Compiled) return E.Reject("Compile before requesting outputs");
    if (!E.Graph->Owns(Port)) return E.Reject("Unknown demand port");
    E.Roots.push_back(E.Key(Port.Index, View));
    return true;
}

bool FRun::Prepare() { return Exec->Prepare(); }

bool FRun::PrepareHost()
{
    if (!Prepare()) return false;
    // Prepare puts every recording job after all host jobs.
    if (!Exec->Pending.empty() && Exec->Pending.back()->Node->Transient)
        return Exec->Reject("Driver-only operation in a CPU batch");
    return true;
}

std::vector<FPlannedKernel> FRun::Plan() const
{
    using namespace Detail;
    std::vector<FPlannedKernel> Out;
    if (Exec->Phase != EPhase::Prepared && Exec->Phase != EPhase::Ready && Exec->Phase != EPhase::Committed)
        return Out;
    Out.reserve(Exec->Pending.size());
    for (const auto* Work : Exec->Pending)
    {
        const auto& N = *Work->Node;
        Out.push_back({N.Name,Work->Key.View,N.Transient ? EPolicy::Transient : N.Evolution ? EPolicy::Evolution
            : N.Batch ? EPolicy::Batch : EPolicy::Reusable,N.Transfer,N.TemporaryBytes});
    }
    return Out;
}

bool FRun::IsEvolutionFor(const FInstance& Instance,FPort Output,const void* Prior,FRevision Version) const
{
    using namespace Detail;
    if (!Exec || Exec->Phase != EPhase::Ready || !Exec->Advances || !Exec->Graph->Owns(Output)
        || !Instance.State || Exec->Owner.lock() != Instance.State || !Exec->IsCurrent(*Instance.State)) return false;
    const auto It = Exec->Work.find(Exec->Key(Output.Index,0));
    if (It == Exec->Work.end() || !It->second.Node->Evolution) return false;
    const auto& Input = It->second.Parents.front()->Output;
    return Input.Data.get() == Prior && Input.Stamp.Version == Version;
}

std::optional<FDecision> FRun::Explain(FPort Port, FViewKey View) const noexcept
{
    using namespace Detail;
    const auto& E = *Exec;
    if ((E.Phase != EPhase::Prepared && E.Phase != EPhase::Ready && E.Phase != EPhase::Committed)
        || !E.Graph->Owns(Port)) return {};
    const auto It = E.Work.find(E.Key(Port.Index, View));
    if (It == E.Work.end()) return {};
    const auto& Job = It->second;
    const auto& Stamp = Job.Output.Stamp;
    const bool Executing = Job.Reason != EDecision::Bound && Job.Reason != EDecision::Reused;
    return FDecision{Job.Reason,Job.Node->Revision,Stamp.Version,Stamp.Step,Stamp.Newest,
                     Executing ? Job.Node->TemporaryBytes : 0};
}

bool FRun::Request(const FDemand& Demand)
{
    if (!Require(Demand.Output,Demand.View)) return false;
    const auto& Node = Exec->Graph->Nodes[Demand.Output.Index];
    if (Demand.Deadline == EDeadline::Host && Node.Transient)
        return Exec->Reject(Node.Name + ": host result required before device recording");
    if (Demand.Time) Exec->Constraints.emplace_back(Exec->Roots.back(),*Demand.Time);
    return true;
}

std::optional<std::uint64_t> FRun::ActualStep(FPort Port, FViewKey View) const noexcept
{
    const auto& E = *Exec;
    if ((E.Phase != Detail::EPhase::Ready && E.Phase != Detail::EPhase::Committed)
        || !E.Graph->Owns(Port)) return {};
    auto It = E.Work.find(E.Key(Port.Index, View));
    if (It == E.Work.end()) return {};
    return It->second.Output.Stamp.Step;
}

bool FRun::RejectTime() { return Exec->Reject("Unavailable sample time"); }

std::optional<FValueIdentity> FRun::Identity(FPort Port, FViewKey View) const noexcept
{
    const auto& E = *Exec;
    if ((E.Phase != Detail::EPhase::Ready && E.Phase != Detail::EPhase::Committed)
        || !E.Graph->Owns(Port)) return {};
    const auto It = E.Work.find(E.Key(Port.Index, View));
    if (It == E.Work.end()) return {};
    return E.Identity(It->second);
}

std::optional<FKernelDesc> FRun::DeliverySource(FPort Port) const noexcept
{
    const auto& E = *Exec;
    if (E.Phase != Detail::EPhase::Committed || !E.Graph->Owns(Port)) return {};
    const auto& Node = E.Graph->Nodes[Port.Index];
    if (Node.Transient) return {};
    FKernelDesc Desc{Node.Name};
    Desc.Semantic = Node.Semantic;
    Desc.Width = Node.Width;
    return Desc;
}

bool FRun::AdvanceFrom(std::uint64_t PreviousStep)
{
    if (Exec->Phase != Detail::EPhase::Open || Exec->Advances || Exec->Step != PreviousStep
        || PreviousStep == std::numeric_limits<std::uint64_t>::max()) return RejectTime();
    Exec->Advances = true;
    ++Exec->Step;
    return true;
}

bool FRun::Execute()
{
    if (!Prepare()) return false;
    Exec->Phase = Detail::EPhase::Running;
    for (auto* Job : Exec->Pending)
    {
        Detail::FExecution::Evaluate(*Job);
        if (!Job->Succeeded) break;
    }
    return Exec->Finish();
}

std::shared_ptr<const void> FRun::Result(FPort Port, FViewKey View, const std::type_info& Type) const
{
    using namespace Detail;
    const auto& E = *Exec;
    if ((E.Phase != EPhase::Ready && E.Phase != EPhase::Committed) || !E.Graph->Owns(Port)) return {};
    const auto It = E.Work.find(E.Key(Port.Index, View));
    if (It == E.Work.end() || It->second.Node->Type != Type) return {};
    return It->second.Output.Data;
}

void FRun::RequireConfirmation() { Exec->RequiresConfirmation = true; }
bool FRun::Commit() { return Publish(false); }
bool FRun::Publish(bool Confirmed)
{
    using namespace Detail;
    auto& E = *Exec;
    if (E.Phase != EPhase::Ready || E.RequiresConfirmation != Confirmed) return false;
    auto State = E.Owner.lock();
    if (!State || !E.IsCurrent(*State)) return E.Reject("Stale candidate or expired instance");
    if (E.Work.empty()) { E.Phase = EPhase::Committed; return true; }
    auto Next = std::make_shared<FSnapshot>();
    Next->Graph = E.Graph;
    Next->Serial = E.Serial;
    Next->Step = E.Step;
    // One bounded working set per instance. Do not keep old camera rows or imported handles.
    for (const auto& [Key, Job] : E.Work)
    {
        if (Job.Output.Stamp.Supplied || Job.Node->Transient) continue;
        auto& Cache = Next->Entries[Key];
        Cache.Result = Job.Output;
        Cache.Inputs.reserve(Job.Parents.size());
        for (const auto* Source : Job.Parents) Cache.Inputs.push_back(Source->Output.Stamp);
    }
    State->Confirmed = std::move(Next);
    E.Phase = EPhase::Committed;
    return true;
}

void FRun::Cancel() noexcept
{
    if (Exec && Exec->Phase != Detail::EPhase::Committed) Exec->Phase = Detail::EPhase::Aborted;
}

const std::string& FRun::Error() const noexcept { return Exec->Error; }
const FRunStats& FRun::Stats() const noexcept { return Exec->Stats; }
} // namespace Maho::Compute
