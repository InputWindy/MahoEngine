// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <GPUDriven/GPUDrivenRenderFeature.h>
#include <GPUDriven/SceneFeatures.h>
#include "ViewResources.h"
#include "Translucency.h"
#include <RenderScene/RenderSceneGraphics.h>
#include "Culling.h"
#include "Programs.h"
#include "GeometryUpload.h"
#include <GPUDriven/ShadowCasters.h>
#include "SpatialCull.h"
#include "Occlusion.h"
#include "VirtualGeometry.h"
#include "VirtualGeometryData.h"
#include "Visibility.h"

#include <algorithm>
#include <array>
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

FRDGBufferHandle Storage(FRDGGraphView& Graph, std::string_view Name, std::uint64_t Size, U Usage)
{
    return Graph.CreateTransientBuffer({Size, U::Storage | Usage, ERHIMemoryUsage::GpuOnly, Name});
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
    std::vector<std::uint32_t> Ranges;
    std::vector<std::uint32_t> BatchBlends, TaggedRows, Transparent;
    std::uint32_t Blends = 0, DeformedBlends = 0;
    std::uint32_t MaxRigidCorners = 0;

    const FScene& Geometry() const noexcept
    {
        return Nano && Nano->BaseScene ? *Nano->BaseScene : *Scene;
    }

    bool Plan(IRHIResources& RHI, const FRHICapabilities& Caps, const FPrograms& Programs,
              std::span<const FSurface> Surfaces, FResident* Previous,
              std::vector<FRHIHostBufferWrite>& Writes, FSceneUploadStats& Stats)
    {
        const auto& S = *Scene;
        if (!S.Snapshot || S.Materials.size() != Surfaces.size() || Programs.Slots().size() != Surfaces.size()
            || S.Candidates.empty() || S.Batches.empty()
            || !std::ranges::equal(S.Materials, Surfaces, {}, std::identity{}, &FSurface::Material)
            || S.Candidates.size() > UINT32_MAX / 16 || S.Batches.size() > S.Candidates.size()
            || (S.Candidates.size() + 63) / 64 > Caps.MaxComputeWorkGroupCount[0]) return false;

        const auto& Mesh = Geometry();
        const bool Streaming = Nano && Nano->BaseScene;
        const auto VertexCount = Streaming ? Nano->VertexCapacity : Mesh.Vertices.size();
        const auto IndexCount = Streaming ? Nano->IndexCapacity : Mesh.Indices.size();
        if (Mesh.Vertices.size() > VertexCount || Mesh.Indices.size() > IndexCount) return false;
        // Validate disjoint windows and GPU address ranges also for replacement
        // producers. Mesh index contents are validated by the producer at Build.
        Ranges.reserve(S.Batches.size());
        BatchBlends.reserve(S.Batches.size());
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
            std::uint32_t BatchMask = 0;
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
                if (Mode == ESurfaceBlend::Translucent)
                    Transparent.push_back(static_cast<std::uint32_t>(&Item - S.Candidates.data()));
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
            Blends |= BatchMask;
            if (Batch.Geometry != EGeometry::Rigid) DeformedBlends |= BatchMask;
            Next += Batch.Count;
        }
        if (Next != S.Candidates.size()) return false;
        for (std::size_t I = 0; I < Used.size(); ++I)
        {
            if (!Used[I]) continue;
            for (const auto* Image : {&Surfaces[I].Albedo, &Surfaces[I].NormalMap,
                                      &Surfaces[I].ORM, &Surfaces[I].EmissionMap})
                if (Image->Texture.IsValid()) Images.push_back(*Image);
        }
        std::ranges::sort(Images, {}, [](const auto& Image) { return Image.Texture.Index; });
        const auto Duplicate = std::ranges::unique(Images, {}, &FSurfaceImage::Texture);
        Images.erase(Duplicate.begin(), Duplicate.end());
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
            auto& To = this->*Field;
            if (Previous && (Previous->*Field).Desc.SizeBytes == Size)
            {
                To = Previous->*Field;
                To.Owned = false;
                return true;
            }
            // Dynamic object, command and material tables remain host-written
            // at admission. Geometry and its spatial/NanoMesh hierarchy are
            // consumed repeatedly on the device.
            const bool Local = Field != &FResident::Objects && Field != &FResident::Candidates
                && Field != &FResident::Windows && Field != &FResident::Rows;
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
        std::uint64_t Size = 0;
        if (VertexCount && !FQuantizedVertexLayout::Make(VertexCount, S.QuantizationBounds.size(),
                WithTangents, Layout, Size)) return false;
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
            || !Add(&FResident::Candidates, "GPUDriven.Candidates", U::Storage, S.Candidates, Old.Candidates)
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
        if (!Allocate(&FResident::Rows, "GPUDriven.MaterialRows", U::Storage, Bytes(MaterialRows).size())) return false;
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
            if (Write.Buffer == SkinVertices.Handle) Stats.VertexUploadBytes += Write.Data.size();
            if (Write.Buffer == Indices.Handle) Stats.IndexUploadBytes += Write.Data.size();
        }
        return Transfer.Prepare(RHI,Buffers(),Writes);
    }
};

struct FInputs
{
    FRDGBufferHandle Globals, Table, Objects, Vertices, SkinVertices, Indices;
    std::vector<FRDGTextureHandle> Textures;
};

// Borrowed during OnRecord only. The resident is held by the slot or the
// admission callback. No pointer here is captured by a command recorder.
struct FTransparentInputs
{
    FInputs Resources;
    FRDGBufferHandle Candidates, Rows;
};
struct FTransparentViews
{
    const FResident* Pool{};
    const FPrograms* Programs{};
    const FCullPasses* Cull{};
    const TCompiledShader<FClearCounts>* Clear{};
    std::vector<FTransparentInputs> Inputs;
    bool Recorded = false;
};

bool ValidView(const FView& View)
{
    const auto Finite = [](float V) { return std::isfinite(V); };
    if (!std::isfinite(View.LodScale) || View.LodScale <= 0) return false;
    if (!View.Scene || !View.Scene->Snapshot || !std::ranges::all_of(View.ViewProjection, Finite)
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
    std::uint32_t UniformSlot, TableSlot, VisibleSlot;
    std::uint32_t First, Count, BatchIndex;
    std::variant<TRDGPassInputs<FQuantizedVertexParameters>, TRDGPassInputs<FSkinVertexParameters>,
                 TRDGPassInputs<FSkinDepthParameters>,
                 TRDGPassInputs<FQuantizedSplineParameters>, TRDGPassInputs<FLandscapeVertexParameters>> Geometry;
};

bool DrawDirect(const FRenderFrameContext& Context, const FView& View, const FPrograms& Programs,
                const FInputs& Resources, const FOutput& Output, const FRDGRenderTargetBindingSlots& Targets,
                const FResident& Pool, std::uint32_t BlendMask,
                std::span<const Private::FTransparentRun> Runs = {})
{
    auto& Graph = Context.Builder;
    const auto& Scene = *View.Scene;
    const bool Translucent = BlendMask == TranslucentMask;
    const auto Depth = View.DepthOnly ? *View.DepthOnly : FDepthTarget{};
    const auto Name = View.DepthOnly ? (BlendMask == MaskedMask ? "GPUDriven.DepthMasked" : "GPUDriven.Depth")
        : Translucent ? "GPUDriven.Translucent"
        : BlendMask == MaskedMask ? "GPUDriven.Masked" : "GPUDriven.Opaque";
    auto Sun = View.Sun;
    if (!Translucent && View.Lighting) Sun = {0, 0, 0, -1};
    return Graph.AddPass(Name, Targets,
        [&](IRDGPassBuilder& Pass, const FRHIRenderTargetLayout& Target) -> FRDGExecuteFn
    {
        if (!Pass.ReadBuffer(Resources.Globals, B::UniformRead) || !Pass.ReadBuffer(Resources.Table)
            || !Pass.ReadBuffer(Output.Visible) || !Pass.ReadBuffer(Output.Commands, B::IndirectRead)
            || (!Translucent && !Pass.ReadBuffer(Output.Counts, B::IndirectRead))) return {};
        if (!View.DepthOnly || BlendMask == MaskedMask)
            for (const auto Image : Resources.Textures)
                if (!Pass.ReadTexture(Image)) return {};

        FHeightTable Heights;
        for (const auto& Source : View.Heights)
            if (!Source.Heightmap.IsValid() || !Heights.emplace(Source.Heightmap, FHeightBinding{&Source}).second)
                return {};
        std::array<FRHIPipelineHandle, 4> Pipelines{};
        std::vector<FDraw> Draws;
        const auto RunCount = Translucent ? Runs.size() : Scene.Batches.size();
        Draws.reserve(RunCount);
        for (std::uint32_t I = 0; I < RunCount; ++I)
        {
            const auto BatchIndex = Translucent ? Runs[I].Batch : I;
            const auto& Batch = Scene.Batches[BatchIndex];
            if (!(Pool.BatchBlends[BatchIndex] & BlendMask)) continue;
            if (BlendMask == OpaqueMask && View.Visibility && Batch.Geometry == EGeometry::Rigid) continue;
            auto& PSO = Pipelines[static_cast<std::size_t>(Batch.Geometry)];
            if (!PSO.IsValid()) PSO = Programs.Pipeline(Batch.Geometry, Target,
                Depth.ReverseZ ? ERHICompareOp::Greater : ERHICompareOp::Less, BlendMask == MaskedMask);
            if (!PSO.IsValid()) return {};
            const bool Clip = BlendMask == MaskedMask;
            const auto& Binding = Programs.Bindings(Batch.Geometry, View.DepthOnly != nullptr, Clip);
            const auto Emit = [&](const auto& Factory, auto Values)
            {
                auto Inputs = Binding.PrepareGeometry(Graph, Pass, Factory, Values);
                if (!Inputs) return false;
                Draws.push_back({PSO, Binding.MaterialGlobalsUboSlot, Binding.MaterialParamSsboSlot,
                    Binding.GetParameterBindings()[2].Slot, Translucent ? Runs[I].First : Batch.First,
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
                const auto Object = Uniform(Graph, Scene.Objects[Batch.ObjectIndex]);
                const auto Bones = Palette(Batch.Bones);
                if (View.DepthOnly)
                {
                    FSkinDepthParameters P{Resources.SkinVertices, Resources.Indices, Object, Bones};
                    if (!(Clip ? Emit(TSkinDepthFactory<true>{}, P) : Emit(TSkinDepthFactory<false>{}, P))) return {};
                }
                else if (!Emit(FSkinVertexFactory{}, FSkinVertexParameters{Resources.SkinVertices,
                              Resources.Indices, Object, Bones, Palette(Batch.PreviousBones)})) return {};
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
                Indirect = Output.Commands, CountBuffer = Output.Counts, Visible = Output.Visible, Translucent,
                Push = FPassParameters{View.ViewProjection, Sun}](const FRDGPassContext& Ctx)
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
} // namespace

void FTranslucencyRenderFeature::OnRecord(const FRenderFrameContext& Context)
{
    auto* Shared = Context.Blackboard ? Context.Blackboard->Find<FTransparentViews>() : nullptr;
    if (!Shared || Shared->Recorded) return Context.RequestAbort();
    Shared->Recorded = true;
    if (!Shared->Pool) return;
    const auto Record = [&](const FView& View, FOutput& Geometry, const FRenderViewResources& Images,
                            std::size_t Index)
    {
        if (Index >= Shared->Inputs.size() || !Images.SceneColor.Texture.IsValid()
            || Images.DisplayColor.Texture.IsValid() || Images.OutputColor.Texture.IsValid()
            || !Images.SceneDepth.ReverseZ || View.Scene != Shared->Pool->Scene) return false;
        const auto Color = Images.SceneColor.Texture;
        const auto Desc = Context.Builder.GetTextureDesc(Color);
        if (!Desc || !IsSampledViewColor(*Desc, Context.TargetExtent, Images.SceneColor.Alpha)
            || Desc->Format != ERHIFormat::R16G16B16A16_SFloat || !HasFlag(Desc->Usage, T::ColorAttachment)
            || Images.SceneColor.Alpha != ERenderAlpha::Opaque || Color == Images.GBuffer.BaseColorMetallic
            || Color == Images.GBuffer.NormalRoughness || Color == Images.GBuffer.SurfaceData) return false;
        const auto& Source = Shared->Inputs[Index];
        std::vector<std::uint32_t> Order;
        std::vector<Private::FTransparentRun> Runs;
        if (!Private::OrderTranslucency(View, Shared->Pool->Transparent, Order, Runs)) return false;
        if (Order.empty()) return true;
        auto& Graph = Context.Builder;
        const auto Count = static_cast<std::uint32_t>(Order.size());
        const auto Bytes = std::as_bytes(std::span(Order));
        const auto Indices = Graph.CreateTransientBuffer({Bytes.size(), U::Storage, ERHIMemoryUsage::CpuToGpu,
            "Translucency.Order"}, Bytes);
        const auto VisibleCount = Storage(Graph, "Translucency.VisibleCount", sizeof(std::uint32_t), U::TransferSrc);
        if (!Graph.AddPass("Translucency.ResetCount", Context.Pipelines.GetOrCreateComputePipeline(*Shared->Clear),
            FClearCounts::FParameters{VisibleCount, 1u}, Dispatch2D({1,1}))) return false;
        Geometry.TranslucentCount = VisibleCount;
        FOutput Work{};
        Work.Commands = Storage(Graph, "Translucency.Commands", Order.size()*CommandStride, U::Indirect);
        Work.Visible = Storage(Graph, "Translucency.Visible", Order.size()*sizeof(FPulledDraw), U::None);
        const auto Extent = Context.TargetExtent;
        const auto Flags = Context.Caps->bAsyncComputeActive ? ERDGPassFlags::AsyncCompute : ERDGPassFlags::None;
        const FCullData Data{Source.Candidates, Indices, Source.Rows, VisibleCount, Work.Visible, Work.Commands,
            View.ViewProjection, View.VisibilityMask, Count, {float(Extent.Width),float(Extent.Height)},
            TranslucentMask, View.LodScale};
        if (!Shared->Cull->Record(Context, Data, Geometry, Geometry.Pyramid, {}, Flags)) return false;
        FRDGRenderTargetBindingSlots Targets{};
        Targets[0] = {Images.SceneColor.Texture, ERHILoadOp::Load, ERHIStoreOp::Store};
        Targets.DepthStencil = {Images.SceneDepth.Texture, ERHILoadOp::Load, ERHIStoreOp::Store};
        Targets.DepthStencil.ReadOnly = true;
        return DrawDirect(Context, View, *Shared->Programs, Source.Resources, Work, Targets,
                          *Shared->Pool, TranslucentMask, Runs);
    };
    if (!Private::VisitColorViews(Context, Record)) Context.RequestAbort();
}

struct FGPUDrivenRenderFeature::FState
{
    std::vector<FSurface> Surfaces;
    std::string AttachError;
    FPrograms Programs;
    TCompiledShader<FClearCounts> Clear;
    FCullPasses Cull;
    TCompiledShader<FBvhCull> Hierarchy;
    FOcclusionPasses Occlusion;
    FVirtualGeometryPasses VirtualGeometry;
    FVisibilityPasses Visibility;
    IRHIResources* Device = nullptr;
    std::vector<std::shared_ptr<FResident>> Slots;
    Private::FGeometryPins Pins;
    std::uint64_t Declared = 0;
    std::vector<std::weak_ptr<Private::FShadowObserver>> Casters;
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
            Stats.QuantizedPoolBytes = Slots[Index]->Vertices.Desc.SizeBytes;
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
            if (!Resources->Plan(*Device, Context.Caps->Raw, Programs, Surfaces, Previous, Writes, Stats)) return {};
        }
        Stats.QuantizedPoolBytes = Resources->Vertices.Desc.SizeBytes;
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
            if (A.LiveShadows && BView.LiveShadows
                && A.LiveShadows->Provider == BView.LiveShadows->Provider) return true;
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
            for (const auto* Buffer : Pool->Buffers())
                if (Buffer->Desc.Memory == ERHIMemoryUsage::GpuOnly)
                    Stats.DeviceResidentBytes += Buffer->Desc.SizeBytes;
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
        auto& Views = Context.Blackboard->Emplace<FRenderViews>();
        auto& Transparent = Context.Blackboard->Emplace<FTransparentViews>();
        if (Pool && !Pool->Transparent.empty())
        {
            Transparent.Pool = Pool.get();
            Transparent.Programs = &Programs;
            Transparent.Cull = &Cull;
            Transparent.Clear = &Clear;
            Transparent.Inputs.resize(1 + (Captures ? Captures->Views.size() : 0));
        }
        FCaptureOutputs Result;
        if (Captures)
        {
            Result.Views.resize(Captures->Views.size());
            Views.Captures.resize(Result.Views.size());
            for (std::size_t I = 0; I < Captures->Views.size(); ++I)
            {
                const auto& Capture = Captures->Views[I];
                if (Capture.DepthOnly && !RecordView(Context, Capture, Pool.get(), Views.Captures[I], Result.Views[I], nullptr)) return false;
            }
        }
        if (!RecordView(Context, View, Pool.get(), Views.Main, Main,
            Transparent.Pool ? &Transparent.Inputs.front() : nullptr)) return false;
        if (Captures)
        {
            for (std::size_t I = 0; I < Captures->Views.size(); ++I)
            {
                const auto& Capture = Captures->Views[I];
                if (Capture.DepthOnly) continue;
                if (!RecordView(Context, Capture, Pool.get(), Views.Captures[I], Result.Views[I],
                    Transparent.Pool ? &Transparent.Inputs[I+1] : nullptr)) return false;
            }
            Context.Blackboard->Emplace<FCaptureOutputs>(std::move(Result));
        }
        Context.Blackboard->Emplace<FOutput>(Main);
        Declared = Graph.GetGraphId();
        Casters.clear();
        if (View.LiveShadows || Captures)
            Context.Blackboard->Emplace<Private::FShadowImports>(Private::FShadowImports{Casters});
        return true;
    }

    bool RecordView(const FRenderFrameContext& Context, const FView& View, const FResident* Pool,
        FRenderViewResources& Images, FOutput& Output, FTransparentInputs* Transparent)
    {
        auto& Graph = Context.Builder;
        const auto& Params = Context.Parameters;
        const auto& S = *View.Scene;
        FRDGRenderTargetBindingSlots Targets{};
        FRDGTextureHandle Previous;
        auto Extent = Context.TargetExtent;
        if (const auto* D = View.DepthOnly)
        {
            if (View.LiveShadows || View.Lighting || View.Visibility || View.Occlusion || !D->Texture.IsValid()) return false;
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
            if (View.LiveShadows && !View.Lighting) return false;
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
            Targets[2] = {Images.GBuffer.SurfaceData, ERHILoadOp::Clear, ERHIStoreOp::Store, {0,0,0,0}};
            Targets.DepthStencil = {Images.SceneDepth.Texture, ERHILoadOp::Clear, ERHIStoreOp::Store, 0.f};
        }
        const auto FinishDepth = [&]
        {
            return !View.Occlusion || (!S.Batches.empty() && Previous.IsValid())
                || Occlusion.Record(Context, Images.SceneDepth.Texture, Output.Pyramid);
        };
        if (S.Batches.empty())
        {
            if (View.Hierarchy || View.VirtualGeometry) return false;
            return Graph.AddPass("GPUDriven.Clear", Targets,
                [](IRDGPassBuilder&, const FRHIRenderTargetLayout&) -> FRDGExecuteFn
                {
                    return [](const FRDGPassContext&) {};
                }) && FinishDepth();
        }
        else
        {
            if (!Pool) return false;
            Output.BatchCount = static_cast<std::uint32_t>(S.Batches.size());
            const auto N = static_cast<std::uint32_t>(S.Candidates.size());
            const auto Flags = Context.Caps->bAsyncComputeActive ? ERDGPassFlags::AsyncCompute : ERDGPassFlags::None;
            if (!RecordHierarchy(Context, View, Output, Pool->Nodes.Import(Graph), Pool->Roots.Import(Graph),
                    Hierarchy, Clear, Flags)
                || !VirtualGeometry.Record(Context, View, {Pool->NanoInstances.Import(Graph), Pool->NanoNodes.Import(Graph),
                    Pool->NanoClusters.Import(Graph), Pool->NanoMask.Import(Graph)}, Output.VirtualGeometry)) return false;
            const auto Candidates = Pool->Candidates.Import(Graph);
            const auto Windows = Pool->Windows.Import(Graph);
            const auto Rows = Pool->Rows.Import(Graph);
            FInputs Resources;
            Resources.Globals = Uniform(Graph, Params.Constants);
            Resources.Table = Graph.ImportExternalBuffer("GPUDriven.Parameters", Params.Buffer, Params.BufferDesc);
            Resources.Objects = Pool->Objects.Import(Graph);
            Resources.Vertices = Pool->Vertices.Import(Graph);
            Resources.SkinVertices = Pool->SkinVertices.Import(Graph, B::VertexInput);
            Resources.Indices = Pool->Indices.Import(Graph, B::IndexInput);
            Resources.Textures.reserve(Pool->Images.size());
            for (const auto& Image : Pool->Images)
                Resources.Textures.push_back(Graph.ImportExternalTexture("GPUDriven.Material", Image.Texture, Image.Desc));
            const auto CullBucket = [&](FOutput& Pass, std::uint32_t BlendMask,
                                        FRDGTextureHandle Prior, FRDGTextureHandle Retest)
            {
                Pass.Counts = Storage(Graph, "GPUDriven.Counts", sizeof(std::uint32_t) * S.Batches.size(),
                    U::Indirect | U::TransferSrc);
                Pass.Commands = Storage(Graph, "GPUDriven.Commands", S.Candidates.size() * CommandStride,
                    U::Indirect | U::TransferSrc);
                Pass.Visible = Storage(Graph, "GPUDriven.Visible", S.Candidates.size() * sizeof(FPulledDraw), U::TransferSrc);
                if (!Graph.AddPass("GPUDriven.ResetCounts", Context.Pipelines.GetOrCreateComputePipeline(Clear),
                        FClearCounts::FParameters{Pass.Counts, Output.BatchCount}, Dispatch2D({Output.BatchCount,1}), Flags))
                    return false;
                const FCullData Data{Candidates, Windows, Rows, Pass.Counts, Pass.Visible, Pass.Commands,
                    View.ViewProjection, View.VisibilityMask, N, {float(Extent.Width),float(Extent.Height)}, BlendMask, View.LodScale};
                return Cull.Record(Context, Data, Output, Prior, Retest, Flags);
            };
            const auto LoadTargets = [&]
            {
                Targets[0].Load = Targets[1].Load = Targets[2].Load = Targets.DepthStencil.Load = ERHILoadOp::Load;
            };
            const auto Phase = [&](FOutput& Pass, bool Late)
            {
                const bool Resolve = View.Visibility && Pool->MaxRigidCorners;
                const auto Retest = Late ? Output.Pyramid : FRDGTextureHandle{};
                if (!Resolve)
                {
                    // Ordinary raster handles alpha clip directly, with one
                    // compaction and one draw scope for both surface types.
                    constexpr auto Solid = OpaqueMask | MaskedMask;
                    return CullBucket(Pass, Solid, Previous, Retest)
                        && DrawDirect(Context, View, Programs, Resources, Pass, Targets, *Pool, Solid);
                }
                if (!CullBucket(Pass, OpaqueMask, Previous, Retest)
                    || !Visibility.Record(Context, View, Pass, {Programs.Service(), Programs.Instance(),
                        Resources.Globals, Resources.Table, Resources.Objects, Resources.Vertices, Resources.Indices,
                        Resources.Textures, Late, Programs.Slots(), Pool->MaxRigidCorners, Targets})) return false;
                LoadTargets();
                if ((Pool->DeformedBlends & OpaqueMask)
                    && !DrawDirect(Context, View, Programs, Resources, Pass, Targets, *Pool, OpaqueMask)) return false;
                // Alpha clip must run before depth is written. A visibility
                // resolve cannot restore geometry hidden by a discarded texel.
                if (Pool->Blends & MaskedMask)
                {
                    FOutput Masked{};
                    if (!CullBucket(Masked, MaskedMask, Previous, Retest)
                        || !DrawDirect(Context, View, Programs, Resources, Masked, Targets, *Pool, MaskedMask)) return false;
                }
                return true;
            };
            if (View.DepthOnly)
            {
                if (!CullBucket(Output, OpaqueMask, {}, {})
                    || !DrawDirect(Context, View, Programs, Resources, Output, Targets, *Pool, OpaqueMask)) return false;
                if (!(Pool->Blends & MaskedMask)) return true;
                Targets.DepthStencil.Load = ERHILoadOp::Load;
                FOutput Masked{};
                return CullBucket(Masked, MaskedMask, {}, {})
                    && DrawDirect(Context, View, Programs, Resources, Masked, Targets, *Pool, MaskedMask);
            }
            if (!Phase(Output, false)) return false;
            if (Previous.IsValid())
            {
                if (!Occlusion.Record(Context, Images.SceneDepth.Texture, Output.Pyramid)) return false;
                FOutput Late = Output;
                Late.Visibility = {};
                LoadTargets();
                if (!Phase(Late, true)) return false;
                Output.LateVisibility = Late.Visibility;
                Output.LateCounts = Late.Counts;
                Output.LateVisible = Late.Visible;
                Output.LateCommands = Late.Commands;
            }
            if (!FinishDepth()) return false;
            if (Transparent) *Transparent = {std::move(Resources), Candidates, Rows};
        }
        return true;
    }
};

FGPUDrivenRenderFeature::FGPUDrivenRenderFeature(std::vector<FSurface> Surfaces)
    : State(std::make_unique<FState>())
{
    State->Surfaces = std::move(Surfaces);
}

FGPUDrivenRenderFeature::~FGPUDrivenRenderFeature() = default;

bool FGPUDrivenRenderFeature::IsCompatible(const FResolvedRenderCaps& Caps) const noexcept
{
    const auto& D = Caps.Raw;
    return Caps.bBindlessActive && Caps.bMultiDrawIndirectActive && Caps.bReverseZ && D.bDrawIndirectCount
        && D.bDrawIndirectFirstInstance && D.MaxIndirectDrawCount && D.MaxComputeWorkGroupCount[0]
        && D.MaxComputeWorkGroupInvocations >= 64 && D.MaxComputeWorkGroupSize[0] >= 64
        && D.MaxColorAttachments >= 3 && D.MaxStorageBufferRange >= sizeof(FCandidate) && D.MaxPushConstantBytes >= sizeof(FPassParameters)
        && Caps.EffectiveSampleCount == ERHISampleCount::Count1 && Caps.DepthFormat == ERHIFormat::D32_SFloat;
}

bool FGPUDrivenRenderFeature::IsReady() const
{
    return State->Device && State->Programs.IsReady();
}

std::string_view FGPUDrivenRenderFeature::GetAttachError() const noexcept { return State->AttachError; }

bool FGPUDrivenRenderFeature::WasReleased() const noexcept { return State->Released; }

bool FGPUDrivenRenderFeature::OnAttach(const FRenderContext& Context)
{
    auto& S = *State;
    S.AttachError = "Missing or incompatible service, device, or target";
    if (S.Device || !Context.RHI || !Context.RDG || !Context.ShaderCompiler || !Context.Caps
        || !IsCompatible(*Context.Caps)) return false;
    S.Device = Context.RHI;
    S.Released = false;
    try
    {
        auto& Diagnostic = S.AttachError;
        Diagnostic.clear();
        S.Slots.resize(Context.RDG->GetSlotCount());
        S.Clear = Context.ShaderCompiler->Compile<FClearCounts>(Diagnostic);
        S.Hierarchy = Context.ShaderCompiler->Compile<FBvhCull>(Diagnostic);
        if (S.Clear && S.Hierarchy && !S.Slots.empty() && S.Cull.Initialize(*Context.ShaderCompiler, Diagnostic)
            && S.Occlusion.Initialize(Context) && S.VirtualGeometry.Initialize(Context)
            && S.Visibility.Initialize(Context, Diagnostic)
            && S.Programs.Initialize(Context, S.Surfaces, Diagnostic))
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

void FGPUDrivenRenderFeature::OnRecord(const FRenderFrameContext& Context)
{
    State->Declared = 0;
    const auto* View = Context.Blackboard ? Context.Blackboard->Find<FView>() : nullptr;
    if (!Context.Caps || !State->Device || !View || !ValidView(*View) || !State->Record(Context, *View))
        Context.RequestAbort();
}

void FGPUDrivenRenderFeature::Observe(const FRDGExecution& Execution) noexcept
{
    auto& S = *State;
    if (!Execution || Execution.GraphId != S.Declared || Execution.Slot >= S.Slots.size()) return;
    S.Declared = 0;
    if (auto& Packet = S.Slots[Execution.Slot]) Packet->Transfer.Observe(Execution);
    for (const auto& Observer : S.Casters)
        if (const auto Entry = Observer.lock(); Entry && Entry->Graph == Execution.GraphId)
            Entry->Producer->Observe(Execution);
    S.Casters.clear();
}

void FGPUDrivenRenderFeature::OnDetach(const FRenderContext& Context) noexcept
{
    auto& S = *State;
    S.Declared = 0;
    S.Casters.clear();
    S.Slots.clear();
    S.Pins = {};
    S.Released = S.Programs.Release(Context);
    S.Device = nullptr;
    S.Clear = {};
    S.Cull = {};
    S.Hierarchy = {};
    S.Occlusion = {};
    S.VirtualGeometry = {};
    S.Visibility = {};
}

void FGPUDrivenRenderFeature::OnDeviceFault() noexcept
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
    S.Casters.clear();
    S.Slots.clear();
    S.Programs.OnDeviceFault();
    S.Device = nullptr;
    S.Clear = {};
    S.Cull = {};
    S.Hierarchy = {};
    S.Occlusion = {};
    S.VirtualGeometry = {};
    S.Visibility = {};
}
} // namespace Maho::GPUDriven
