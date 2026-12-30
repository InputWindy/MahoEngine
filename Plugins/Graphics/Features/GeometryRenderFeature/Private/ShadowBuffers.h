// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include "GeometryUpload.h"

namespace Maho::GPUDriven::Private
{
// A single upload for all streams of one immutable caster packet. The
// public caster object is pinned by its owner until GPU retirement.
template<std::size_t N>
class TShadowBuffers
{
    IRHIResources* Device;
    std::array<FBuffer,N> Buffers{};
    mutable FGeometryPins Pins;
    mutable FGeometryUpload Transfer;
public:
    explicit TShadowBuffers(IRHIResources& D) : Device(&D) {}
    TShadowBuffers(const TShadowBuffers&) = delete;
    ~TShadowBuffers()
    {
        if (!Device) return;
        std::array<FRHIBufferHandle,N> Handles{};
        std::size_t Count = 0;
        for (const auto& B : Buffers)
            if (B.Handle.IsValid()) Handles[Count++] = B.Handle;
        if (Count) Device->DestroyResources({}, std::span(Handles).first(Count));
    }

    struct FStream
    {
        std::string_view Name;
        ERHIBufferUsage Usage;
        std::span<const std::byte> Bytes;
        std::span<const std::byte> Prefix{};
        // Nonzero only for a counted stream. Unused capacity is never
        // interpreted as data, and a tight allocation is always sufficient.
        std::uint64_t Headroom = 0;
    };

    // A producer may donate an exclusive, retired packet with identical
    // prefix bytes. Never take its allocations until the upload is accepted.
    bool Retire() noexcept
    {
        if (!Device || !Transfer.Ready()) return false;
        Pins = {};
        Transfer = {};
        return true;
    }

    bool Upload(const std::array<FStream,N>& Streams, TShadowBuffers* Retired = nullptr)
    {
        std::vector<FRHIHostBufferWrite> Writes;
        Writes.reserve(N*2);
        std::size_t Count = 0;
        std::array<FBuffer*,N> Targets{};
        for (std::size_t I = 0; I < N; ++I)
        {
            const auto& S = Streams[I];
            const auto Size = S.Bytes.size() + S.Prefix.size();
            if (!Size) continue;
            auto& B = Buffers[I];
            B.Desc = {Size, S.Usage | ERHIBufferUsage::TransferDst, ERHIMemoryUsage::GpuOnly, S.Name};
            const auto* Old = Retired && Retired->Device == Device ? &Retired->Buffers[I] : nullptr;
            const bool Take = Old && Old->Handle.IsValid() && Old->Desc.Usage == B.Desc.Usage
                && (Old->Desc.SizeBytes == Size || (S.Headroom && Old->Desc.SizeBytes > Size));
            if (Take) B.Desc.SizeBytes = Old->Desc.SizeBytes;
            else if (S.Headroom)
            {
                const auto Limit = Device->GetCapabilities().MaxStorageBufferRange;
                if (Size <= Limit && S.Headroom <= Limit-Size) B.Desc.SizeBytes += S.Headroom;
            }
            B.Handle = Take ? std::exchange(Retired->Buffers[I].Handle,{}) : Device->CreateBuffer(B.Desc);
            if (!B.Handle.IsValid() && B.Desc.SizeBytes != Size)
            {
                B.Desc.SizeBytes = Size;
                B.Handle = Device->CreateBuffer(B.Desc);
            }
            if (!B.Handle.IsValid()) return false;
            if (!Take && !S.Prefix.empty()) Writes.push_back({B.Handle, S.Prefix});
            if (!S.Bytes.empty()) Writes.push_back({B.Handle, S.Bytes, S.Prefix.size()});
            if (!Take || !S.Bytes.empty()) Targets[Count++] = &B;
        }
        return Transfer.Prepare(*Device, std::span(Targets).first(Count), Writes, Retired != nullptr) && Writes.empty();
    }
    void OnDeviceFault() noexcept
    {
        Device = nullptr;
        Buffers = {};
        Transfer.OnDeviceFault();
        Pins.OnDeviceFault();
    }

    bool Record(FRDGGraphView& Graph, std::string_view Name) const
    {
        std::uint64_t Bytes = 0, Ranges = 0;
        return Device && Graph.IsValid() && !Graph.HasBuildError()
            && Transfer.Record(Graph, Pins, Name, Bytes, Ranges);
    }
    const FBuffer& operator[](std::size_t I) const noexcept { return Buffers[I]; }
};
} // namespace Maho::GPUDriven::Private
