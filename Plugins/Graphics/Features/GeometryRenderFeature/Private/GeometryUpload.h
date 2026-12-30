// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include "SceneBuffers.h"

#include <algorithm>
#include <limits>
#include <memory>
#include <vector>

namespace Maho::GPUDriven::Private
{
// One sealed staging allocation per changed geometry packet, shared by
// retries. GPU memory is owned by the packet, not by this upload.
struct FGeometryStaging
{
    IRHIResources* Device = nullptr;
    FBuffer Source;
    ~FGeometryStaging()
    {
        if (Device && Source.Handle.IsValid()) Device->DestroyBuffer(Source.Handle);
    }
};

// Submission acceptance publishes immutable bytes for later RDG graphs.
// It does not retire staging. Each using slot pins it independently, until
// that slot is available to the driver again or the owner drains the device.
class FGeometryPins
{
    std::vector<std::shared_ptr<FGeometryStaging>> Slots;
public:
    bool Hold(FRDGGraphView& Graph, const std::shared_ptr<FGeometryStaging>& Source)
    {
        const auto Slot = Graph.GetSlot();
        if (Slot == SIZE_MAX) return false;
        if (!Source && (Slot >= Slots.size() || !Slots[Slot])) return true;
        if (Slot >= Slots.size()) Slots.resize(Slot+1);
        return Graph.OnSlotReady([this,Slot,Source]
        {
            Slots[Slot] = Source;
            return true;
        });
    }

    void OnDeviceFault() noexcept
    {
        for (auto& Stage : Slots) if (Stage) Stage->Device = nullptr;
        Slots.clear();
    }
};

class FGeometryUpload
{
    struct FRegion
    {
        std::uint64_t From, To, Size;
    };
    struct FDestination
    {
        FBuffer Target;
        std::vector<FRegion> Regions;
    };
    struct FTransfer
    {
        FRDGBufferHandle To;
        std::vector<FRegion> Regions;
    };
    bool PreservePrefix = false;
    std::vector<FDestination> Destinations;
    std::shared_ptr<FGeometryStaging> Stage;
    std::vector<FRDGSubmissionTicket> Pending;

public:
    // Only new private host storage is written here. Borrowed slot-owned
    // tables are left in Writes, in their original order, for admission.
    bool Prepare(IRHIResources& Device, std::span<FBuffer* const> Buffers,
                 std::vector<FRHIHostBufferWrite>& Writes, bool Retained = false)
    {
        PreservePrefix = Retained;
        using U = ERHIBufferUsage;
        std::uint64_t Offset = 0;
        std::vector<FRHIHostBufferWrite> Data;
        for (const auto* To : Buffers)
        {
            if (!To->Handle.IsValid() || To->Desc.Memory != ERHIMemoryUsage::GpuOnly) continue;
            const auto Start = Data.size();
            for (const auto& W : Writes)
                if (W.Buffer == To->Handle) Data.push_back(W);
            if (Data.size() == Start) continue;
            std::erase_if(Writes,[&](const auto& W) { return W.Buffer == To->Handle; });
            // Sort disjoint planar blocks to coalesce adjacent copies.
            const auto Blocks = std::span(Data).subspan(Start);
            std::ranges::sort(Blocks,{},&FRHIHostBufferWrite::Offset);
            auto& Dest = Destinations.emplace_back();
            Dest.Target = *To;
            std::uint64_t End = 0;
            for (auto& W : Blocks)
            {
                if (W.Data.empty() || W.Offset < End || W.Offset > To->Desc.SizeBytes
                    || W.Data.size() > To->Desc.SizeBytes - W.Offset
                    || W.Data.size() > UINT64_MAX - Offset) return false;
                if (!Dest.Regions.empty() && W.Offset == End)
                    Dest.Regions.back().Size += W.Data.size();
                else Dest.Regions.push_back({Offset,W.Offset,W.Data.size()});
                End = W.Offset + W.Data.size();
                W.Offset = Offset;
                Offset += W.Data.size();
            }
        }
        if (!Offset) return true;
        Stage = std::make_shared<FGeometryStaging>();
        Stage->Device = &Device;
        auto& Source = Stage->Source;
        Source.Desc = {Offset,U::TransferSrc,ERHIMemoryUsage::CpuToGpu,"GPUDriven.GeometryStaging"};
        Source.Handle = Device.CreateBuffer(Source.Desc);
        if (!Source.Handle.IsValid()) return false;
        for (auto& W : Data) W.Buffer = Source.Handle;
        return Device.WriteHostBuffers(Data);
    }

    // A later admission callback, recording or submission can still fail.
    // Retry the sealed ranges until an execution carrying them is accepted.
    bool Ready() noexcept
    {
        // A sealed copy may be shared by multiple open graphs. Once any
        // copy succeeds, keep open drafts in the set: re-importing one of
        // them must not drop the pin it already registered for its slot.
        std::erase_if(Pending, [&](const FRDGSubmissionTicket& Ticket)
        {
            const auto Status = Ticket.GetStatus();
            if (Status == ERDGSubmitStatus::Accepted && Stage)
            {
                Destinations.clear();
                Stage.reset();
            }
            return Status != ERDGSubmitStatus::Pending || (!Stage && Ticket.IsScheduled());
        });
        return !Stage;
    }

    void OnDeviceFault() noexcept
    {
        if (Stage) Stage->Device = nullptr;
        Stage.reset();
        Pending = {};
    }

    bool Record(FRDGGraphView& Graph, FGeometryPins& Pins, std::string_view Label,
                std::uint64_t& Bytes, std::uint64_t& Copies)
    {
        using B = ERHIBufferState;
        if (!Graph.IsValid()) return false;
        if (!Pending.empty() && std::ranges::find(Pending,Graph.SubmissionTicket()) != Pending.end())
            return true;
        if (Ready()) return Pins.Hold(Graph,{});
        if (!Pins.Hold(Graph,Stage)) return false;
        const auto Src = Stage->Source.Import(Graph,B::TransferSrc);
        if (!Src.IsValid()) return false;
        Bytes += Stage->Source.Desc.SizeBytes;
        std::vector<FTransfer> Batch;
        Batch.reserve(Destinations.size());
        for (const auto& Dest : Destinations)
        {
            // Partial updates preserve a previously accepted prefix.
            const auto Initial = !PreservePrefix || Dest.Regions.front().To == 0 ? B::Undefined
                : HasFlag(Dest.Target.Desc.Usage, ERHIBufferUsage::Index) ? B::IndexInput : B::ShaderRead;
            const auto To = Dest.Target.Import(Graph,Initial);
            if (!To.IsValid()) return false;
            Batch.push_back({To,Dest.Regions});
            Copies += Dest.Regions.size();
        }
        // The next graph may need a buffer this graph does not consume.
        if (!Graph.AddPass(Label,[Src,Batch=std::move(Batch)](IRDGPassBuilder& Pass) mutable -> FRDGExecuteFn
        {
            if (!Pass.ReadBuffer(Src,B::TransferSrc)) return {};
            for (const auto& T : Batch) if (!Pass.WriteBuffer(T.To,B::TransferDst)) return {};
            return [Src,Batch=std::move(Batch)](const FRDGPassContext& C)
            {
                const auto From=C.GetRHIBuffer(Src,B::TransferSrc);
                for (const auto& T : Batch)
                {
                    const auto To=C.GetRHIBuffer(T.To,B::TransferDst);
                    for (const auto& R : T.Regions)
                        C.CommandList.CopyBuffer(From,To,R.Size,R.From,R.To);
                }
            };
        },ERDGPassFlags::NeverCull)) return false;
        Pending.push_back(Graph.SubmissionTicket());
        return true;
    }
};
} // namespace Maho::GPUDriven::Private
