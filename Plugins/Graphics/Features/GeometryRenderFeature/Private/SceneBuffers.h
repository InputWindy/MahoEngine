// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <RDG/IRDG.h>
#include <array>
#include <memory>
#include <span>
#include <utility>

namespace Maho::GPUDriven::Private
{
struct FBuffer
{
    FRHIBufferHandle Handle{};
    FRHIBufferDesc Desc{};
    bool Owned = false;
    // Only admitted, immutable buffers may be shared by different packets.
    // Keep a count per allocation rather than pinning entire old packets.
    // FSceneBuffers releases the last reference in its usual destroy batch.
    struct FReaders {};
    std::shared_ptr<FReaders> Readers{};
    [[nodiscard]] bool Shared() const noexcept { return Readers.use_count() > 1; }
    [[nodiscard]] FRDGBufferHandle Import(FRDGGraphView& Graph, ERHIBufferState Initial = ERHIBufferState::ShaderRead) const
    {
        if (!Handle.IsValid()) return {};
        return Graph.ImportExternalBuffer(Desc.DebugName, Handle, Desc, Initial);
    }
};

// Allocation ownership is per buffer. Graphs may borrow a retired slot's
// storage only after OnSlotReady, and only while it is still exclusive.
struct FSceneBuffers
{
    FSceneBuffers() = default;
    FSceneBuffers(const FSceneBuffers&) = delete;
    FSceneBuffers& operator=(const FSceneBuffers&) = delete;

    IRHIResources* Device = nullptr;
    FBuffer Objects, Vertices, SkinVertices, SkinChannels, Indices, Candidates, Windows, Rows, TransparentIDs;
    FBuffer Nodes, Roots, NanoInstances, NanoNodes, NanoClusters, NanoMask;

    auto Buffers() noexcept
    {
        return std::array{&Objects, &Vertices, &SkinVertices, &SkinChannels, &Indices, &Candidates, &Windows, &Rows,
            &Nodes, &Roots, &NanoInstances, &NanoNodes, &NanoClusters, &NanoMask, &TransparentIDs};
    }

    ~FSceneBuffers()
    {
        if (!Device) return;
        const auto List = Buffers();
        std::array<FRHIBufferHandle, std::tuple_size_v<decltype(List)>> Owned;
        std::size_t Count = 0;
        for (const auto* Entry : List)
            if (Entry->Readers ? !Entry->Shared() : Entry->Owned) Owned[Count++] = Entry->Handle;
        if (Count) Device->DestroyResources({}, std::span(Owned).first(Count));
    }

    // Only after this slot has retired. An aborted graph before admission
    // owns its new allocations only. The previous packet remains drawable.
    void Adopt(FSceneBuffers& Retired) noexcept
    {
        const auto New = Buffers(), Old = Retired.Buffers();
        for (std::size_t I = 0; I < New.size(); ++I)
            if (New[I]->Handle.IsValid() && !New[I]->Owned && !New[I]->Readers)
                New[I]->Owned = std::exchange(Old[I]->Owned, false);
    }

    template<class T>
    static bool Admit(std::shared_ptr<T>& Slot, const std::shared_ptr<T>& Packet,
                      const T* Previous, std::span<const FRHIHostBufferWrite> Writes)
    {
        if (Previous)
        {
            if (Slot.get() != Previous || Slot.use_count() != 1) return false;
            Packet->Adopt(*Slot);
            // A failed batch may have written a prefix into borrowed storage.
            // Always invalidate the old packet before the first write.
            Slot.reset();
        }
        if (!Writes.empty() && !Packet->Device->WriteHostBuffers(Writes)) return false;
        Slot = Packet;
        return true;
    }
};
} // namespace Maho::GPUDriven::Private
