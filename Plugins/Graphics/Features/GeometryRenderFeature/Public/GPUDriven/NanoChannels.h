// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Material/VertexFactories/Channels.h>
#include <NanoMesh/INanoMesh.h>

namespace Maho::GPUDriven
{
// The NMC3 directory identifies each built-in semantic once. Optional
// additional streams follow the decoded asset's global vertex order, not
// source-model indices. Disallow overrides to keep raster and shadow data
// identical even if only a single page is decoded.
[[nodiscard]] inline bool NanoChannelStride(const auto& Asset, const FVertexChannelStore* Extra,
    std::uint32_t& Stride) noexcept
{
    if (Extra && !Extra->IsDense()) return false;
    Stride = Extra ? Extra->DenseStride() : 0;
    unsigned Seen = 0;
    for (const auto& Field : Asset.Attributes)
    {
        const auto Accept = [&](unsigned Bit, EVertexChannel Kind, std::uint32_t Index, unsigned Size)
        {
            if ((Seen & Bit) || (Extra && Extra->Has(0, Kind, Index)) || Size > UINT32_MAX-Stride)
                return false;
            Seen |= Bit;
            Stride += Size;
            return true;
        };
        switch (Field.AttributeType)
        {
        case ENanoAttributeType::UV1:
            if (Field.ComponentCount != 2 || !Accept(1, EVertexChannel::UV, 1, 1)) return false;
            break;
        case ENanoAttributeType::Color:
            if (Field.ComponentCount != 4 || !Accept(2, EVertexChannel::Color, 0, 1)) return false;
            break;
        case ENanoAttributeType::Custom0:
            if (!Field.ComponentCount || Field.ComponentCount > 4 || !Accept(4, EVertexChannel::Data, 0, 4))
                return false;
            break;
        default: break;
        }
    }
    return true;
}

[[nodiscard]] inline bool PackNanoChannels(const auto& Asset, FVertexChannelStore& Dest,
    std::uint32_t Base = 0, const FVertexChannelStore* Extras = nullptr, std::uint32_t First = 0)
{
    std::uint32_t Stride = 0;
    if (!NanoChannelStride(Asset, Extras, Stride)) return false;
    if (!Stride) return true;
    if (Asset.Positions.size() > UINT32_MAX/Stride) return false;
    const auto Count = static_cast<std::uint32_t>(Asset.Positions.size());
    if constexpr (std::is_same_v<std::remove_cvref_t<decltype(Asset)>, FNanoMeshAsset>)
        if (Extras && (First || Extras->EndVertex() != Count)) return false;
    std::vector<FShaderFloat2> UV;
    std::vector<FShaderFloat4> Color, Data;
    std::vector<FVertexChannel> Streams;
    for (const auto& Field : Asset.Attributes)
    {
        const auto Type = Field.AttributeType;
        if (Type != ENanoAttributeType::UV1 && Type != ENanoAttributeType::Color && Type != ENanoAttributeType::Custom0)
            continue;
        if (Field.Data.size() != std::uint64_t{Count} * Field.ComponentCount) return false;
        const auto Read = [&](auto& Values)
        {
            Values.resize(Count);
            for (std::size_t I = 0; I < Count; ++I)
                std::copy_n(Field.Data.data()+I*Field.ComponentCount, Field.ComponentCount, Values[I].begin());
        };
        if (Type == ENanoAttributeType::UV1)
        {
            Read(UV);
            Streams.push_back(FVertexChannel::UV(1,UV));
        }
        else if (Type == ENanoAttributeType::Color)
        {
            Read(Color);
            Streams.push_back(FVertexChannel::Color(0,Color));
        }
        else
        {
            Read(Data);
            Streams.push_back(FVertexChannel::Data(0,Data));
        }
    }
    return Dest.Append(Base, Count, Streams, Extras, First);
}
} // namespace Maho::GPUDriven
