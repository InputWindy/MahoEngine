// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <SurfaceCache/CardTypes.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <numeric>
#include <span>
#include <utility>
#include <vector>

namespace Maho::SurfaceCache
{
// Immutable object upload packet. The first N records retain their original
// indices. A stackless bounding hierarchy and a permutation of the indices
// follow in the same storage buffer. No shader binding or traversal stack is
// needed for a second table. Each leaf owns eight indices except the last.
class FCardLookup
{
    using U32 = std::uint32_t;
    static constexpr U32 LeafSize = 8;
    static constexpr U32 ObjectWords = sizeof(FSurfaceCardSet)/4;
    static constexpr float Limit = (std::numeric_limits<float>::max)();
    std::vector<U32> Words;
    U32 Count{};

    static bool Bounded(const FSurfaceCardSet& Object) noexcept
    {
        // A missing radius is a valid unbounded set. Extreme squares could
        // overflow or be flushed to zero in the shader's exact sphere test.
        const float R = Object.WorldBoundsExtent[3];
        if (!(R > 1.e-18f && R < 1.e18f)) return false;
        for (unsigned K=0; K<3; ++K)
            if (!(std::abs(Object.WorldBoundsCenter[K]) < Limit*.5f)) return false;
        return true;
    }

public:
    [[nodiscard]] static constexpr U32 NodeCount(U32 Objects) noexcept
    {
        return Objects > LeafSize ? ((Objects - 1) / LeafSize) * 2 + 1 : 0;
    }

    [[nodiscard]] static constexpr std::uint64_t TableBytes(U32 Objects, bool Indexed) noexcept
    {
        const auto Nodes = Indexed ? NodeCount(Objects) : 0;
        return std::uint64_t{Objects} * sizeof(FSurfaceCardSet)
            + (Nodes ? (std::uint64_t{Nodes} * 8 + Objects) * 4 : 0);
    }

    [[nodiscard]] U32 Nodes() const noexcept { return NodeCount(Count); }
    [[nodiscard]] std::span<const U32> Packet() const noexcept { return Words; }

    // Validate the exact bytes. An address, object count, asset ID or caller
    // revision cannot establish that a previous partition is still correct.
    [[nodiscard]] bool Matches(std::span<const FSurfaceCardSet> Objects) const noexcept
    {
        return Nodes() && Count == Objects.size() && Words.size() >= Objects.size()*ObjectWords
            && !std::memcmp(Words.data(), Objects.data(), Objects.size_bytes());
    }

    // The legacy compact format remains appropriate for a single leaf or
    // when no set declares a conservative radius. The caller uploads the
    // original span in that case. No reference to input storage is retained.
    [[nodiscard]] bool Build(std::span<const FSurfaceCardSet> Objects)
    {
        if (Objects.size() > (1u<<24)) return false;
        const auto N = static_cast<U32>(Objects.size());
        const auto NodeTotal = NodeCount(N);
        if (!NodeTotal || std::ranges::none_of(Objects, Bounded))
        {
            Words.clear();
            Count = 0;
            return true;
        }

        std::vector<U32> Packed(static_cast<std::size_t>(TableBytes(N,true)/4));
        std::memcpy(Packed.data(), Objects.data(), Objects.size_bytes());
        auto* Tree = Packed.data() + N*ObjectWords;
        auto* Ids = Tree + NodeTotal*8;
        std::iota(Ids, Ids+N, U32{});
        U32 Next = 0;
        const auto Partition = [&](const auto& Self, U32 First, U32 Last) -> void
        {
            auto* Node = Tree + (Next++)*8;
            float Lo[3] = {Limit,Limit,Limit}, Hi[3] = {-Limit,-Limit,-Limit};
            bool Unbounded = false;
            for (auto I=First; I<Last; ++I)
            {
                const auto& O = Objects[Ids[I]];
                if (!Bounded(O)) { Unbounded = true; continue; }
                const auto R = O.WorldBoundsExtent[3]*1.00001f;
                for (unsigned K=0; K<3; ++K)
                {
                    Lo[K] = (std::min)(Lo[K], O.WorldBoundsCenter[K]-R);
                    Hi[K] = (std::max)(Hi[K], O.WorldBoundsCenter[K]+R);
                }
            }
            unsigned Axis = 0;
            for (unsigned K=0; K<3; ++K)
            {
                if (double(Hi[K])-Lo[K] > double(Hi[Axis])-Lo[Axis]) Axis = K;
                Node[K] = std::bit_cast<U32>(Unbounded ? -Limit : std::nextafter(Lo[K],-Limit));
                Node[K+4] = std::bit_cast<U32>(Unbounded ? Limit : std::nextafter(Hi[K],Limit));
            }
            if (Last-First <= LeafSize)
            {
                Node[7] = First+1;
                std::sort(Ids+First, Ids+Last);
            }
            else
            {
                const U32 Mid = First + ((Last-First+LeafSize-1)/LeafSize/2)*LeafSize;
                std::nth_element(Ids+First, Ids+Mid, Ids+Last, [&](U32 A,U32 B)
                {
                    const auto& OA = Objects[A];
                    const auto& OB = Objects[B];
                    const auto X = Bounded(OA) ? OA.WorldBoundsCenter[Axis] : Limit;
                    const auto Y = Bounded(OB) ? OB.WorldBoundsCenter[Axis] : Limit;
                    return X == Y ? A < B : X < Y;
                });
                Self(Self,First,Mid);
                Self(Self,Mid,Last);
            }
            Node[3] = Next; // exclusive subtree end
        };
        Partition(Partition,0,N);
        if (Next != NodeTotal) return false;
        Count = N;
        Words = std::move(Packed);
        return true;
    }
};
} // namespace Maho::SurfaceCache
