// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeCPU/Batch.h>
#include <Runtime/Async/TaskSystem.h>
#include "../Execution.h"
#include <atomic>

namespace Maho::Compute
{
struct Detail::FTaskAdapter
{
    static FExecution& Execution(FRun& Run) { return *Run.Exec; }
    FTaskSystem& Tasks;
    FRunStats& Stats;

    static bool Ranges(void* User, std::string_view Name, std::size_t Count, std::size_t Grain,
                       std::span<const std::byte> Source, std::span<std::byte> Dest,
                       const FWork::FRangeBody& Body)
    {
        auto& Driver = *static_cast<FTaskAdapter*>(User);
        std::atomic<bool> Failed{};
        // The source is frozen and the destination is private until the join.
        const auto Done = Driver.Tasks.ParallelFor(Name, Count, Grain, [&](FTaskBuilder& B)
        {
            (void)B.ReadSpan(Source);
            (void)B.WriteSpan(Dest);
            return [Body,&Failed](std::size_t Begin,std::size_t End) noexcept
            {
                try { Body(Begin,End); }
                catch (...) { Failed.store(true,std::memory_order_relaxed); }
            };
        });
        if (!Done.IsValid()) return false;
        Driver.Tasks.Wait(Done);
        ++Driver.Stats.Tasks;
        Driver.Stats.Chunks += 1+(Count-1)/Grain;
        return !Failed.load(std::memory_order_relaxed);
    }
};

static bool Schedule(FRun& Run, FTaskSystem& Tasks, bool AllowDriver)
{
    using namespace Detail;
    if (!Run.Prepare()) return false;
    auto& E = FTaskAdapter::Execution(Run);
    if (!AllowDriver)
        for (const auto* Job : E.Pending)
            if (Job->Node->Transient) return E.Reject("Driver-only operation in a CPU batch");
    E.Phase = EPhase::Running;
    std::vector<FTaskHandle> Handles;
    Handles.reserve(E.Pending.size());
    FTaskAdapter Driver{Tasks,E.Stats};
    bool Submitted = true;
    try
    {
        for (auto* Job : E.Pending)
        {
            if (Job->Node->Transient) continue;
            if (Job->Node->Batch)
            {
                // Count is known only after the producer finishes. Resolve exactly its
                // predecessors on the driver and never recursively submit from a worker.
                for (const auto* P : Job->Parents)
                    if (P->Scheduled) Tasks.Wait(Handles[P->TaskIndex]);
                Job->Scheduled = false;
                Job->Dispatch = &FTaskAdapter::Ranges;
                Job->Driver = &Driver;
                FExecution::Evaluate(*Job);
                Job->Driver = nullptr;
                Job->Dispatch = nullptr;
                continue;
            }
            Job->TaskIndex = Handles.size();
            auto Handle = Tasks.AddTask(Job->Node->Name, [&](FTaskBuilder& Builder)
            {
                for (const auto* P : Job->Parents)
                {
                    if (P->Scheduled) Builder.DependsOn(Handles[P->TaskIndex]);
                    (void)Builder.Read(P->Output);
                }
                (void)Builder.Write(Job->Output);
                return [Job] { FExecution::Evaluate(*Job); };
            });
            if (!Handle.IsValid()) { Submitted = false; break; }
            Handles.push_back(Handle);
        }
    }
    catch (...) { Submitted = false; }
    for (auto H : Handles) Tasks.Wait(H);
    E.Stats.Tasks += Handles.size();
    if (!Submitted) return E.Reject("Task submission failed");
    if (AllowDriver)
    {
        for (auto* Job : E.Pending)
            if (!Job->Node->Transient && !Job->Succeeded) return E.Finish();
        for (auto* Job : E.Pending)
        {
            if (!Job->Node->Transient) continue;
            FExecution::Evaluate(*Job);
            if (!Job->Succeeded) break;
        }
    }
    return E.Finish();
}

bool ScheduleCPU(FRun& Run, FTaskSystem& Tasks) { return Schedule(Run, Tasks, false); }
bool ScheduleMixed(FRun& Run, FTaskSystem& Tasks) { return Schedule(Run, Tasks, true); }
} // namespace Maho::Compute
