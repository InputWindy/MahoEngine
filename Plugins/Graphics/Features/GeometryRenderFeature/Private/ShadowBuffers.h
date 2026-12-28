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
    };

    bool Upload(const std::array<FStream,N>& Streams)
    {
        std::vector<FRHIHostBufferWrite> Writes;
        Writes.reserve(N);
        std::array<FBuffer*,N> Targets{};
        for (std::size_t I = 0; I < N; ++I)
        {
            const auto& S = Streams[I];
            if (S.Bytes.empty()) continue; // no optional silhouette columns
            auto& B = Buffers[I];
            B.Desc = {S.Bytes.size(), S.Usage | ERHIBufferUsage::TransferDst, ERHIMemoryUsage::GpuOnly, S.Name};
            B.Handle = Device->CreateBuffer(B.Desc);
            if (!B.Handle.IsValid()) return false;
            Writes.push_back({B.Handle, S.Bytes});
            Targets[Writes.size()-1] = &B;
        }
        return Transfer.Prepare(*Device, std::span(Targets).first(Writes.size()), Writes) && Writes.empty();
    }
    void OnDeviceFault() noexcept
    {
        Device = nullptr;
        Buffers = {};
        Transfer.OnDeviceFault();
        Pins.OnDeviceFault();
    }

    void Observe(const FRDGExecution& Execution) const noexcept { Transfer.Observe(Execution); }
    bool Record(FRDGGraphView& Graph, std::string_view Name) const
    {
        std::uint64_t Bytes = 0, Ranges = 0;
        return Device && Graph.IsValid() && !Graph.HasBuildError()
            && Transfer.Record(Graph, Pins, Name, Bytes, Ranges);
    }
    const FBuffer& operator[](std::size_t I) const noexcept { return Buffers[I]; }
};
} // namespace Maho::GPUDriven::Private
