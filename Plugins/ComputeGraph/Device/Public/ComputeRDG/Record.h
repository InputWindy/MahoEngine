// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RDG/IRDG.h>
#include <array>
#include <cstdint>
#include <span>
#include <type_traits>

namespace Maho::ComputeRDG
{
// Graph-local bindings. Read Previous at From, advance through To and fully
// write Candidate. Graph IDs and numeric handles are service-local.
struct FBufferStep
{
    FRDGBufferHandle Previous, Candidate;
    std::uint64_t From{}, To{};
    [[nodiscard]] bool BelongsTo(const FRDGGraphView& Graph) const noexcept
    {
        return Declaration && Declaration == Graph.SubmissionTicket()
            && Previous == BoundPrevious && Candidate == BoundCandidate && From == Start && To == End;
    }
private:
    friend class FBufferState;
    FRDGSubmissionTicket Declaration;
    // Keep source-compatible, readable fields. A modified copy is never
    // authority for another buffer or interval in the same declaration.
    FRDGBufferHandle BoundPrevious, BoundCandidate;
    std::uint64_t Start{}, End{};
};

// Identifies a value independently of the graph copying it. Two chains in the
// same graph can publish the same step, and a cancelled step can be retried.
// This token retains submission metadata only. Never use it to access storage.
class FBufferVersion final
{
public:
    [[nodiscard]] std::uint64_t Step() const noexcept { return Time; }
    // Optional domain recipe, not a hash of the physical device bytes.
    [[nodiscard]] std::uint64_t Recipe() const noexcept { return Content; }
    [[nodiscard]] explicit operator bool() const noexcept { return bool(Producer); }
    [[nodiscard]] bool operator==(const FBufferVersion&) const noexcept = default;
private:
    friend class FBufferState;
    FRDGSubmissionTicket Producer;
    FRDGBufferHandle Output;
    std::uint64_t Time{}, Content{};
};

enum class EPublication { Idle, Pending, Accepted, Cancelled, Failed, Quarantined };

// One state chain per world/timeline, driven on the graph declaration thread.
// The owner provides two exclusive, equally sized persistent storage buffers
// and retains them and the service leases through GPU retirement. Re-importing
// the pair lets RDG order each accepted reader before the next overwrite.
// Never reassign their storage or read it on the CPU at submission time.
class FBufferState final
{
public:
    FBufferState(std::array<FRHIBufferHandle,2> Storage, FRHIBufferDesc Layout) noexcept;
    FBufferState(const FBufferState&) = delete;
    FBufferState& operator=(const FBufferState&) = delete;

    [[nodiscard]] std::uint64_t Step() const noexcept { return Current.Step(); }
    [[nodiscard]] std::uint64_t SizeBytes() const noexcept { return Desc.SizeBytes; }
    [[nodiscard]] EPublication Poll() noexcept;
    [[nodiscard]] FBufferVersion Version() const noexcept { return Quarantined ? FBufferVersion{} : Current; }

    // Candidate is valid only in its own open graph, after RecordRDG succeeds.
    // Read resolves either that candidate or the exact committed version.
    [[nodiscard]] FBufferVersion Candidate(const FRDGGraphView& Graph) const noexcept;
    [[nodiscard]] FRDGBufferHandle Read(FRDGGraphView& Graph, const FBufferVersion& Expected);

    // For demand-only graphs with no integration step. Require the exact
    // accepted step and return a read-only binding, never a device handle.
    // Submit or cancel this reader before opening another graph on the chain.
    [[nodiscard]] FRDGBufferHandle ImportCommitted(FRDGGraphView& Graph, std::uint64_t Expected);

    // Initial contains the frozen step-zero value on the first attempt
    // and on retries of that step. Later graphs take the resident value.
    // The callback declares work synchronously. Abort the entire graph on
    // failure, including if the callback throws. Poll after execute or abort.
    template<class TRecord>
    [[nodiscard]] FRDGBufferHandle RecordRDG(FRDGGraphView& Graph, std::uint64_t From, std::uint64_t To,
        std::span<const std::byte> Initial, TRecord&& Record)
    {
        const auto Binding = Prepare(Graph, From, To, Initial);
        if (!Binding.Candidate.IsValid()) return {};
        struct FScope
        {
            bool& Flag;
            ~FScope() { Flag = false; }
        } Scope{Recording};
        Recording = true;
        if (!Record(Binding)) return {};
        return Finish(Graph, Binding);
    }

    // The producer derives a nonzero recipe from the inputs actually
    // recorded. It travels with the exact candidate through cancellation,
    // acceptance and readback. The ordinary RecordRDG path has no recipe.
    template<class TRecord>
    [[nodiscard]] FRDGBufferHandle RecordVersionedRDG(FRDGGraphView& Graph, std::uint64_t From, std::uint64_t To,
        std::span<const std::byte> Initial, TRecord&& Record)
    {
        static_assert(std::is_same_v<std::invoke_result_t<TRecord&,const FBufferStep&>,std::uint64_t>);
        std::uint64_t Recipe{};
        auto Result = RecordRDG(Graph, From, To, Initial, [&](const FBufferStep& Step)
        {
            Recipe = Record(Step);
            return Recipe != 0;
        });
        if (Result.IsValid()) Pending.Content = Recipe;
        return Result;
    }

private:
    FBufferStep Prepare(FRDGGraphView& Graph, std::uint64_t From, std::uint64_t To,
                        std::span<const std::byte> Initial);
    FRDGBufferHandle Finish(FRDGGraphView& Graph, const FBufferStep& Binding) noexcept;
    std::array<FRHIBufferHandle,2> Buffers;
    FRHIBufferDesc Desc;
    FRDGSubmissionTicket Reader;
    FBufferVersion Current, Pending;
    FRDGBufferHandle Prior;
    std::uint32_t Writers{};
    bool Recording = false, Quarantined = false;
};

// Raw copy for hosts with their own provenance protocol. Destination is a
// dedicated GpuToCpu / TransferDst buffer retained until the graph retires.
// No submit, host wait or CPU access. See Readback.h for versioned requests.
[[nodiscard]] bool RecordReadback(FRDGGraphView& Graph, FRDGBufferHandle Source,
                                  FRHIBufferHandle Destination, const FRHIBufferDesc& Desc);
}
