// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Material/VertexFactories/QuantizedCodec.h>
#include <RDG/PassParameters.h>

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

namespace Maho
{
// An independent, numbered semantic. Coordinates start at 1 because UV0
// belongs to the base vertex stream. Color and user data start at 0.
// Index is not a slot count: specifying UV37 costs exactly one channel.
enum class EVertexChannel : std::uint32_t { UV, Color, Data };
enum class EVertexChannelFormat : std::uint32_t { Half2, Float2, UNorm8x4, Half4, Float4 };

struct FVertexChannel
{
    EVertexChannel Kind;
    std::uint32_t Index;
    EVertexChannelFormat Format;
    std::span<const FShaderFloat2> Pairs{};
    std::span<const FShaderFloat4> Vectors{};

    [[nodiscard]] static FVertexChannel UV(std::uint32_t Index, std::span<const FShaderFloat2> Values,
        EVertexChannelFormat Format = EVertexChannelFormat::Half2) noexcept
    {
        return {EVertexChannel::UV, Index, Format, Values, {}};
    }
    [[nodiscard]] static FVertexChannel Color(std::uint32_t Index, std::span<const FShaderFloat4> Values,
        EVertexChannelFormat Format = EVertexChannelFormat::UNorm8x4) noexcept
    {
        return {EVertexChannel::Color, Index, Format, {}, Values};
    }
    [[nodiscard]] static FVertexChannel Data(std::uint32_t Index, std::span<const FShaderFloat4> Values,
        EVertexChannelFormat Format = EVertexChannelFormat::Float4) noexcept
    {
        return {EVertexChannel::Data, Index, Format, {}, Values};
    }
};

// Packed rows for nonempty, nonoverlapping vertex ranges. No allocation
// for uncovered vertices or absent semantics. Values are owned, immutable
// after publication. Build on one thread; concurrent const access is safe.
// Failed appends return false, allocation failures propagate.
class FVertexChannelStore
{
    using F = EVertexChannelFormat;
    struct FField
    {
        std::uint32_t Key, Offset;
        F Format;
        bool operator==(const FField&) const = default;
    };
    struct FRange
    {
        std::uint32_t First, End, Start, Stride;
        std::vector<FField> Fields;
    };
    std::vector<FRange> Ranges;
    // Published scene revisions share the encoded vertex payload. The only
    // writable references stay inside Append/AppendVertex. Allocate first,
    // then replace the shared pointer so a failed copy preserves the source.
    using FWords = std::vector<std::uint32_t>;
    std::shared_ptr<FWords> SharedWords;

    FWords& EditWords()
    {
        if (!SharedWords) SharedWords = std::make_shared<FWords>();
        else if (SharedWords.use_count() != 1) SharedWords = std::make_shared<FWords>(*SharedWords);
        return *SharedWords;
    }
    friend class FVertexChannelDirectory;

    static constexpr std::uint32_t Limit = 1u << 30u;
    static constexpr std::uint32_t Key(EVertexChannel Kind, std::uint32_t Index) noexcept
    {
        return (static_cast<std::uint32_t>(Kind) << 30u) | Index;
    }

    static constexpr std::uint32_t Width(F Format) noexcept
    {
        return Format == F::Float4 ? 4u : (Format == F::Float2 || Format == F::Half4) ? 2u : 1u;
    }

    // Reject duplicate semantics and arithmetic overflow before allocating
    // a potentially large vertex block. Physical offsets keep source order.
    static bool Prepare(FRange& R, std::uint32_t Count, std::span<const FVertexChannel> Channels)
    {
        for (const auto& C : Channels)
        {
            if (C.Index >= Limit || C.Kind > EVertexChannel::Data || C.Format > F::Float4) return false;
            if (C.Kind == EVertexChannel::UV)
            {
                if (!C.Index || C.Format > F::Float2 || C.Pairs.size() != Count || !C.Vectors.empty()) return false;
            }
            else if (C.Format < F::UNorm8x4 || !C.Pairs.empty() || C.Vectors.size() != Count) return false;
            if (R.Stride > (UINT32_MAX >> 3u)) return false;
            R.Fields.push_back({Key(C.Kind,C.Index), R.Stride, C.Format});
            R.Stride += Width(C.Format);
        }
        if (Count > (UINT32_MAX - R.Start) / R.Stride) return false;
        std::ranges::sort(R.Fields, {}, &FField::Key);
        for (std::size_t I = 1; I < R.Fields.size(); ++I)
            if (R.Fields[I-1].Key == R.Fields[I].Key) return false;
        return true;
    }

    [[nodiscard]] static bool Encode(const FVertexChannel& C, std::size_t I, std::uint32_t* Dest) noexcept
    {
        using QuantizedVertexDetail::EncodeHalf;
        const bool Pair = C.Kind == EVertexChannel::UV;
        const float* V = Pair ? C.Pairs[I].data() : C.Vectors[I].data();
        if (C.Format == F::UNorm8x4)
        {
            std::uint32_t Word = 0;
            for (unsigned J = 0; J < 4; ++J)
            {
                if (!(V[J] >= 0 && V[J] <= 1)) return false;
                Word |= static_cast<std::uint32_t>(V[J] * 255.f + .5f) << (8u * J);
            }
            Dest[0] = Word;
        }
        else if (C.Format == F::Half2 || C.Format == F::Half4)
        {
            for (unsigned J = 0; J < (Pair ? 1u : 2u); ++J)
            {
                std::uint16_t X, Y;
                if (!EncodeHalf(V[J*2], X) || !EncodeHalf(V[J*2+1], Y)) return false;
                Dest[J] = X | (std::uint32_t{Y} << 16);
            }
        }
        else for (unsigned J = 0; J < (Pair ? 2u : 4u); ++J)
        {
            if (!std::isfinite(V[J])) return false;
            Dest[J] = std::bit_cast<std::uint32_t>(V[J]);
        }
        return true;
    }

    [[nodiscard]] const FRange* Find(std::uint32_t Vertex) const noexcept
    {
        const auto It = std::ranges::upper_bound(Ranges, Vertex, {}, &FRange::End);
        return It != Ranges.end() && It->First <= Vertex ? &*It : nullptr;
    }

    [[nodiscard]] FShaderFloat4 Read(std::uint32_t Vertex, EVertexChannel Kind, std::uint32_t Index) const noexcept
    {
        const auto* R = Find(Vertex);
        const auto Missing = Kind == EVertexChannel::Color ? FShaderFloat4{1,1,1,1} : FShaderFloat4{};
        if (!R || Index >= Limit) return Missing;
        const auto Id = Key(Kind, Index);
        const auto It = std::ranges::lower_bound(R->Fields, Id, {}, &FField::Key);
        if (It == R->Fields.end() || It->Key != Id) return Missing;
        const auto* P = Words().data() + R->Start + (Vertex - R->First) * R->Stride + It->Offset;
        FShaderFloat4 Value{};
        if (It->Format == F::UNorm8x4)
            for (unsigned I=0; I<4; ++I) Value[I] = float((P[0] >> (I*8)) & 255u) / 255.f;
        else if (It->Format == F::Half2 || It->Format == F::Half4)
            for (unsigned I=0; I<(It->Format == F::Half2 ? 2u : 4u); ++I)
                Value[I] = QuantizedVertexDetail::DecodeHalf(static_cast<std::uint16_t>(P[I/2] >> ((I%2)*16)));
        else for (unsigned I=0; I<(It->Format == F::Float2 ? 2u : 4u); ++I)
            Value[I] = std::bit_cast<float>(P[I]);
        return Value;
    }

public:
    [[nodiscard]] bool empty() const noexcept { return Ranges.empty(); }
    [[nodiscard]] std::uint32_t EndVertex() const noexcept { return empty() ? 0 : Ranges.back().End; }
    [[nodiscard]] std::span<const std::uint32_t> Words() const noexcept
    {
        return SharedWords ? std::span<const std::uint32_t>(*SharedWords) : std::span<const std::uint32_t>{};
    }
    [[nodiscard]] bool IsDense() const noexcept { return Ranges.size() == 1 && Ranges.front().First == 0; }
    [[nodiscard]] std::uint32_t DenseStride() const noexcept { return IsDense() ? Ranges.front().Stride : 0; }
    [[nodiscard]] bool Has(std::uint32_t Vertex, EVertexChannel Kind, std::uint32_t Index) const noexcept
    {
        const auto* R = Find(Vertex);
        return R && Kind <= EVertexChannel::Data && Index < Limit
            && std::ranges::binary_search(R->Fields, Key(Kind, Index), {}, &FField::Key);
    }

    [[nodiscard]] FShaderFloat2 ReadUV(std::uint32_t Vertex, std::uint32_t Index,
        FShaderFloat2 UV0 = {}) const noexcept
    {
        if (!Index) return UV0;
        const auto V = Read(Vertex, EVertexChannel::UV, Index);
        return {V[0], V[1]};
    }
    [[nodiscard]] FShaderFloat4 ReadColor(std::uint32_t Vertex, std::uint32_t Index) const noexcept
    {
        return Read(Vertex, EVertexChannel::Color, Index);
    }
    [[nodiscard]] FShaderFloat4 ReadData(std::uint32_t Vertex, std::uint32_t Index) const noexcept
    {
        return Read(Vertex, EVertexChannel::Data, Index);
    }

    // Validate an unselected LOD without retaining or allocating its payload.
    [[nodiscard]] static bool Validate(std::uint32_t Count, std::span<const FVertexChannel> Channels)
    {
        if (Channels.empty()) return true;
        FRange R{};
        if (!Count || Channels.size() > UINT32_MAX/4u || !Prepare(R,Count,Channels)) return false;
        std::uint32_t Scratch[4];
        for (const auto& C : Channels)
            for (std::uint32_t I=0; I<Count; ++I)
                if (!Encode(C,I,Scratch)) return false;
        return true;
    }

    // Optional extra streams are already packed in cooked global vertex
    // order. Copy only the window needed by this page without requantizing.
    [[nodiscard]] bool Append(std::uint32_t First, std::uint32_t Count, std::span<const FVertexChannel> Channels,
        const FVertexChannelStore* Extra = nullptr, std::uint32_t ExtraFirst = 0)
    {
        if (First < EndVertex() || Count > UINT32_MAX-First || Extra == this) return false;
        if (Channels.empty() && !Extra) return true;
        if (!Count || Channels.size() > UINT32_MAX/4u) return false;
        FRange R{First, First + Count, static_cast<std::uint32_t>(Words().size()), 0, {}};
        if (Extra)
        {
            if (!Extra->IsDense() || ExtraFirst > Extra->EndVertex() || Count > Extra->EndVertex()-ExtraFirst)
                return false;
            R.Fields = Extra->Ranges.front().Fields;
            R.Stride = Extra->DenseStride();
        }
        const auto Base = R.Stride;
        if (!Prepare(R, Count, Channels)) return false;
        auto& Payload = EditWords();
        Payload.resize(R.Start + Count * R.Stride);
        auto* P = Payload.data() + R.Start;
        for (std::uint32_t I = 0; I < Count; ++I, P += R.Stride)
        {
            if (Extra) std::copy_n(Extra->Words().data() + (ExtraFirst + I) * Extra->DenseStride(),
                                   Extra->DenseStride(), P);
            auto Offset = Base;
            for (const auto& C : Channels)
            {
                if (!Encode(C, I, P + Offset))
                {
                    Payload.resize(R.Start);
                    return false;
                }
                Offset += Width(C.Format);
            }
        }
        if (!empty() && First == EndVertex() && Ranges.back().Fields == R.Fields)
            Ranges.back().End = R.End;
        else
        {
            const auto Start = R.Start;
            try { Ranges.push_back(std::move(R)); }
            catch (...) { Payload.resize(Start); throw; }
        }
        return true;
    }

    // Virtual-cut compaction can reorder and drop vertices. Extend compatible
    // runs directly, preserving every encoded bit and leaving holes implicit.
    [[nodiscard]] bool AppendVertex(std::uint32_t Dest, const FVertexChannelStore& Source, std::uint32_t Vertex)
    {
        if (Dest < EndVertex() || Dest == UINT32_MAX || this == &Source) return false;
        const auto* R = Source.Find(Vertex);
        if (!R) return true;
        if (R->Stride > UINT32_MAX-Words().size()) return false;
        auto& Payload = EditWords();
        const auto Start = static_cast<std::uint32_t>(Payload.size());
        const auto* P = Source.Words().data() + R->Start + (Vertex-R->First)*R->Stride;
        Payload.insert(Payload.end(), P, P + R->Stride);
        if (!empty() && EndVertex() == Dest && Ranges.back().Fields == R->Fields) ++Ranges.back().End;
        else
        {
            try { Ranges.push_back({Dest, Dest+1, Start, R->Stride, R->Fields}); }
            catch (...) { Payload.resize(Start); throw; }
        }
        return true;
    }
};

// The GPU buffer starts with a compact, sorted directory followed by the
// store's raw Words(). Multiple page windows can address disjoint payloads
// in the same allocation. Relocating a window changes only its directory.
class FVertexChannelDirectory
{
    std::vector<std::uint32_t> Entries, Fields;
    std::uint32_t End = 0, RequiredWords = 0;

    [[nodiscard]] bool SameLayout(const FVertexChannelStore::FRange& R) const noexcept
    {
        if (Entries.empty()) return false;
        auto I = Entries.back();
        if (Fields[I++] != R.Stride || Fields[I++] != R.Fields.size()) return false;
        for (const auto& Field : R.Fields)
            if (Fields[I++] != Field.Key
                || Fields[I++] != ((Field.Offset << 3u) | static_cast<std::uint32_t>(Field.Format))) return false;
        return true;
    }

public:
    [[nodiscard]] bool Add(const FVertexChannelStore& Store, std::uint32_t VertexBase = 0,
        std::uint32_t WordBase = 0)
    {
        if (Store.empty()) return true;
        if (Store.EndVertex() > UINT32_MAX-VertexBase || Store.Words().size() > UINT32_MAX-WordBase
            || Store.Ranges.front().First + VertexBase < End) return false;
        const auto Required = std::max(RequiredWords, WordBase + static_cast<std::uint32_t>(Store.Words().size()));
        const auto NewEntries = Entries.size() + 4ull * Store.Ranges.size();
        std::uint64_t NewFields = Fields.size();
        for (const auto& R : Store.Ranges) NewFields += 2ull + 2ull * R.Fields.size();
        if (2ull + NewEntries + NewFields + Required > UINT32_MAX) return false;
        // Complete both allocations before changing either sequence. Grow
        // geometrically when publishing many independent streaming pages.
        const auto Grow = [](auto& Words, std::uint64_t Size)
        {
            if (Size > Words.capacity())
                Words.reserve(static_cast<std::size_t>(std::max<std::uint64_t>(Size, Words.capacity()*2ull)));
        };
        Grow(Entries, NewEntries);
        Grow(Fields, NewFields);
        for (const auto& R : Store.Ranges)
        {
            // Adjacent streamed pages often use one layout. Share it even
            // across gaps, but coalesce rows only when both addresses meet.
            const auto First = R.First + VertexBase, Last = R.End + VertexBase;
            const auto Start = R.Start + WordBase;
            if (SameLayout(R))
            {
                auto* Prev = Entries.data() + Entries.size() - 4u;
                if (Prev[1] == First && Prev[2] + (First - Prev[0]) * R.Stride == Start)
                    Prev[1] = Last;
                else
                    Entries.insert(Entries.end(), {First, Last, Start, Prev[3]});
                continue;
            }
            Entries.insert(Entries.end(), {First, Last, Start, static_cast<std::uint32_t>(Fields.size())});
            Fields.push_back(R.Stride);
            Fields.push_back(static_cast<std::uint32_t>(R.Fields.size()));
            for (const auto& Field : R.Fields)
            {
                Fields.push_back(Field.Key);
                Fields.push_back((Field.Offset << 3u) | static_cast<std::uint32_t>(Field.Format));
            }
        }
        End = VertexBase + Store.EndVertex();
        RequiredWords = Required;
        return true;
    }

    [[nodiscard]] bool Build(std::vector<std::uint32_t>& Out, std::uint32_t PayloadWords,
                             std::uint32_t Reserve = 0) const
    {
        Out.clear();
        if (Entries.empty()) return !PayloadWords;
        if (PayloadWords < RequiredWords) return false;
        const auto Size = std::max<std::uint64_t>(Reserve, 2ull + Entries.size() + Fields.size());
        if (Size > UINT32_MAX-PayloadWords) return false;
        Out.reserve(static_cast<std::size_t>(Size));
        Out.push_back(static_cast<std::uint32_t>(Entries.size()/4));
        Out.push_back(static_cast<std::uint32_t>(Size));
        Out.insert(Out.end(), Entries.begin(), Entries.end());
        Out.insert(Out.end(), Fields.begin(), Fields.end());
        Out.resize(static_cast<std::size_t>(Size));
        return true;
    }
};
} // namespace Maho
