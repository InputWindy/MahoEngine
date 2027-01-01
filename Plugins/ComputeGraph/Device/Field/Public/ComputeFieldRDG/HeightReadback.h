// Copyright (c) 2026 Maho Engine contributors.
#pragma once

// Optional bridge. Link ComputeFieldBake and StreamingGPU alongside
// ComputeFieldRDG only in a host that actually requests a physical sample.
#include <ComputeField/Height.h>
#include <ComputeRDG/Readback.h>

namespace Maho::ComputeFieldRDG
{
// A call to RecordVersionedRDG must return Identify(actual query).Digest
// after successful recording. The producer owns the frozen input history.
// No numerical state or persistent asset carries a device ticket.
class FHeightReadback final
{
    using FVersion = ComputeRDG::FBufferVersion;
    using FKey = ComputeField::FHeightKey;
public:
    using EResult = ComputeRDG::FBufferReadback::EResult;
    [[nodiscard]] FVersion Version() const noexcept { return Request.Version(); }
    [[nodiscard]] FKey Key() const noexcept { return Request ? Frozen : FKey{}; }

    [[nodiscard]] bool Record(ComputeRDG::FBufferState& State, FRDGGraphView& Graph,
        const FVersion& Producer, const ComputeField::FQuery& Query, Streaming::FStreamingReadbackRing& Ring,
        const FRHIBufferDesc& Desc)
    {
        if (Request || !Producer || !Producer.Recipe()) return false;
        const auto Expected = ComputeField::Identify(Query);
        if (Expected.Digest != Producer.Recipe() || Expected.Step != Producer.Step() || Desc.SizeBytes != State.SizeBytes()
            || Desc.SizeBytes != std::uint64_t{Expected.Width} * Expected.Height * sizeof(ComputeField::FCell))
            return false;
        auto Field = ComputeField::MakeField(Expected.Width, Expected.Height);
        Field.Step = Expected.Step;
        if (!Request.Record(State, Graph, Producer, Ring, Desc)) return false;
        Frozen = Expected;
        Staging = std::move(Field);
        return true;
    }

    [[nodiscard]] bool Cancel() noexcept { return Request.Cancel(); }
    [[nodiscard]] bool Commit(const FRDGExecution& Execution) noexcept { return Request.Commit(Execution); }

    // Mismatch does not consume the slot. A late sample can still retire
    // against its own original pair. Full cells are optional diagnostics,
    // never a validated CPU restart checkpoint.
    [[nodiscard]] EResult Poll(const FVersion& Producer, FKey Wanted, ComputeField::FSnapshot& Out,
                               ComputeField::FField* Cells = nullptr)
    {
        if (!Request || Wanted != Frozen) return EResult::Invalid;
        const auto Status = Request.Poll(Producer, std::as_writable_bytes(std::span(Staging.Cells)));
        if (Status != EResult::Ready) return Status;
        if (!ComputeField::IsValid(Staging)) return EResult::Failed;
        auto Result = std::make_shared<ComputeField::FHeight>();
        Result->Key = Frozen;
        Result->Samples.reserve(Staging.Cells.size());
        for (const auto& Cell : Staging.Cells) Result->Samples.push_back(Cell.Height);
        if (Cells) *Cells = std::move(Staging);
        Out = std::move(Result);
        return EResult::Ready;
    }
private:
    ComputeRDG::FBufferReadback Request;
    FKey Frozen{};
    ComputeField::FField Staging;
};
}
