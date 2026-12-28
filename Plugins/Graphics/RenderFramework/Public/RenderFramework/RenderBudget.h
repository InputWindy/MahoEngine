// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <algorithm>
#include <cstdint>
#include <span>

namespace Maho
{
class IRenderFeature;

// Declaration statistics, not evidence of a submitted or completed graph.
// Units belong to the selected backend (e.g. pages, cards or samples).
struct FRenderBudgetUsage
{
    std::uint64_t GraphId = 0;
    std::uint64_t Target = UINT64_MAX, Charged = 0, Bytes = 0;
    std::uint64_t RecordNs = 0;
    bool OverTarget = false, Rejected = false, UsedEstimate = false;
};

// Optional project-supplied cost of a comparable, previously completed graph.
// Use only measurements attributable to this feature and workload. A missing,
// future or expired sample does not constrain the fixed work target.
struct FRenderWorkSample
{
    std::uint64_t Frame = 0, Items = 0, GpuUs = 0, CpuUs = 0;
    std::uint32_t MaxAge = 0;
};

// Borrowed by RenderFrame on the driver. Binding by instance keeps identical
// traits in separate pipelines independent. Usage is overwritten on each call.
struct FRenderAllocation
{
    const IRenderFeature* Feature = nullptr;
    std::uint64_t WorkItems = UINT64_MAX; // soft. Zero leaves only mandatory work.
    std::uint64_t Bytes = UINT64_MAX;     // hard, logical resources accounted by this backend
    std::uint64_t GpuUs = 0, CpuUs = 0;  // optional time shares. Zero means no target.
    FRenderWorkSample Sample{};
    FRenderBudgetUsage Usage{};
};

struct FRenderBudgetPlan
{
    std::span<FRenderAllocation> Allocations{};
    std::uint64_t Bytes = UINT64_MAX; // graph-wide pool of accounted bytes
    std::uint64_t GpuUs = UINT64_MAX, CpuUs = UINT64_MAX;
};

// Declaration-local. Do not retain this object or update it from recording
// tasks. A single allowance covers all views recorded by this feature.
struct FRenderFeatureBudget
{
    std::uint64_t WorkItems = UINT64_MAX, Bytes = UINT64_MAX;
private:
    // Each view may copy the context synchronously. All copies borrow the
    // same receipt for this declaration. An unbound context is unlimited.
    FRenderBudgetUsage* Receipt = nullptr;
public:
    FRenderFeatureBudget() = default;
    FRenderFeatureBudget(std::uint64_t Limit, FRenderBudgetUsage& Usage) noexcept
        : Bytes(Limit), Receipt(&Usage) { Usage = {}; }

    [[nodiscard]] std::uint64_t Remaining() const noexcept
    {
        return !Receipt || WorkItems == UINT64_MAX ? UINT64_MAX : WorkItems - std::min(Receipt->Charged, WorkItems);
    }

    void Charge(std::uint64_t Count) const noexcept
    {
        if (!Receipt) return;
        auto& Usage = *Receipt;
        Usage.Charged += std::min(Count, UINT64_MAX - Usage.Charged);
        Usage.OverTarget |= Usage.Charged > WorkItems;
    }

    [[nodiscard]] bool ReserveBytes(std::uint64_t Count) const noexcept
    {
        if (!Receipt) return true;
        auto& Usage = *Receipt;
        if (Count > Bytes - std::min(Usage.Bytes, Bytes)) Usage.Rejected = true;
        if (Usage.Rejected) return false;
        Usage.Bytes += Count;
        return true;
    }

    [[nodiscard]] static FRenderFeatureBudget Resolve(FRenderAllocation& A, std::uint64_t Frame) noexcept
    {
        FRenderFeatureBudget B{A.Bytes,A.Usage};
        B.WorkItems = A.WorkItems;
        const auto& S = A.Sample;
        if (S.Items && S.Frame && S.Frame < Frame && Frame - S.Frame <= S.MaxAge)
        {
            // A project opts into proportional estimation by providing a
            // sample. Never round out of range on very large counters.
            const auto Apply = [&](std::uint64_t Share, std::uint64_t Measured)
            {
                if (!Share || !Measured) return;
                const double Count = double(S.Items) * double(Share) / double(Measured);
                if (Count < double(B.WorkItems)) B.WorkItems = static_cast<std::uint64_t>(Count);
                A.Usage.UsedEstimate = true;
            };
            Apply(A.GpuUs,S.GpuUs);
            Apply(A.CpuUs,S.CpuUs);
        }
        A.Usage.Target = B.WorkItems;
        return B;
    }
};
} // namespace Maho
