// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include "SceneBuffers.h"
#include <GPUDriven/View.h>

#include <array>
#include <memory>
#include <vector>

namespace Maho::GPUDriven::Private
{
// The unmodified part comes from a specific immutable packet, never just
// from a layout or buffer handle. A transform update may reuse the exact
// same handles with new contents. A weak key preserves exclusive admission.
class FGeometryRangeCache
{
    using B = ERHIBufferState;
    using U = ERHIBufferUsage;
    struct FSlot : FSceneBuffers
    {
        std::weak_ptr<const FSceneBuffers> Base;
        FGeometryWriteRanges Ranges;
        FRDGSubmissionTicket Seed;
    };
    std::vector<std::shared_ptr<FSlot>> Slots;

    // A single transfer pass writes disjoint destinations. Only a new
    // slot needs the immutable prefix and suffix from the resident table.
    struct FCopy
    {
        FRDGBufferHandle Base, Patch, Dest;
        std::uint64_t Offset{}, Size{}, Total{};
    };
public:
    bool Retire(FRDGGraphView& Graph)
    {
        const auto Index = Graph.GetSlot();
        if (Index >= Slots.size() || !Slots[Index]) return true;
        return Graph.OnSlotReady([this,Index] { Slots[Index].reset(); return true; });
    }

    void OnDeviceFault() noexcept
    {
        for (const auto& Slot : Slots) if (Slot) Slot->Device = nullptr;
        Slots.clear();
    }

    bool Merge(const FRenderFrameContext& Context, const FView& View,
               const std::shared_ptr<const FSceneBuffers>& Base, FGeometryWriteRanges Ranges,
               const FGeometryStreams& In, FGeometryStreams& Out, FSceneUploadStats& Stats)
    {
        auto& Graph = Context.Builder;
        const auto Index = Graph.GetSlot();
        if (Index >= Slots.size()) Slots.resize(Index+1);
        auto Slot = Slots[Index];
        const bool Cold = !Slot || Slot->Base.lock() != Base || Slot->Ranges != Ranges
            || Slot->Seed.GetStatus() != ERDGSubmitStatus::Accepted;
        if (Cold)
        {
            Slot = std::make_shared<FSlot>();
            Slot->Base = Base;
            Slot->Device = Base->Device;
            Slot->Ranges = Ranges;
            Slot->Seed = Graph.SubmissionTicket();
        }
        std::array<FCopy,2> Copies{};
        const auto Bind = [&](FGeometryRowRange Range, std::uint64_t Stride, FRDGBufferHandle Source,
                              FRDGBufferHandle& Target, FBuffer& Buffer, FCopy& Copy, std::string_view Name)
        {
            if (!Range.Count) return true;
            const auto Total = Graph.GetBufferSize(Source);
            const auto Offset = Stride * Range.First;
            const auto Size = Stride * Range.Count;
            const auto Limit = View.Residency.DeviceGeometryBytes;
            if (Offset > Total || Size > Total-Offset || Graph.GetBufferSize(Target) != Size
                || Stats.DeviceResidentBytes > Limit || Total > Limit-Stats.DeviceResidentBytes
                || !Context.Budget.ReserveBytes(Total)) return false;
            Stats.DeviceResidentBytes += Total;
            if (Cold)
            {
                Buffer.Desc = {Total, U::Storage | U::TransferDst, ERHIMemoryUsage::GpuOnly, Name};
                Buffer.Handle = Slot->Device->CreateBuffer(Buffer.Desc);
                if (!Buffer.Handle.IsValid()) return false;
                Buffer.Owned = true;
                ++Stats.ResidentBuffersCreated;
            }
            const auto Dest = Buffer.Import(Graph,Cold ? B::Undefined : B::ShaderRead);
            if (!Dest.IsValid()) return false;
            Copy = {Cold && Size < Total ? Source : FRDGBufferHandle{}, Target, Dest, Offset, Size, Total};
            Target = Dest;
            Stats.DeviceCopyRanges += 1 + (Cold && Offset != 0) + (Cold && Size+Offset < Total);
            Stats.DeviceCopyBytes += Cold ? Total : Size;
            return true;
        };
        if (!Bind(Ranges.Objects, sizeof(FVertexObjectData), In.Objects, Out.Objects,
                Slot->Objects, Copies[0], "GPUDriven.PatchedObjects")
            || !Bind(Ranges.Candidates, sizeof(FCandidate), In.Candidates, Out.Candidates,
                Slot->Candidates, Copies[1], "GPUDriven.PatchedCandidates")) return false;
        // On cancellation before admission the old slot survives. Later
        // failures leave a non-accepted seed and force a complete retry.
        // Warm submissions can only touch the range overwritten next time.
        if (Cold && !Graph.OnSlotReady([this,Index,Slot] { Slots[Index] = Slot; return true; })) return false;
        Out.ObjectCount = In.ObjectCount;
        Out.CandidateCount = In.CandidateCount;
        return Graph.AddPass("GPUDriven.PatchRows", [Copies](IRDGPassBuilder& Pass) -> FRDGExecuteFn
        {
            for (const auto& C : Copies)
                if (C.Size && (!Pass.ReadBuffer(C.Patch,B::TransferSrc)
                    || (C.Base.IsValid() && !Pass.ReadBuffer(C.Base,B::TransferSrc))
                    || !Pass.WriteBuffer(C.Dest,B::TransferDst))) return {};
            return [Copies](const FRDGPassContext& Ctx)
            {
                for (const auto& C : Copies)
                {
                    if (!C.Size) continue;
                    const auto To = Ctx.GetRHIBuffer(C.Dest, B::TransferDst);
                    if (C.Base.IsValid())
                    {
                        const auto From = Ctx.GetRHIBuffer(C.Base, B::TransferSrc);
                        if (C.Offset) Ctx.CommandList.CopyBuffer(From,To,C.Offset);
                        const auto End = C.Size+C.Offset;
                        if (End < C.Total) Ctx.CommandList.CopyBuffer(From,To,C.Total-End,End,End);
                    }
                    Ctx.CommandList.CopyBuffer(Ctx.GetRHIBuffer(C.Patch,B::TransferSrc),To,C.Size,0,C.Offset);
                }
            };
        });
    }
};
} // namespace Maho::GPUDriven::Private
