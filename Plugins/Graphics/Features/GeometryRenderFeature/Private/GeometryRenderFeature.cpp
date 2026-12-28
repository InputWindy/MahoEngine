// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <GPUDriven/GeometryRenderFeature.h>
#include <MaterialResolveRenderFeature/MaterialResolveRenderFeature.h>
#include <GPUDriven/Detail/ViewResources.h>
#include "Translucency.h"
#include <RenderScene/RenderSceneGraphics.h>
#include "Programs.h"
#include <RHI/TextureLayout.h>
#include "GeometryUpload.h"
#include <GPUDriven/Detail/VirtualGeometryData.h>
#include <GPUDriven/Detail/HierarchyData.h>
#include <MaterialResolveRenderFeature/VisibilityBuffer.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <variant>

namespace Maho::GPUDriven
{
namespace
{
using U = ERHIBufferUsage;
using B = ERHIBufferState;
using T = ERHITextureUsage;
constexpr std::uint32_t CommandStride = sizeof(FRHIDrawIndexedIndirectCommand);
static_assert(CommandStride == 20);

constexpr std::uint32_t BlendBit(ESurfaceBlend Mode)
{
    return 1u << static_cast<std::uint32_t>(Mode);
}
constexpr auto OpaqueMask = BlendBit(ESurfaceBlend::Opaque);
constexpr auto MaskedMask = BlendBit(ESurfaceBlend::Masked);
constexpr auto TranslucentMask = BlendBit(ESurfaceBlend::Translucent);

static_assert(TranslucentMask == 4u); // CullSource ordered-slot mode

template<class V>
FRDGBufferHandle Uniform(FRDGGraphView& Graph, const V& Data)
{
    return Graph.CreateTransientBuffer({sizeof(V), U::Uniform, ERHIMemoryUsage::CpuToGpu,
        "GPUDriven.Uniform"}, std::as_bytes(std::span(&Data, 1)));
}

// A scene packet is immutable. A slot retains its input buffers until
// OnSlotReady for its next graph or a successful drain. No recorded callback
// captures a feature, mutable scene, service pointer or producer span.
struct FResident : Private::FSceneBuffers
{
    Private::FGeometryUpload Transfer;
    std::shared_ptr<const FScene> Scene;
    std::shared_ptr<const FHierarchy> Tree;
    std::shared_ptr<const FVirtualRecords> Nano;
    FQuantizedVertexLayout Layout;
    std::vector<std::shared_ptr<const FQuantizedStreams>> Prefix;
    std::vector<FSurfaceImage> Images;
    std::vector<std::size_t> MaskImages;
    std::vector<std::uint32_t> DisplacedLayers;
    std::uint64_t DeviceBytes = 0, TextureBytes = 0;

    [[nodiscard]] bool AdmitResidency(const FResidencyLimits& Limits, FSceneUploadStats& Stats) const noexcept
    {
        Stats.MaterialTextures = static_cast<std::uint32_t>(Images.size());
        Stats.MaterialTextureBytes = TextureBytes;
        Stats.DeviceResidentBytes = DeviceBytes;
        Stats.QuantizedPoolBytes = Vertices.Desc.SizeBytes;
        return DeviceBytes <= Limits.DeviceGeometryBytes && TextureBytes <= Limits.MaterialTextureBytes;
    }
    std::vector<std::uint32_t> Ranges;
    std::vector<std::uint32_t> BatchBlends, TaggedRows, Transparent;
    std::vector<Private::FTransparentRun> UnsortedRuns;
    std::uint32_t TransparentMask = 0;
    std::uint32_t Blends = 0, DeformedBlends = 0;
    std::uint32_t MaxRigidCorners = 0;

    const FScene& Geometry() const noexcept
    {
        return Nano && Nano->BaseScene ? *Nano->BaseScene : *Scene;
    }

    bool Plan(IRHIResources& RHI, const FRHICapabilities& Caps, const FPrograms& Programs,
              std::span<const FSurface> Surfaces, FResident* Previous, const FResidencyLimits& Limits,
              std::vector<FRHIHostBufferWrite>& Writes, FSceneUploadStats& Stats)
    {
        const auto& S = *Scene;
        if (!S.Snapshot || S.Materials.size() != Surfaces.size() || Programs.Slots().size() != Surfaces.size()
            || (!S.MaterialDisplacements.empty() && S.MaterialDisplacements.size() != Surfaces.size())
            || S.Candidates.empty() || S.Batches.empty()
            || !std::ranges::equal(S.Materials, Surfaces, {}, std::identity{}, &FSurface::Material)
            || S.Candidates.size() > UINT32_MAX / 16 || S.Batches.size() > S.Candidates.size()
            || (S.Candidates.size() + 63) / 64 > Caps.MaxComputeWorkGroupCount[0]) return false;

        const auto& Mesh = Geometry();
        const bool Streaming = Nano && Nano->BaseScene;
        const auto VertexCount = Streaming ? Nano->VertexCapacity : Mesh.Vertices.size();
        const auto IndexCount = Streaming ? Nano->IndexCapacity : Mesh.Indices.size();
        if (Mesh.Vertices.size() > VertexCount || Mesh.Indices.size() > IndexCount
            || Mesh.Channels.size() > Mesh.Vertices.size() || Mesh.SkinChannels.size() > Mesh.SkinVertices.size())
            return false;
        // Validate disjoint windows and GPU address ranges also for replacement
        // producers. Mesh index contents are validated by the producer at Build.
        Ranges.reserve(S.Batches.size());
        BatchBlends.reserve(S.Batches.size());
        DisplacedLayers.reserve(S.Batches.size());
        bool Instances = false, WithTangents = false;
        std::vector<bool> Used(Surfaces.size());
        std::size_t Next = 0;
        for (const auto& Batch : S.Batches)
        {
            if (Batch.First != Next || !Batch.Count || Batch.Count > S.Candidates.size() - Next
                || Batch.Count > Caps.MaxIndirectDrawCount || Batch.Geometry > EGeometry::Landscape
                || (Batch.Geometry != EGeometry::Rigid && Batch.ObjectIndex >= S.Objects.size())) return false;
            Instances |= Batch.Geometry == EGeometry::Rigid;
            if (Batch.Geometry == EGeometry::Skin && (Batch.Bones.empty() || Batch.Bones.size() != Batch.PreviousBones.size()
                || Batch.Bones.size() > Caps.MaxStorageBufferRange / sizeof(FShaderMatrix4))) return false;
            if (Batch.Geometry == EGeometry::Landscape && (!Batch.Heightmap.IsValid()
                || !Batch.Tile.Fits(Batch.Width, Batch.Height))) return false;
            std::uint32_t BatchMask = 0, WpoLayers = 0;
            for (const auto& Item : std::span(S.Candidates).subspan(Next, Batch.Count))
            {
                const auto& D = Item.Draw;
                if (Item.Batch != Ranges.size() || D.ObjectIndex >= S.Objects.size()
                    || D.MaterialIndex >= S.Materials.size() || D.IndexOffset >= IndexCount
                    || !Item.IndexCount || Item.IndexCount % 3 || Item.IndexCount > IndexCount - D.IndexOffset
                    || D.VertexOffset > INT32_MAX || (Batch.Geometry != EGeometry::Rigid && D.ObjectIndex != Batch.ObjectIndex))
                    return false;
                if (Batch.Geometry == EGeometry::Rigid || Batch.Geometry == EGeometry::Spline)
                    WithTangents |= Surfaces[D.MaterialIndex].NormalMap.Texture.IsValid();
                const auto Mode = Surfaces[D.MaterialIndex].Blend;
                if (Mode > ESurfaceBlend::Translucent) return false;
                if (Mode == ESurfaceBlend::Translucent && Programs.Transparency())
                {
                    if (!Programs.Transparency()->Sorted)
                    {
                        if (UnsortedRuns.empty() || UnsortedRuns.back().Batch != Item.Batch)
                            UnsortedRuns.push_back({Item.Batch, static_cast<std::uint32_t>(Transparent.size()), 0});
                        ++UnsortedRuns.back().Count;
                    }
                    TransparentMask |= Item.VisibilityMask;
                    Transparent.push_back(static_cast<std::uint32_t>(&Item - S.Candidates.data()));
                }
                if (Mode == ESurfaceBlend::Opaque && Surfaces[D.MaterialIndex].Program.Silhouette.MaxDisplacement > 0)
                    WpoLayers |= Item.VisibilityMask;
                BatchMask |= BlendBit(Mode);
                if (Batch.Geometry == EGeometry::Rigid && Mode == ESurfaceBlend::Opaque)
                    MaxRigidCorners = std::max(MaxRigidCorners, Item.IndexCount);
                Used[D.MaterialIndex] = true;
                if (Batch.Geometry == EGeometry::Landscape ? D.VertexOffset != 0
                    : D.VertexOffset >= (Batch.Geometry == EGeometry::Skin ? Mesh.SkinVertices.size() : VertexCount))
                    return false;
            }
            Ranges.push_back(Batch.First);
            BatchBlends.push_back(BatchMask);
            DisplacedLayers.push_back(WpoLayers);
            Blends |= BatchMask;
            if (Batch.Geometry != EGeometry::Rigid) DeformedBlends |= BatchMask;
            Next += Batch.Count;
        }
        if (Next != S.Candidates.size()) return false;
        for (std::size_t I = 0; I < Used.size(); ++I)
        {
            if (!Used[I]) continue;
            const auto Offset = Surfaces[I].Program.Silhouette.MaxDisplacement;
            if (Offset > 0 && (S.MaterialDisplacements.empty() || !(S.MaterialDisplacements[I] >= Offset)
                || !std::isfinite(S.MaterialDisplacements[I]))) return false;
            for (const auto* Image : {&Surfaces[I].Albedo, &Surfaces[I].NormalMap,
                                      &Surfaces[I].ORM, &Surfaces[I].EmissionMap,
                                      &Surfaces[I].Samples[0], &Surfaces[I].Samples[1]})
                if (Image->Texture.IsValid()) Images.push_back(*Image);
        }
        std::ranges::sort(Images, {}, [](const auto& Image) { return Image.Texture.Index; });
        const auto Duplicate = std::ranges::unique(Images, {}, &FSurfaceImage::Texture);
        Images.erase(Duplicate.begin(), Duplicate.end());
        for (std::size_t I = 0; I < Used.size(); ++I)
        {
            const auto& Srf = Surfaces[I];
            if (!Used[I] || Srf.Blend != ESurfaceBlend::Masked || !Srf.Albedo.Texture.IsValid()) continue;
            auto It = std::ranges::lower_bound(Images, Srf.Albedo.Texture.Index, {},
                [](const auto& Image){ return Image.Texture.Index; });
            if (It == Images.end() || It->Texture != Srf.Albedo.Texture) return false;
            MaskImages.push_back(static_cast<std::size_t>(It - Images.begin()));
        }
        std::ranges::sort(MaskImages);
        MaskImages.erase(std::ranges::unique(MaskImages).begin(), MaskImages.end());
        for (const auto& Image : Images)
        {
            const auto Payload = RHI::Texture2DPayloadBytes(Image.Desc);
            if (!Payload || Payload > Limits.MaterialTextureBytes - TextureBytes) return false;
            TextureBytes += Payload;
        }
        Device = &RHI;
        Writes.reserve(Buffers().size());
        // The CPU copy can be newer than the last successful GPU transfer
        // after rejection. A replacement then initializes all live windows.
        const bool Published = !Previous || Previous->Transfer.Ready();
        // Borrow each allocation independently. In particular, changing the
        // candidate count must not invalidate stable geometry windows.
        const auto Allocate = [&](Private::FBuffer FResident::* Field, std::string_view Name, U Usage, std::uint64_t Size)
        {
            if (!Size) return true;
            if (HasFlag(Usage, U::Storage) && Size > Caps.MaxStorageBufferRange) return false;
            // Dynamic object, command and material tables remain host-written
            // at admission. Geometry and its spatial/NanoMesh hierarchy are
            // consumed repeatedly on the device.
            const bool Local = Field != &FResident::Objects && Field != &FResident::Candidates
                && Field != &FResident::Windows && Field != &FResident::Rows && Field != &FResident::TransparentIDs;
            if (Local)
            {
                if (Size > Limits.DeviceGeometryBytes - DeviceBytes) return false;
                DeviceBytes += Size;
            }
            auto& To = this->*Field;
            if (Previous && (Previous->*Field).Desc.SizeBytes == Size)
            {
                To = Previous->*Field;
                To.Owned = false;
                return true;
            }
            To.Desc = {Size, Local ? Usage | U::TransferDst : Usage,
                Local ? ERHIMemoryUsage::GpuOnly : ERHIMemoryUsage::CpuToGpu, Name};
            To.Handle = RHI.CreateBuffer(To.Desc);
            To.Owned = To.Handle.IsValid();
            Stats.ResidentBuffersCreated += To.Owned;
            return To.Owned;
        };
        const auto Bytes = [](const auto& Data) { return std::as_bytes(std::span(Data)); };
        const auto Diff = [&](const Private::FBuffer& To, std::span<const std::byte> Current,
                              std::span<const std::byte> Old, std::uint64_t Offset = 0)
        {
            if (Current.empty()) return;
            if (To.Owned || Current.size() != Old.size()
                || (!Published && To.Desc.Memory == ERHIMemoryUsage::GpuOnly))
            {
                Writes.push_back({To.Handle, Current, Offset});
                return;
            }
            if (Current.data() == Old.data()) return;
            constexpr std::size_t Block = 4096;
            std::size_t Start = SIZE_MAX;
            for (std::size_t At = 0; At < Current.size(); At += Block)
            {
                const auto Count = std::min(Block, Current.size() - At);
                if (std::memcmp(Current.data() + At, Old.data() + At, Count))
                {
                    if (Start == SIZE_MAX) Start = At;
                }
                else if (Start != SIZE_MAX)
                {
                    Writes.push_back({To.Handle, Current.subspan(Start, At - Start), Offset + Start});
                    Start = SIZE_MAX;
                }
            }
            if (Start != SIZE_MAX) Writes.push_back({To.Handle, Current.subspan(Start), Offset + Start});
        };
        const auto Add = [&](Private::FBuffer FResident::* Field, std::string_view Name, U Usage,
                             const auto& Current, const auto& Old)
        {
            if (!Allocate(Field, Name, Usage, Bytes(Current).size())) return false;
            Diff(this->*Field, Bytes(Current), Bytes(Old));
            return true;
        };
        const auto& Old = Previous ? *Previous->Scene : S;
        const auto& PriorMesh = Previous ? Previous->Geometry() : Mesh;
        const bool StreamChannels = Streaming && !Nano->Windows.empty() && Nano->Windows.front().Geometry
            && !Nano->Windows.front().Geometry->Packed.Channels.empty();
        const auto ChannelCount = StreamChannels ? VertexCount : Mesh.Channels.size();
        std::uint64_t Size = 0;
        if (VertexCount && !FQuantizedVertexLayout::Make(VertexCount, S.QuantizationBounds.size(),
                WithTangents, Layout, Size, ChannelCount)) return false;
        if (!Allocate(&FResident::Vertices, "GPUDriven.Quantized", U::Storage, Size)
            || !Allocate(&FResident::Indices, "GPUDriven.Indices", U::Index | U::Storage,
                         std::uint64_t{IndexCount} * sizeof(std::uint32_t))) return false;

        // An allocation can have the same size with different plane offsets.
        // Writes always refer to this packet's persistent storage, never stack data.
        const bool Reuse = Published && Previous && !Vertices.Owned && Layout == Previous->Layout;
        constexpr auto Word = sizeof(std::uint32_t);
        const auto Upload = [&](const FQuantizedStreams& Packed, std::uint32_t Base, const FQuantizedStreams* Prior)
        {
            const auto Plane = [&](const auto& Data, auto Member, std::uint32_t Start)
            {
                const auto Offset = Word * std::uint64_t{Start} + std::uint64_t{Base} * sizeof(Data.front());
                Diff(Vertices, Bytes(Data), Prior ? Bytes(Prior->*Member) : std::span<const std::byte>{}, Offset);
            };
            Plane(Packed.Positions, &FQuantizedStreams::Positions, Layout.Positions);
            Plane(Packed.Normals, &FQuantizedStreams::Normals, Layout.Normals);
            Plane(Packed.UVs, &FQuantizedStreams::UVs, Layout.UVs);
            if (!Packed.Channels.empty()) Plane(Packed.Channels, &FQuantizedStreams::Channels, Layout.Channels());
            if (WithTangents) Plane(Packed.Tangents, &FQuantizedStreams::Tangents, Layout.Tangents);
        };
        const auto Same = [&](const auto& A, const auto& B)
        {
            const auto L = Bytes(A), R = Bytes(B);
            return L.size() == R.size() && (L.empty() || L.data() == R.data()
                || !std::memcmp(L.data(), R.data(), L.size()));
        };
        if (VertexCount)
        {
            if (Mesh.QuantizationBounds.size() > S.QuantizationBounds.size()
                || !Same(Mesh.QuantizationBounds, std::span(S.QuantizationBounds).first(Mesh.QuantizationBounds.size())))
                return false;
            if (!Reuse) Writes.push_back({Vertices.Handle, Bytes(std::span(&Layout, 1))});
            // A paint-only edit updates just the affected channel blocks.
            // Reuse of position, basis and texture-coordinate blocks is independent.
            Diff(Vertices, Bytes(Mesh.Channels),
                Reuse ? Bytes(PriorMesh.Channels) : std::span<const std::byte>{}, Layout.Channels() * Word);
            // A channel-bearing page pool follows the base mesh. Initialize
            // the uncovered suffix of its base prefix, including any rows
            // previously painted on a slot reused after changing scenes.
            if (StreamChannels && (!Reuse || PriorMesh.Channels.size() > Mesh.Channels.size()
                || PriorMesh.Vertices.size() != Mesh.Vertices.size()))
            {
                static constexpr std::array<FPackedVertexChannels, 4096> Empty{};
                for (auto I = Mesh.Channels.size(); I < Mesh.Vertices.size(); I += Empty.size())
                {
                    const auto Count = std::min(Empty.size(), Mesh.Vertices.size() - I);
                    const auto Offset = Word * std::uint64_t{Layout.Channels()} + I * sizeof(FPackedVertexChannels);
                    Writes.push_back({Vertices.Handle, Bytes(std::span(Empty).first(Count)), Offset});
                }
            }
            Diff(Vertices, Bytes(S.QuantizationBounds),
                Reuse ? Bytes(Old.QuantizationBounds) : std::span<const std::byte>{}, Layout.Bounds * Word);
            if (Mesh.VertexDomains.size() != Mesh.Vertices.size()) return false;
            // Independent immutable blocks keep a single dynamic edit from
            // re-encoding unrelated meshes. A domain change invalidates all
            // codes. Diff the separate planes even when a block was recoded.
            constexpr std::size_t BlockSize = 4096;
            const bool SameBounds = Reuse && Same(Mesh.QuantizationBounds, PriorMesh.QuantizationBounds);
            Prefix.reserve((Mesh.Vertices.size() + BlockSize - 1) / BlockSize);
            for (std::size_t At = 0; At < Mesh.Vertices.size(); At += BlockSize)
            {
                const auto Count = std::min(BlockSize, Mesh.Vertices.size() - At);
                const auto Raw = std::span(Mesh.Vertices).subspan(At, Count);
                const auto Domains = std::span(Mesh.VertexDomains).subspan(At, Count);
                const auto Block = At / BlockSize;
                const auto* Prior = Reuse && Block < Previous->Prefix.size() ? Previous->Prefix[Block].get() : nullptr;
                if (Prior && SameBounds && Count == Prior->Positions.size()
                    && Same(Domains, std::span(PriorMesh.VertexDomains).subspan(At, Count))
                    && Same(Raw, std::span(PriorMesh.Vertices).subspan(At, Count)))
                {
                    Prefix.push_back(Previous->Prefix[Block]);
                    continue;
                }
                auto Packed = std::make_shared<FQuantizedStreams>();
                if (!Packed->Encode(Raw, Domains, Mesh.QuantizationBounds, WithTangents)) return false;
                Stats.EncodedVertices += Count;
                Upload(*Packed, static_cast<std::uint32_t>(At), Prior);
                Prefix.push_back(std::move(Packed));
            }
        }
        Diff(Indices, Bytes(Mesh.Indices), Bytes(PriorMesh.Indices));
        if (Streaming)
        {
            // Compare to the cut this slot actually contains, not the last
            // published cut. An evicted/reinstalled page may reuse an address.
            const auto Prior = Previous && Previous->Nano
                ? std::span(Previous->Nano->Windows) : std::span<const FVirtualWindow>{};
            std::size_t Cursor = 0;
            std::size_t NextVertex = Mesh.Vertices.size();
            for (const auto& Window : Nano->Windows)
            {
                if (!Window.Geometry || Window.VertexBase < NextVertex || Window.VertexBase >= VertexCount
                    || Window.IndexBase < Mesh.Indices.size() || Window.IndexBase >= IndexCount) return false;
                const auto& Chunk = *Window.Geometry;
                if (Chunk.Domain >= S.QuantizationBounds.size() || Chunk.Packed.Positions.empty()
                    || Chunk.Packed.Channels.size() != (StreamChannels ? Chunk.Packed.Positions.size() : 0)
                    || Chunk.Packed.Positions.size() > VertexCount - Window.VertexBase
                    || Chunk.Indices.size() > IndexCount - Window.IndexBase) return false;
                NextVertex = Window.VertexBase + Chunk.Packed.Positions.size();
                while (Cursor < Prior.size() && Prior[Cursor].VertexBase < Window.VertexBase) ++Cursor;
                const bool Matched = Cursor < Prior.size() && Prior[Cursor].VertexBase == Window.VertexBase
                    && Prior[Cursor].Geometry == Window.Geometry;
                const bool WriteVertices = !Reuse || !Matched;
                const bool WriteIndices = !Published || Indices.Owned || !Matched || Prior[Cursor].IndexBase != Window.IndexBase;
                if (WriteVertices) Upload(Chunk.Packed, Window.VertexBase, nullptr);
                if (WriteIndices)
                    Writes.push_back({Indices.Handle, Bytes(Chunk.Indices), Window.IndexBase * sizeof(std::uint32_t)});
                if (WriteVertices || WriteIndices) ++Stats.GeometryUploadWindows;
            }
        }
        if ((Instances && !Add(&FResident::Objects, "GPUDriven.Objects", U::Storage, S.Objects, Old.Objects))
            || !Add(&FResident::SkinVertices, "GPUDriven.SkinVertices", U::Vertex,
                    Mesh.SkinVertices, PriorMesh.SkinVertices)
            || !Add(&FResident::SkinChannels, "GPUDriven.SkinChannels", U::Storage,
                    Mesh.SkinChannels, PriorMesh.SkinChannels)
            || !Add(&FResident::Candidates, "GPUDriven.Candidates", U::Storage, S.Candidates, Old.Candidates)
            || (!UnsortedRuns.empty() && !Add(&FResident::TransparentIDs, "Translucency.CandidateIDs", U::Storage,
                    Transparent, Previous ? Previous->Transparent : Transparent))
            || !Add(&FResident::Windows, "GPUDriven.Windows", U::Storage, Ranges, Previous ? Previous->Ranges : Ranges))
            return false;
        if (Tree)
        {
            const auto& Prior = Previous && Previous->Tree ? *Previous->Tree : *Tree;
            if (!Add(&FResident::Nodes, "GPUDriven.Nodes", U::Storage, Tree->Nodes, Prior.Nodes)
                || !Add(&FResident::Roots, "GPUDriven.Roots", U::Storage, Tree->Roots, Prior.Roots)) return false;
        }
        if (Nano)
        {
            const auto& Prior = Previous && Previous->Nano ? *Previous->Nano : *Nano;
            if (!Add(&FResident::NanoInstances, "Nano.Instances", U::Storage, Nano->Instances, Prior.Instances)
                || !Add(&FResident::NanoNodes, "Nano.Nodes", U::Storage, Nano->Nodes, Prior.Nodes)
                || !Add(&FResident::NanoClusters, "Nano.Clusters", U::Storage, Nano->Clusters, Prior.Clusters)
                || !Add(&FResident::NanoMask, "Nano.InitialMask", U::Storage, Nano->InitialMask, Prior.InitialMask))
                return false;
        }
        // Row indices and blend tags are constant for this attachment.
        auto MaterialRows = Programs.Slots();
        const auto Remap = Programs.SilhouetteRemap();
        if (!Allocate(&FResident::Rows, "GPUDriven.MaterialRows", U::Storage,
                Bytes(MaterialRows).size()+Remap.size_bytes())) return false;
        if (Rows.Owned)
        {
            if (std::ranges::any_of(MaterialRows, [](auto Row) { return Row >= (1u << 30); })) return false;
            if (std::ranges::any_of(Surfaces, [](const auto& Item) { return Item.Blend != ESurfaceBlend::Opaque; }))
            {
                TaggedRows.assign(MaterialRows.begin(), MaterialRows.end());
                for (std::size_t I = 0; I < TaggedRows.size(); ++I)
                    TaggedRows[I] |= static_cast<std::uint32_t>(Surfaces[I].Blend) << 30;
                MaterialRows = TaggedRows;
            }
            Writes.push_back({Rows.Handle, Bytes(MaterialRows)});
            if (!Remap.empty()) Writes.push_back({Rows.Handle, std::as_bytes(Remap), MaterialRows.size_bytes()});
        }
        for (const auto& Write : Writes)
        {
            Stats.ResidentUploadBytes += Write.Data.size();
            if (Write.Buffer == Vertices.Handle)
            {
                if (!Write.Offset || Write.Offset >= Layout.Bounds * Word)
                    Stats.VertexDecodeUploadBytes += Write.Data.size();
                else
                {
                    Stats.VertexUploadBytes += Write.Data.size();
                    if (WithTangents && Write.Offset >= Layout.Tangents * Word)
                        Stats.TangentUploadBytes += Write.Data.size();
                }
            }
            if (Write.Buffer == SkinVertices.Handle || Write.Buffer == SkinChannels.Handle)
                Stats.VertexUploadBytes += Write.Data.size();
            if (Write.Buffer == Indices.Handle) Stats.IndexUploadBytes += Write.Data.size();
        }
        return Transfer.Prepare(RHI,Buffers(),Writes);
    }
};

struct FInputs
{
    FRDGBufferHandle Globals, Table, Objects, Vertices, SkinVertices, SkinChannels, Indices;
    std::vector<FRDGTextureHandle> Textures;
};

// Borrowed during OnRecord only. The resident is held by the slot or the
// admission callback. No pointer here is captured by a command recorder.
struct FTransparentInputs
{
    FRDGBufferHandle Candidates, Rows;
};
struct FTransparentViews
{
    static constexpr bool bDeclarationOnly = true;
    const FResident* Pool{};
    const FPrograms* Programs{};
    FTransparentInputs Inputs;
    const FInputs* Resources{};
    bool Recorded = false;
};

bool ValidView(const FView& View)
{
    const auto Finite = [](float V) { return std::isfinite(V); };
    if (!std::isfinite(View.LodScale) || View.LodScale <= 0) return false;
    if (!View.Scene || !View.Scene->Snapshot || !std::ranges::all_of(View.ViewProjection, Finite)
        || !Finite(View.MaterialTime) || !Finite(View.PreviousMaterialTime)
        || !std::ranges::all_of(View.Sun, Finite) || View.Sun[3] < 0 || View.Sun[3] > 1) return false;
    if (View.Scene->bRequiresVirtualCut != (View.VirtualGeometry != nullptr)) return false;
    const auto& L = View.Sun;
    return L[3] == 0 || std::abs(L[0]*L[0] + L[1]*L[1] + L[2]*L[2] - 1) < .001f;
}

struct FHeightBinding
{
    const FHeightTexture* Source;
    FRDGTextureHandle Image{};
};
using FHeightTable = std::unordered_map<FAssetGuid, FHeightBinding, FAssetGuidHasher>;

FRDGTextureHandle FindHeight(FRDGGraphView& Graph, FHeightTable& Heights, const FBatch& Batch)
{
    const auto It = Heights.find(Batch.Heightmap);
    if (It == Heights.end()) return {};
    auto& Entry = It->second;
    const auto& Source = *Entry.Source;
    const auto& Desc = Source.Desc;
    if (!Source.Texture.IsValid() || Desc.Width != Batch.Width || Desc.Height != Batch.Height) return {};
    if (Entry.Image.IsValid()) return Entry.Image;
    if (!Desc.HasValidUsage() || !HasFlag(Desc.Usage, T::Sampled) || IsDepthFormat(Desc.Format)
        || IsIntegerColorFormat(Desc.Format)
        || Desc.Dimension != ERHITextureDimension::Texture2D || Desc.Depth != 1 || Desc.ArrayLayers != 1
        || !Desc.MipLevels || Desc.SampleCount != ERHISampleCount::Count1 || Desc.Format == ERHIFormat::Unknown)
        return {};
    Entry.Image = Graph.ImportExternalTexture("GPUDriven.Height", Source.Texture, Desc);
    return Entry.Image;
}

// The draw groups can share a single rendering scope. Declare the targets,
// indirect buffers and sampled surfaces once, even for many deformed objects.
struct FDraw
{
    FRHIPipelineHandle Pipeline;
    std::uint32_t UniformSlot, TableSlot, VisibleSlot, MotionSlot;
    std::uint32_t First, Count, BatchIndex;
    std::variant<TRDGPassInputs<FQuantizedVertexParameters>, TRDGPassInputs<FSkinSurfaceVertexParameters>,
                 TRDGPassInputs<FSkinDepthParameters>,
                 TRDGPassInputs<FQuantizedSplineParameters>, TRDGPassInputs<FLandscapeVertexParameters>> Geometry;
};

bool DrawDirect(const FRenderFrameContext& Context, const FView& View, const FPrograms& Programs,
                const FInputs& Resources, const FOutput& Output, const FRDGRenderTargetBindingSlots& Targets,
                const FResident& Pool, std::uint32_t BlendMask,
                std::span<const Private::FTransparentRun> Runs = {}, FRDGBufferHandle Motion = {})
{
    auto& Graph = Context.Builder;
    const auto& Scene = *View.Scene;
    const bool Translucent = BlendMask == TranslucentMask;
    const auto Depth = View.DepthOnly ? *View.DepthOnly : FDepthTarget{};
    const auto Name = View.DepthOnly ? (BlendMask == MaskedMask ? "GPUDriven.DepthMasked" : "GPUDriven.Depth")
        : Translucent ? Programs.Transparency()->Shader->GetName()
        : BlendMask == MaskedMask ? "GPUDriven.Masked" : "GPUDriven.Opaque";
    auto Sun = View.Sun;
    if (!Translucent && View.Lighting) Sun = {0, 0, 0, -1};
    return Graph.AddPass(Name, Targets,
        [&](IRDGPassBuilder& Pass, const FRHIRenderTargetLayout& Target) -> FRDGExecuteFn
    {
        if (Motion.IsValid() && !Pass.ReadBuffer(Motion, B::UniformRead)) return {};
        if (!Pass.ReadBuffer(Resources.Globals, B::UniformRead) || !Pass.ReadBuffer(Resources.Table)
            || !Pass.ReadBuffer(Output.Visible) || !Pass.ReadBuffer(Output.Commands, B::IndirectRead)
            || (!Translucent && !Pass.ReadBuffer(Output.Counts, B::IndirectRead))) return {};
        if (!View.DepthOnly)
        {
            for (const auto Image : Resources.Textures)
                if (!Pass.ReadTexture(Image)) return {};
        }
        else if (BlendMask == MaskedMask)
        {
            for (const auto Index : Pool.MaskImages)
                if (!Pass.ReadTexture(Resources.Textures[Index])) return {};
        }

        FHeightTable Heights;
        for (const auto& Source : View.Heights)
            if (!Source.Heightmap.IsValid() || !Heights.emplace(Source.Heightmap, FHeightBinding{&Source}).second)
                return {};
        std::array<FRHIPipelineHandle, 8> Pipelines{};
        std::vector<FDraw> Draws;
        const auto RunCount = Translucent ? Runs.size() : Scene.Batches.size();
        Draws.reserve(RunCount);
        for (std::uint32_t I = 0; I < RunCount; ++I)
        {
            const auto BatchIndex = Translucent ? Runs[I].Batch : I;
            const auto& Batch = Scene.Batches[BatchIndex];
            if (!(Pool.BatchBlends[BatchIndex] & BlendMask)) continue;
            if (BlendMask == OpaqueMask && View.Visibility && Batch.Geometry == EGeometry::Rigid) continue;
            const auto Path = !View.DepthOnly ? EDepthPath::Position
                : BlendMask == MaskedMask ? EDepthPath::Masked
                : (Pool.DisplacedLayers[BatchIndex] & View.VisibilityMask) ? EDepthPath::Displaced : EDepthPath::Position;
            const bool Clip = Path != EDepthPath::Position;
            auto& PSO = Pipelines[static_cast<std::size_t>(Batch.Geometry) + (Clip ? 4u : 0u)];
            if (!PSO.IsValid()) PSO = Programs.Pipeline(Batch.Geometry, Target,
                Depth.ReverseZ ? ERHICompareOp::Greater : ERHICompareOp::Less, Path, Translucent);
            if (!PSO.IsValid()) return {};
            const auto& Binding = Programs.Bindings(Batch.Geometry, View.DepthOnly != nullptr, Clip, Translucent);
            const auto Fields = Binding.GetParameterBindings();
            if (Fields.size() != (Motion.IsValid() ? 5u : 4u)) return {};
            const auto Emit = [&](const auto& Factory, auto Values)
            {
                auto Inputs = Binding.PrepareGeometry(Graph, Pass, Factory, Values);
                if (!Inputs) return false;
                Draws.push_back({PSO, Binding.MaterialGlobalsUboSlot, Binding.MaterialParamSsboSlot,
                    Fields[3].Slot, Motion.IsValid() ? Fields[4].Slot : 0u,
                    Translucent ? Runs[I].First : Batch.First,
                    Translucent ? Runs[I].Count : Batch.Count, BatchIndex, std::move(*Inputs)});
                return true;
            };
            const auto EmitGeometry = [&](auto Full, auto Position, auto Cutout, const auto& Values)
            {
                if (!View.DepthOnly) return Emit(Full, Values);
                return Clip ? Emit(Cutout, Values) : Emit(Position, Values);
            };
            switch (Batch.Geometry)
            {
            case EGeometry::Rigid:
            {
                FQuantizedVertexParameters P{Resources.Vertices, Resources.Indices, Resources.Objects};
                if (!EmitGeometry(TQuantizedVertexFactory<>{}, TQuantizedVertexFactory<DepthFetch<false>>{},
                                  TQuantizedVertexFactory<DepthFetch<true>>{}, P)) return {};
                break;
            }
            case EGeometry::Skin:
            {
                const auto Palette = [&](const auto& Matrices)
                {
                    const auto Bytes = std::as_bytes(std::span(Matrices));
                    return Graph.CreateTransientBuffer({Bytes.size(), U::Storage, ERHIMemoryUsage::CpuToGpu,
                        "GPUDriven.Palette"}, Bytes);
                };
                auto Data = Scene.Objects[Batch.ObjectIndex];
                Data.Padding[0] = static_cast<std::uint32_t>(Pool.Geometry().SkinChannels.size());
                const auto Object = Uniform(Graph, Data);
                const auto Bones = Palette(Batch.Bones);
                if (View.DepthOnly)
                {
                    FSkinDepthParameters P{Resources.SkinVertices, Resources.Indices, Object, Bones};
                    if (!(Clip ? Emit(TSkinDepthFactory<true>{}, P) : Emit(TSkinDepthFactory<false>{}, P))) return {};
                }
                else
                {
                    // With a zero-length prefix the shader never indexes the
                    // mandatory storage binding. Reuse a read-only binding
                    // instead of allocating or uploading a dummy attribute.
                    const auto Channels = Data.Padding[0] ? Resources.SkinChannels : Bones;
                    if (!Emit(FSkinSurfaceVertexFactory{}, FSkinSurfaceVertexParameters{
                        {Resources.SkinVertices, Resources.Indices, Object, Bones, Palette(Batch.PreviousBones)},
                        Channels})) return {};
                }
                break;
            }
            case EGeometry::Spline:
            {
                FQuantizedSplineParameters P{Resources.Vertices, Resources.Indices,
                    Uniform(Graph, Scene.Objects[Batch.ObjectIndex]), Uniform(Graph, Batch.Spline)};
                if (!EmitGeometry(TQuantizedSplineFactory<>{}, TQuantizedSplineFactory<DepthFetch<false>>{},
                                  TQuantizedSplineFactory<DepthFetch<true>>{}, P)) return {};
                break;
            }
            case EGeometry::Landscape:
            {
                FLandscapeVertexParameters P{Resources.Indices, FindHeight(Graph, Heights, Batch), Uniform(Graph, Batch.Tile)};
                if (!EmitGeometry(FLandscapeVertexFactory{}, TLandscapeDepthFactory<false>{},
                                  TLandscapeDepthFactory<true>{}, P)) return {};
                break;
            }
            }
        }
        return [Draws = std::move(Draws), Depth, Globals = Resources.Globals, Table = Resources.Table,
                Indirect = Output.Commands, CountBuffer = Output.Counts, Visible = Output.Visible, Translucent, Motion,
                Push = FPassParameters{View.ViewProjection, Sun, {View.MaterialTime,View.PreviousMaterialTime}}](const FRDGPassContext& Ctx)
        {
            auto& Cmd = Ctx.CommandList;
            const auto Commands = Ctx.GetRHIBuffer(Indirect, B::IndirectRead);
            const auto Counts = Translucent ? FRHIBufferHandle{} : Ctx.GetRHIBuffer(CountBuffer, B::IndirectRead);
            if (Depth.Width)
            {
                Cmd.SetViewport(float(Depth.X), float(Depth.Y), float(Depth.Width), float(Depth.Height));
                Cmd.SetScissor(static_cast<int>(Depth.X), static_cast<int>(Depth.Y), Depth.Width, Depth.Height);
            }
            FRHIPipelineHandle Bound{};
            for (const auto& Draw : Draws)
            {
                if (Draw.Pipeline != Bound)
                {
                    Bound = Draw.Pipeline;
                    Cmd.BindPipeline(Bound);
                    Cmd.BindUniformBuffer(Draw.UniformSlot, Ctx.GetRHIBuffer(Globals, B::UniformRead));
                    Cmd.BindStorageBuffer(Draw.TableSlot, Ctx.GetRHIBuffer(Table, B::ShaderRead));
                    Cmd.BindStorageBuffer(Draw.VisibleSlot, Ctx.GetRHIBuffer(Visible, B::ShaderRead));
                    if (Motion.IsValid()) Cmd.BindUniformBuffer(Draw.MotionSlot, Ctx.GetRHIBuffer(Motion, B::UniformRead));
                    Cmd.PushConstants(0, std::as_bytes(std::span(&Push, 1)));
                }
                std::visit([&](const auto& Inputs) { Inputs.Bind(Ctx); }, Draw.Geometry);
                const auto Offset = std::uint64_t{Draw.First} * CommandStride;
                if (Translucent) Cmd.DrawIndexedIndirect(Commands, Offset, Draw.Count);
                else Cmd.DrawIndexedIndirectCount(Commands, Offset,
                    Counts, sizeof(std::uint32_t) * Draw.BatchIndex, Draw.Count);
            }
        };
    });
}

bool RecordTranslucency(const FRenderFrameContext& Context, Translucency::IComposite& Composite,
                        Translucency::FOutput& Stats)
{
    auto* Shared = Context.Blackboard ? Context.Blackboard->Find<FTransparentViews>() : nullptr;
    const auto* Selection = Context.Blackboard ? Context.Blackboard->Find<FSelectedViews>() : nullptr;
    if (!Shared || Shared->Recorded || !Selection || !Selection->Backend) return false;
    Shared->Recorded = true;
    if (!Shared->Pool) return true;
    const auto Record = [&](const FView& View, FOutput& Geometry, const FRenderViewResources& Images,
                            std::size_t)
    {
        if (!Shared->Resources || !Images.SceneColor.Texture.IsValid()
            || Images.DisplayColor.Texture.IsValid() || Images.OutputColor.Texture.IsValid()
            || !Images.SceneDepth.ReverseZ || View.Scene != Shared->Pool->Scene) return false;
        const auto Color = Images.SceneColor.Texture;
        const auto Desc = Context.Builder.GetTextureDesc(Color);
        if (!Desc || !IsSampledViewColor(*Desc, Context.TargetExtent, Images.SceneColor.Alpha)
            || Desc->Format != ERHIFormat::R16G16B16A16_SFloat || !HasFlag(Desc->Usage, T::ColorAttachment)
            || Images.SceneColor.Alpha != ERenderAlpha::Opaque || Color == Images.GBuffer.BaseColorMetallic
            || Color == Images.GBuffer.NormalRoughness || Color == Images.GBuffer.SurfaceData) return false;
        const auto& Pool = *Shared->Pool;
        if ((Pool.TransparentMask & View.VisibilityMask) == 0u) return true;
        const auto& Source = Shared->Inputs;
        auto& Graph = Context.Builder;
        std::vector<Private::FTransparentRun> SortedRuns;
        std::span<const Private::FTransparentRun> Runs = Pool.UnsortedRuns;
        auto Count = static_cast<std::uint32_t>(Pool.Transparent.size());
        FRDGBufferHandle Indices;
        if (Shared->Programs->Transparency()->Sorted)
        {
            std::vector<std::uint32_t> Order;
            if (!Private::OrderTranslucency(View, Pool.Transparent, Order, SortedRuns) || Order.empty()) return false;
            Runs = SortedRuns;
            Count = static_cast<std::uint32_t>(Order.size());
            Stats.Sorted += Count;
            const auto Bytes = std::as_bytes(std::span(Order));
            Indices = Graph.CreateTransientBuffer({Bytes.size(), U::Storage, ERHIMemoryUsage::CpuToGpu,
                "Translucency.Order"}, Bytes);
        }
        else Indices = Pool.TransparentIDs.Import(Graph);
        if (!Indices.IsValid() || Runs.empty()) return false;
        FOutput Work{};
        if (!Selection->Backend->Compact(Context, View, Source.Candidates, Source.Rows,
                Indices, Count, Geometry, Work)) return false;
        FRDGRenderTargetBindingSlots Targets{};
        if (!Composite.Begin(Context, Images.SceneColor, Targets)) return false;
        Targets.DepthStencil = {Images.SceneDepth.Texture, ERHILoadOp::Load, ERHIStoreOp::Store};
        Targets.DepthStencil.ReadOnly = true;
        if (!DrawDirect(Context, View, *Shared->Programs, *Shared->Resources, Work, Targets, Pool, TranslucentMask, Runs)
            || !Composite.Finish(Context, Images.SceneColor, Targets)) return false;
        Stats.Candidates += Count;
        Stats.DrawRuns += Runs.size();
        ++Stats.Composites;
        return true;
    };
    return Private::VisitColorViews(Context, Record);
}

bool PublishTranslucency(const FRenderFrameContext& Context, const FPrograms& Programs)
{
    const auto* Selected = Programs.Transparency();
    if (!Selected) return true;
    if (Context.Blackboard->Contains<Translucency::FRequest>()) return false;
    Context.Blackboard->RequireResult<Translucency::FOutput>();
    Context.Blackboard->Emplace<Translucency::FRequest>(Translucency::FRequest{
        Context.Builder.GetGraphId(), Selected, &RecordTranslucency});
    return true;
}
} // namespace

namespace
{
bool Rasterize(const FRenderFrameContext&, const FVisibilityPasses*, const FSelectionInput&,
               const FSelection&, std::size_t, FOutput&, bool);

struct FRasterInputs
{
    static constexpr bool bDeclarationOnly = true;
    const FResident* Pool{};
    const FPrograms* Programs{};
    FInputs Resources;
    FRDGBufferHandle SelectionRows{};
    std::vector<FRDGRenderTargetBindingSlots> Targets;
    std::vector<FRDGBufferHandle> Motion;
};
} // namespace

struct FGeometryBackend::FState
{
    std::vector<FSurface> Surfaces;
    FRenderRequirements ConfigRequirements{};
    const Translucency::FPass* TranslucentPass{};
    bool bResolve{}, bVelocity{};
    std::string AttachError;
    FPrograms Programs;
    IRHIResources* Device = nullptr;
    std::vector<std::shared_ptr<FResident>> Slots;
    Private::FGeometryPins Pins;
    std::uint64_t Declared = 0;
    bool Released = true;

    std::shared_ptr<FResident> Prepare(const FRenderFrameContext& Context, const FView& View,
                                       FSceneUploadStats& Stats)
    {
        auto& Graph = Context.Builder;
        const auto Index = Graph.GetSlot();
        if (Index >= Slots.size()) return {};
        const auto Nano = View.VirtualGeometry && View.VirtualGeometry->Packet
            ? View.VirtualGeometry->Packet->Records : nullptr;
        if ((View.VirtualGeometry && (!Nano || Nano->Scene != View.Scene))
            || (View.Hierarchy && View.Hierarchy->Scene != View.Scene)) return {};
        const auto Matches = [&](const auto& Entry)
        {
            return Entry && Entry->Scene == View.Scene && Entry->Tree == View.Hierarchy && Entry->Nano == Nano;
        };
        if (Matches(Slots[Index]))
        {
            if (!Slots[Index]->AdmitResidency(View.Residency, Stats)) return {};
            return Slots[Index];
        }

        std::shared_ptr<FResident> Resources;
        std::vector<FRHIHostBufferWrite> Writes;
        FResident* Previous = nullptr;
        // Mutable streaming cuts use a separate high-water allocation per
        // flight slot. Sharing those would force a full copy at every change.
        if (!Nano || !Nano->BaseScene)
            for (const auto& Entry : Slots)
                if (Matches(Entry)) { Resources = Entry; break; }
        if (!Resources)
        {
            Resources = std::make_shared<FResident>();
            Resources->Scene = View.Scene;
            Resources->Tree = View.Hierarchy;
            Resources->Nano = Nano;
            // Only the driver reads or writes Slots. A shared entry is immutable.
            if (Slots[Index].use_count() == 1) Previous = Slots[Index].get();
            if (!Resources->Plan(*Device, Context.Caps->Raw, Programs, Surfaces, Previous, View.Residency, Writes, Stats)) return {};
        }
        if (!Resources->AdmitResidency(View.Residency, Stats)) return {};
        // Plan only borrows old handles. Abandoning the graph before admission
        // keeps the old packet intact. A partial write invalidates the cache.
        // Resources and the attachment own all source bytes until this returns.
        if (!Graph.OnSlotReady([this, Index, Resources, Previous, Writes = std::move(Writes)]
            {
                return FResident::Admit(Slots[Index], Resources, Previous, Writes);
            })) return {};
        return Resources;
    }

    bool Record(const FRenderFrameContext& Context, const FView& View)
    {
        auto& Graph = Context.Builder;
        const auto& S = *View.Scene;
        const auto& Params = Context.Parameters;
        if (!Params.Revision || !Params.Buffer.IsValid() || !Context.Blackboard
            || Context.Blackboard->Contains<FOutput>() || Context.Blackboard->Contains<FRenderViews>()) return false;
        const auto Published = Gameplay::FRenderSceneGraphics::FindScene(Context);
        if (Published ? Published != S.Snapshot : !Gameplay::FRenderSceneGraphics::Publish(Context, S.Snapshot))
            return false;

        const auto* Captures = Context.Blackboard->Find<FCaptures>();
        if (Captures && Context.Blackboard->Contains<FCaptureOutputs>()) return false;
        const auto SharesWrites = [](const FView& A, const FView& BView)
        {
            const auto* X = A.Occlusion;
            const auto* Y = BView.Occlusion;
            if (X && Y && (X->Current == Y->Current || X->Current == Y->Previous
                || Y->Current == X->Previous)) return true;
            return A.VirtualGeometry && BView.VirtualGeometry
                && A.VirtualGeometry->FeedbackDestination.IsValid()
                && A.VirtualGeometry->FeedbackDestination == BView.VirtualGeometry->FeedbackDestination;
        };
        if (Captures)
        {
            // Depth captures precede the main view. A second clear discards
            // already produced tiles. Opposite Z conventions cannot share an atlas.
            const auto Conflicts = [](const FDepthTarget* First, const FDepthTarget* Next)
            {
                return First && Next && First->Texture == Next->Texture
                    && (Next->Clear || First->ReverseZ != Next->ReverseZ);
            };
            for (std::size_t I = 0; I < Captures->Views.size(); ++I)
            {
                const auto& Capture = Captures->Views[I];
                if (Conflicts(Capture.DepthOnly, View.DepthOnly) || !ValidView(Capture) || Capture.Scene != View.Scene || SharesWrites(Capture, View)
                    || std::bit_cast<std::uint32_t>(Capture.MaterialTime) != std::bit_cast<std::uint32_t>(View.MaterialTime)
                    || (Capture.Hierarchy && Capture.Hierarchy != View.Hierarchy)
                    || (Capture.VirtualGeometry && Capture.VirtualGeometry->Packet != View.VirtualGeometry->Packet))
                    return false;
                for (const auto& Prior : Captures->Views.first(I))
                    if (SharesWrites(Prior, Capture) || Conflicts(Prior.DepthOnly, Capture.DepthOnly)) return false;
            }
        }
        // Admission and host writes happen exactly once per slot, even if
        // multiple independent cameras reference this packet in the graph.
        FOutput Main{};
        std::shared_ptr<FResident> Pool;
        if (!S.Batches.empty())
        {
            auto& Stats = Main.Uploads;
            Pool = Prepare(Context, View, Stats);
            if (!Pool || !Pool->Transfer.Record(Graph,Pins,"GPUDriven.UploadGeometry",
                    Stats.DeviceCopyBytes,Stats.DeviceCopyRanges)) return false;
        }
        else
        {
            const auto Index = Graph.GetSlot();
            if (!S.Candidates.empty() || Index >= Slots.size() || !Pins.Hold(Graph,{})) return false;
            if (Slots[Index] && !Graph.OnSlotReady([this, Index]
                {
                    Slots[Index].reset();
                    return true;
                })) return false;
        }
        auto& Board = *Context.Blackboard;
        if (Board.Contains<FRasterSource>() || Board.Contains<FSelectionInputs>() || Board.Contains<FRasterInputs>()
            || Board.Contains<FTransparentViews>()) return false;
        Board.RequireResult<FResolvedViews>();
        auto& Views = Board.Emplace<FRenderViews>();
        auto& Requests = Board.Emplace<FSelectionInputs>();
        Board.Emplace<FRasterSource>(FRasterSource{Graph.GetGraphId(), &Rasterize});
        auto& Raster = Board.Emplace<FRasterInputs>();
        auto& Transparent = Board.Emplace<FTransparentViews>();
        if (!PublishTranslucency(Context, Programs)) return false;
        const auto Count = Captures ? Captures->Views.size() : 0u;
        Views.Captures.resize(Count);
        Requests.Views.resize(Count + 1);
        Requests.EnableResolve = bResolve;
        Raster.Targets.resize(Count + 1);
        if (bVelocity) Raster.Motion.resize(Count + 1);
        Raster.Pool = Pool.get();
        Raster.Programs = &Programs;
        if (Pool)
        {
            Requests.Blends = Pool->Blends;
            Requests.Candidates = Pool->Candidates.Import(Graph);
            Requests.Windows = Pool->Windows.Import(Graph);
            Requests.Rows = Pool->Rows.Import(Graph);
            Raster.SelectionRows = Requests.Rows;
            Requests.Nodes = Pool->Nodes.Import(Graph);
            Requests.Roots = Pool->Roots.Import(Graph);
            Requests.Instances = Pool->NanoInstances.Import(Graph);
            Requests.NanoNodes = Pool->NanoNodes.Import(Graph);
            Requests.Clusters = Pool->NanoClusters.Import(Graph);
            Requests.Ownership = Pool->NanoMask.Import(Graph);
            // Every view shares the same frozen scene, uniforms and material table.
            auto& Resources = Raster.Resources;
            Resources.Globals = Uniform(Graph, Params.Constants);
            Resources.Table = Graph.ImportExternalBuffer("GPUDriven.Parameters", Params.Buffer, Params.BufferDesc);
            Resources.Objects = Pool->Objects.Import(Graph);
            Resources.Vertices = Pool->Vertices.Import(Graph);
            Resources.SkinVertices = Pool->SkinVertices.Import(Graph, B::VertexInput);
            Resources.SkinChannels = Pool->SkinChannels.Import(Graph);
            Resources.Indices = Pool->Indices.Import(Graph, B::IndexInput);
            Resources.Textures.reserve(Pool->Images.size());
            for (const auto& Image : Pool->Images)
                Resources.Textures.push_back(Graph.ImportExternalTexture("GPUDriven.Material", Image.Texture, Image.Desc));
            Transparent.Resources = &Resources;
            if (TranslucentPass && !Pool->Transparent.empty())
            {
                Transparent.Pool = Pool.get();
                Transparent.Programs = &Programs;
                Transparent.Inputs = {Requests.Candidates, Requests.Rows};
            }
        }

        auto& Primary = Board.Emplace<FOutput>(Main);
        if (!PrepareView(Context, View, Raster, Views.Main, Primary, Requests.Views.front(), 0)) return false;
        if (Captures)
        {
            auto& Result = Board.Emplace<FCaptureOutputs>();
            Result.Views.resize(Count);
            for (std::size_t I = 0; I < Count; ++I)
                if (!PrepareView(Context, Captures->Views[I], Raster, Views.Captures[I], Result.Views[I],
                    Requests.Views[I+1], I+1)) return false;
        }
        Declared = Graph.GetGraphId();
        return true;
    }

    static bool PrepareView(const FRenderFrameContext& Context, const FView& View, FRasterInputs& Raster,
        FRenderViewResources& Images, FOutput& Output, FSelectionInput& Input, std::size_t Index)
    {
        auto& Graph = Context.Builder;
        auto& Targets = Raster.Targets[Index];
        FRDGTextureHandle Previous;
        auto Extent = Context.TargetExtent;
        if (const auto* D = View.DepthOnly)
        {
            if (View.Lighting || View.Visibility || View.Occlusion || !D->Texture.IsValid()) return false;
            const auto Info = Graph.GetTextureDesc(D->Texture);
            if (!Info || Info->Format != ERHIFormat::D32_SFloat || !HasFlag(Info->Usage, T::DepthStencilAttachment)
                || Info->Dimension != ERHITextureDimension::Texture2D || Info->ArrayLayers != 1
                || Info->SampleCount != ERHISampleCount::Count1 || !Info->Width || !Info->Height) return false;
            if (D->X || D->Y || D->Width || D->Height)
            {
                if (!D->Width || !D->Height || D->X > INT32_MAX || D->Y > INT32_MAX
                    || D->X >= Info->Width || D->Y >= Info->Height
                    || D->Width > Info->Width - D->X || D->Height > Info->Height - D->Y) return false;
                Extent = {D->Width, D->Height};
            }
            else Extent = {Info->Width, Info->Height};
            Images.bDepthOnly = true;
            Images.SceneDepth = {D->Texture, D->ReverseZ};
            Targets.DepthStencil = {Images.SceneDepth.Texture, D->Clear ? ERHILoadOp::Clear : ERHILoadOp::Load,
                                    ERHIStoreOp::Store, D->ReverseZ ? 0.f : 1.f};
        }
        else
        {
            const auto MakeTarget = [&](std::string_view Name)
            {
                return Graph.CreateTransientTexture({Context.TargetExtent.Width, Context.TargetExtent.Height, 1,
                    ERHIFormat::R16G16B16A16_SFloat, T::ColorAttachment | T::Sampled, Name});
            };
            if (View.Lighting) Images.GBuffer.BaseColorMetallic = MakeTarget("GPUDriven.BaseMetal");
            else Images.SceneColor.Texture = Graph.CreateTransientTexture({Extent.Width, Extent.Height, 1,
                ERHIFormat::R16G16B16A16_SFloat, T::ColorAttachment | T::Sampled | T::TransferSrc, "GPUDriven.SceneColor"});
            Images.GBuffer.NormalRoughness = MakeTarget("GPUDriven.NormalRoughness");
            Images.GBuffer.SurfaceData = Graph.CreateTransientTexture({Extent.Width, Extent.Height, 1,
                ERHIFormat::R32G32_UInt, T::ColorAttachment | T::Sampled, "GPUDriven.SurfaceData"});
            if (View.Occlusion)
            {
                const auto& H = *View.Occlusion;
                if (!H.Current.IsValid() || H.Current == H.Previous) return false;
                const auto Desc = FOcclusion::Describe(Context.TargetExtent);
                Output.Pyramid = Graph.ImportExternalTexture("GPUDriven.Current", H.Current, Desc, ERHITextureState::Undefined);
                if (H.Previous.IsValid()) Previous = Graph.ImportExternalTexture("GPUDriven.Previous", H.Previous, Desc);
                if (!Output.Pyramid.IsValid() || (H.Previous.IsValid() && !Previous.IsValid())) return false;
            }
            Images.SceneDepth.Texture = Graph.CreateTransientTexture({Context.TargetExtent.Width, Context.TargetExtent.Height,
                1, Context.Caps->DepthFormat, T::DepthStencilAttachment | T::Sampled, "GPUDriven.Depth"});
            Targets[0] = {View.Lighting ? Images.GBuffer.BaseColorMetallic : Images.SceneColor.Texture, ERHILoadOp::Clear, ERHIStoreOp::Store, {0,0,0,0}};
            Targets[1] = {Images.GBuffer.NormalRoughness, ERHILoadOp::Clear, ERHIStoreOp::Store, {0,0,1,1}};
            if (!Raster.Motion.empty())
            {
                const auto Finite = [](float V) { return std::isfinite(V); };
                const auto* Temporal = Context.Blackboard->Find<FTemporalViews>();
                const FTemporalProjection* Projection = !Temporal ? nullptr : Index == 0 ? &Temporal->Main
                    : Index <= Temporal->Captures.size() ? &Temporal->Captures[Index-1] : nullptr;
                if (!Projection || Projection->GraphId != Graph.GetGraphId()
                    || Projection->RasterViewProjection != View.ViewProjection
                    || !std::ranges::all_of(Projection->StableViewProjection, Finite)
                    || !std::ranges::all_of(Projection->PreviousViewProjection, Finite)) return false;
                Raster.Motion[Index] = Uniform(Graph, std::array{Projection->StableViewProjection,
                                                                Projection->PreviousViewProjection});
                if (!Raster.Motion[Index].IsValid()) return false;
                Images.Velocity.Texture = Graph.CreateTransientTexture({Extent.Width,Extent.Height,1,
                    ERHIFormat::R16G16B16A16_SFloat, T::ColorAttachment | T::Sampled | T::TransferSrc,
                    "GPUDriven.Velocity"});
                Targets[3] = {Images.Velocity.Texture, ERHILoadOp::Clear, ERHIStoreOp::Store, {0,0,0,0}};
            }
            Targets[2] = {Images.GBuffer.SurfaceData, ERHILoadOp::Clear, ERHIStoreOp::Store, {0,0,0,0}};
            Targets.DepthStencil = {Images.SceneDepth.Texture, ERHILoadOp::Clear, ERHIStoreOp::Store, 0.f};
        }
        Input = {&View, Extent, Previous, View.Visibility && Raster.Pool && Raster.Pool->MaxRigidCorners};
        return true;
    }
};

FGeometryBackend::FGeometryBackend(std::vector<FSurface> Surfaces, FRenderRequirements Requirements,
    const Translucency::FPass* Transparency, bool Resolve, bool Velocity)
    : State(std::make_unique<FState>())
{
    State->ConfigRequirements = Requirements;
    State->TranslucentPass = Transparency;
    State->bResolve = Resolve;
    State->bVelocity = Velocity;
    State->Surfaces = std::move(Surfaces);
    auto& R = State->ConfigRequirements;
    // Slots can be sparse. The packed material slot mask excludes the invalid
    // sentinel and bounds the addition. Malformed images fail surface validation.
    for (const auto& S : State->Surfaces)
        for (const auto* Image : {&S.Albedo, &S.NormalMap, &S.ORM, &S.EmissionMap, &S.Samples[0], &S.Samples[1]})
        {
            if (!Image->Texture.IsValid() || Image->BindlessIndex > FMaterialTextureRef::KSlotMask) continue;
            R.MinBindlessTextures = std::max(R.MinBindlessTextures, Image->BindlessIndex + 1u);
            R.MinTextureDimension2D = std::max({R.MinTextureDimension2D, Image->Desc.Width, Image->Desc.Height});
        }
}

FGeometryBackend::~FGeometryBackend() = default;

FRenderRequirements FGeometryBackend::GetRequirements() const noexcept
{
    return State->ConfigRequirements;
}

EMaterialPermutationState FGeometryBackend::GetProgramState(FMaterialCompileDiagnostic* Diagnostic) const
{
    return State->Programs.GetState(Diagnostic);
}

bool FGeometryBackend::SetSurfaceData(FAssetGuid Id, FVec4 Custom0, FVec4 Custom1)
{
    return State->Programs.SetSurfaceData(Id, Custom0, Custom1);
}

std::string_view FGeometryBackend::GetAttachError() const noexcept { return State->AttachError; }

bool FGeometryBackend::WasReleased() const noexcept { return State->Released; }

bool FGeometryBackend::OnAttach(const FRenderContext& Context)
{
    auto& S = *State;
    S.AttachError = "Missing or incompatible service, device, or target";
    if (S.Device || !Context.RHI || !Context.RDG || !Context.ShaderCompiler || !Context.Caps) return false;
    S.Device = Context.RHI;
    S.Released = false;
    try
    {
        auto& Diagnostic = S.AttachError;
        Diagnostic.clear();
        S.Slots.resize(Context.RDG->GetSlotCount());
        if (!S.Slots.empty() && S.Programs.Initialize(Context, S.Surfaces, Diagnostic, S.TranslucentPass, S.bResolve, S.bVelocity))
        {
            Diagnostic.clear();
            return true;
        }
        if (Diagnostic.empty()) Diagnostic = "Invalid GPUDriven program, material, or resource declaration";
    }
    catch (...)
    {
        OnDetach(Context);
        throw;
    }
    OnDetach(Context);
    return false;
}

void FGeometryBackend::OnRecord(const FRenderFrameContext& Context)
{
    State->Declared = 0;
    const auto* View = Context.Blackboard ? Context.Blackboard->Find<FView>() : nullptr;
    if (!Context.Caps || !State->Device || !View || !ValidView(*View) || !State->Record(Context, *View))
        Context.RequestAbort();
}

void FGeometryBackend::Observe(const FRDGExecution& Execution) noexcept
{
    auto& S = *State;
    if (!Execution || Execution.GraphId != S.Declared || Execution.Slot >= S.Slots.size()) return;
    S.Declared = 0;
    if (auto& Packet = S.Slots[Execution.Slot]) Packet->Transfer.Observe(Execution);
}

void FGeometryBackend::OnDetach(const FRenderContext& Context) noexcept
{
    auto& S = *State;
    S.Declared = 0;
    S.Slots.clear();
    S.Pins = {};
    S.Released = S.Programs.Release(Context);
    S.Device = nullptr;
}

void FGeometryBackend::OnDeviceFault() noexcept
{
    auto& S = *State;
    for (const auto& Resident : S.Slots)
        if (Resident)
        {
            Resident->Device = nullptr;
            Resident->Transfer.OnDeviceFault();
        }
    S.Pins.OnDeviceFault();
    S.Declared = 0;
    S.Slots.clear();
    S.Programs.OnDeviceFault();
    S.Device = nullptr;
}
namespace
{
void LoadAttachments(FRDGRenderTargetBindingSlots& Targets)
{
    if (Targets[3].Texture.IsValid()) Targets[3].Load = ERHILoadOp::Load;
    Targets[0].Load = Targets[1].Load = Targets[2].Load = Targets.DepthStencil.Load = ERHILoadOp::Load;
}

bool Rasterize(const FRenderFrameContext& Context, const FVisibilityPasses* Resolve,
               const FSelectionInput& Input, const FSelection& Selected, std::size_t Index, FOutput& Output, bool Late)
{
    const auto* Data = Context.Blackboard->Find<FRasterInputs>();
    if (!Data) return false;
    const auto& Raster = *Data;
    if (!Input.View || Index >= Raster.Targets.size() || !Raster.Programs) return false;
    const auto& View = *Input.View;
    auto Targets = Raster.Targets[Index];
    if (!Raster.Pool)
    {
        if (!View.Scene->Batches.empty() || Late) return false;
        return Context.Builder.AddPass("GPUDriven.Clear", Targets,
            [](IRDGPassBuilder&, const FRHIRenderTargetLayout&) -> FRDGExecuteFn
            {
                return [](const FRDGPassContext&) {};
            });
    }
    const auto Motion = Raster.Motion.empty() ? FRDGBufferHandle{} : Raster.Motion[Index];
    if (Late) LoadAttachments(Targets);
    const auto& Pool = *Raster.Pool;
    const auto& Resources = Raster.Resources;
    const auto& Programs = *Raster.Programs;
    const auto& Work = Selected.Solid;
    if (!Work.Counts.IsValid() || !Work.Commands.IsValid() || !Work.Visible.IsValid()) return false;
    FOutput Pass = Work;
    if (Input.Resolve)
    {
        if (!Resolve || !Resolve->Record(Context, View, Pass, {Programs.Service(), Programs.Instance(),
            Resources.Globals, Resources.Table, Resources.Objects, Resources.Vertices, Resources.Indices,
            Resources.Textures, Late, Pool.MaxRigidCorners, Targets, Motion,
            Programs.Visibility(), Raster.SelectionRows})) return false;
        LoadAttachments(Targets);
        if ((Pool.DeformedBlends & OpaqueMask)
            && !DrawDirect(Context, View, Programs, Resources, Pass, Targets, Pool, OpaqueMask, {}, Motion)) return false;
    }
    else
    {
        const auto Mask = View.DepthOnly ? OpaqueMask : OpaqueMask | MaskedMask;
        if (!DrawDirect(Context, View, Programs, Resources, Pass, Targets, Pool, Mask, {}, Motion)) return false;
    }
    if (Selected.Masked.Counts.IsValid())
    {
        Targets.DepthStencil.Load = ERHILoadOp::Load;
        if (!DrawDirect(Context, View, Programs, Resources, Selected.Masked, Targets, Pool, MaskedMask, {}, Motion)) return false;
    }
    if (Late)
    {
        Output.LateVisibility = Pass.Visibility;
        Output.LateCounts = Pass.Counts;
        Output.LateVisible = Pass.Visible;
        Output.LateCommands = Pass.Commands;
    }
    else
    {
        Pass.Pyramid = Output.Pyramid;
        Pass.Uploads = Output.Uploads;
        Output = Pass;
    }
    return true;
}
} // namespace

} // namespace Maho::GPUDriven
