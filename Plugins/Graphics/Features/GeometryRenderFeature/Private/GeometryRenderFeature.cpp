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
#include "GeometryRanges.h"
#include <GPUDriven/Detail/VirtualGeometryData.h>
#include <GPUDriven/Detail/HierarchyData.h>
#include <MaterialResolveRenderFeature/VisibilityBuffer.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <deque>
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

// Independent of the current transform and the last submitted transform.
struct FDrawPlan
{
    FQuantizedVertexLayout Layout;
    std::vector<std::uint32_t> ChannelHeader, SkinHeader;
    std::vector<std::shared_ptr<const FQuantizedStreams>> Prefix;
    std::vector<FSurfaceImage> Images;
    std::vector<std::size_t> MaskImages, DisplacementImages;
    // Single-program batches share the ordinary compact draw stream. Only
    // mixed batches need additional indirect windows. FirstInstance still
    // addresses the original visible row used by depth and visibility.
    struct FRun
    {
        std::uint32_t Batch, Program, First, Count, Counter;
        Private::FDrawLayers OpaqueLayers{}, MaskedLayers{};
    };
    std::vector<FRun> Direct;
    std::vector<std::uint32_t> ActiveResolvePrograms;
    std::vector<Private::FDrawLayers> ResolveLayers;
    bool UniformResolveUses = true;
    std::uint32_t ExtraCommands{}, ExtraCounters{};
    std::uint64_t DeviceBytes = 0, TextureBytes = 0;
    std::vector<std::uint32_t> Ranges;
    std::vector<std::uint32_t> TaggedRows, Transparent;
    std::vector<Private::FTransparentRun> UnsortedRuns;
    Private::FDrawLayers TransparentLayers{};
    std::uint32_t Blends = 0, DeformedBlends = 0;
    std::uint32_t MaxRigidCorners = 0;
};

// A scene packet is immutable. A slot retains its input buffers until
// OnSlotReady for its next graph or a successful drain. No recorded callback
// captures a feature, mutable scene, service pointer or producer span.
struct FResident : Private::FSceneBuffers, FDrawPlan
{
    Private::FGeometryUpload Transfer;
    bool DeviceTables = false;
    std::shared_ptr<const FScene> Scene;
    // Motion belongs to a transition, never to the immutable scene itself.
    // Static reuse takes no extra object storage or lookup.
    std::shared_ptr<const FScene> MotionBase;
    TSceneRows<FVertexObjectData> MotionObjects;
    std::vector<std::uint32_t> PriorBatches;
    const auto& ObjectRows() const noexcept { return MotionObjects.empty() ? Scene->Objects : MotionObjects; }
    const FBatch& PreviousBatch(std::size_t Index) const noexcept
    {
        if (MotionBase && Index < PriorBatches.size() && PriorBatches[Index] < MotionBase->Batches.size())
            return MotionBase->Batches[PriorBatches[Index]];
        return Scene->Batches[Index];
    }
    std::shared_ptr<const FHierarchy> Tree;
    std::shared_ptr<const FVirtualRecords> Nano;

    void DescribeResidency(FSceneUploadStats& Stats) const noexcept
    {
        Stats.MaterialTextures = static_cast<std::uint32_t>(Images.size());
        Stats.MaterialTextureBytes = TextureBytes;
        Stats.DeviceResidentBytes = DeviceBytes;
        Stats.QuantizedPoolBytes = Vertices.Desc.SizeBytes;
    }
    [[nodiscard]] bool AdmitResidency(const FResidencyLimits& Limits, const FRenderFeatureBudget& Budget) const noexcept
    {
        return DeviceBytes <= Limits.DeviceGeometryBytes && TextureBytes <= Limits.MaterialTextureBytes
            && Budget.ReserveBytes(DeviceBytes) && Budget.ReserveBytes(TextureBytes);
    }
    const FScene& Geometry() const noexcept
    {
        return Nano && Nano->BaseScene ? *Nano->BaseScene : *Scene;
    }

    bool ReusableLayout(const FScene& Next)
    {
        return !Tree && !Nano && !ExtraCounters && Transparent.empty()
            && Next.SharesRigidLayout(*Scene) && Transfer.Ready();
    }

    bool PrivateTables() const noexcept
    {
        return !Objects.Readers && !Candidates.Readers;
    }

    // Only borrow an exclusive retiring slot. Plan uses the immutable CPU
    // mirror of its actual bytes, including any previous motion overlay.
    // A failed admission cannot publish a partially modified mirror.
    bool ReuseTables(FResident& Previous, bool Exclusive, std::vector<FRHIHostBufferWrite>& Writes,
                    FSceneUploadStats& Stats)
    {
        static_cast<FDrawPlan&>(*this) = Previous;
        Device = Previous.Device;
        const auto New = Buffers(), Old = Previous.Buffers();
        for (std::size_t I = 0; I < New.size(); ++I)
        {
            if (!Old[I]->Handle.IsValid()) continue;
            if (!Exclusive)
            {
                // The donor may still be used by another graph. Share only
                // immutable geometry and tables with accepted contents.
                if (New[I] == &Objects || New[I] == &Candidates)
                {
                    New[I]->Desc = Old[I]->Desc;
                    New[I]->Handle = Device->CreateBuffer(New[I]->Desc);
                    if (!New[I]->Handle.IsValid()) return false;
                    New[I]->Owned = true;
                    ++Stats.ResidentBuffersCreated;
                    continue;
                }
                if (!Old[I]->Readers) Old[I]->Readers = std::make_shared<Private::FBuffer::FReaders>();
            }
            // Shared static allocations keep their reader count. The
            // remaining buffers are adopted only in OnSlotReady.
            *New[I] = *Old[I];
            New[I]->Owned = false;
        }
        const auto Update = [&]<class T>(const Private::FBuffer& To, const TSceneRows<T>& Current,
                                          const TSceneRows<T>& Before, std::uint64_t& Compared)
        {
            static_assert(std::is_trivially_copyable_v<T>);
            if (To.Owned)
            {
                Stats.ResidentUploadBytes += To.Desc.SizeBytes;
                if (!Current.IsPaged()) Writes.push_back({To.Handle, std::as_bytes(Current.Contiguous()), 0});
                else for (std::size_t I = 0; I < Current.PageCount(); ++I)
                    Writes.push_back({To.Handle, std::as_bytes(Current.Page(I)), I*Current.PageSize*sizeof(T)});
                return;
            }
            Current.VisitChangedPages(Before, [&](std::size_t I, auto Rows, auto Prior)
            {
                Compared += Rows.size();
                std::size_t Start = 0;
                for (std::size_t J = 0; J <= Rows.size(); ++J)
                {
                    if (J < Rows.size() && std::memcmp(&Rows[J], &Prior[J], sizeof(T))) continue;
                    if (J > Start)
                    {
                        const auto Bytes = std::as_bytes(Rows.subspan(Start, J-Start));
                        Writes.push_back({To.Handle, Bytes, (I * Current.PageSize + Start) * sizeof(T)});
                        Stats.ResidentUploadBytes += Bytes.size();
                    }
                    Start = J+1;
                }
            });
        };
        Update(Objects, ObjectRows(), Previous.ObjectRows(), Stats.ObjectRowsCompared);
        Update(Candidates, Scene->Candidates, Previous.Scene->Candidates, Stats.CandidateRowsCompared);
        return true;
    }

    bool Plan(IRHIResources& RHI, const FRHICapabilities& Caps, const FPrograms& Programs,
              std::span<const FSurface> Surfaces, FResident* Previous, bool Exclusive, const FResidencyLimits& Limits,
              const FRenderFeatureBudget& Budget,
              std::vector<FRHIHostBufferWrite>& Writes, FSceneUploadStats& Stats)
    {
        const auto& S = *Scene;
        DeviceTables = Limits.bDeviceHierarchyTables && Tree && !Nano;
        const bool CanBorrow = Previous && Exclusive && Previous->PrivateTables();
        // Sealed pose/transform descendants keep every draw window and
        // material binding. Only a retired slot can lend mutable arrays.
        if (CanBorrow && !Nano && !Previous->Nano && DeviceTables == Previous->DeviceTables && Previous->Transfer.Ready()
            && S.SharesDrawLayout(*Previous->Scene) && bool(Tree) == bool(Previous->Tree)
            && (!Tree || (Tree->Topology == Previous->Tree->Topology
                && Tree->Nodes.size() == Previous->Tree->Nodes.size() && !Previous->Nodes.Readers)))
        {
            for (const auto& Batch : S.Batches)
                if (Batch.Geometry == EGeometry::Skin && (Batch.Bones.empty()
                    || Batch.Bones.size() > Caps.MaxStorageBufferRange / sizeof(FShaderMatrix4))) return false;
            if (!Previous->AdmitResidency(Limits, Budget) || !ReuseTables(*Previous, true, Writes, Stats))
                return false;
            // The slot can lag the refit's parent by several accepted or
            // rejected submissions. Compare against its own CPU mirror.
            if (Tree && Tree->Storage != Previous->Tree->Storage)
            {
                const auto Now = std::as_bytes(std::span(Tree->Nodes));
                const auto Before = std::as_bytes(std::span(Previous->Tree->Nodes));
                constexpr auto Block = FHierarchy::BlockBytes;
                const auto& A = Tree->Mirror;
                const auto& BMirror = Previous->Tree->Mirror;
                const bool Related = A && BMirror && A->Pool == BMirror->Pool;
                for (std::size_t At = 0; At < Now.size(); At += Block)
                {
                    if (Related && A->Blocks[At/Block] == BMirror->Blocks[At/Block]) continue;
                    const auto Chunk = Now.subspan(At, std::min(Block, Now.size()-At));
                    if (!std::memcmp(Chunk.data(), Before.data()+At, Chunk.size())) continue;
                    Writes.push_back({Nodes.Handle, Chunk, At});
                    Stats.ResidentUploadBytes += Chunk.size();
                }
            }
            return Transfer.Prepare(RHI, Buffers(), Writes, true);
        }
        if (Previous && (CanBorrow || Limits.bReserveInstanceTables)
            && !Tree && !Nano && Previous->ReusableLayout(S))
        {
            if (!Previous->AdmitResidency(Limits, Budget)) return false;
            return ReuseTables(*Previous, CanBorrow, Writes, Stats);
        }
        Stats.CandidateRowsPlanned = S.Candidates.size();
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
            || Mesh.Channels.EndVertex() > Mesh.Vertices.size() || Mesh.SkinChannels.EndVertex() > Mesh.SkinVertices.size())
            return false;
        // Validate disjoint windows and GPU address ranges also for replacement
        // producers. Mesh index contents are validated by the producer at Build.
        Ranges.reserve(S.Batches.size());
        Direct.reserve(S.Batches.size());
        std::vector<std::uint32_t> LastRun(Programs.ProgramCount(),UINT32_MAX);
        std::vector<std::uint32_t> Split;
        const auto ProgramIds=Programs.ProgramIds();
        bool Instances = false, WithTangents = false;
        enum class EUse : std::uint8_t { None, Fixed, Quantized };
        std::vector<EUse> Used(Surfaces.size());
        std::vector<bool> Displaced(Surfaces.size());
        ResolveLayers.resize(Programs.ResolvePrograms().size());
        std::size_t Next = 0;
        for (const auto& Batch : S.Batches)
        {
            if (Batch.First != Next || !Batch.Count || Batch.Count > S.Candidates.size() - Next
                || Batch.Count > Caps.MaxIndirectDrawCount || Batch.Geometry > EGeometry::Landscape
                || (Batch.Geometry != EGeometry::Rigid && Batch.ObjectIndex >= S.Objects.size())) return false;
            Instances |= Batch.Geometry == EGeometry::Rigid;
            if (Batch.Geometry == EGeometry::Skin && (Batch.Bones.empty()
                || Batch.Bones.size() > Caps.MaxStorageBufferRange / sizeof(FShaderMatrix4))) return false;
            if (Batch.Geometry == EGeometry::Landscape && (!Batch.Heightmap.IsValid()
                || !Batch.Tile.Fits(Batch.Width, Batch.Height))) return false;
            const auto Start=Direct.size();
            std::uint32_t BatchMask = 0;
            for (std::size_t RowIndex = Next; RowIndex < Next+Batch.Count; ++RowIndex)
            {
                const auto& Item = S.Candidates[RowIndex];
                const auto& D = Item.Draw;
                if (!Item.Intent.IsValid() || Item.Batch != Ranges.size() || D.ObjectIndex >= S.Objects.size()
                    || D.MaterialIndex >= S.Materials.size() || D.IndexOffset >= IndexCount
                    || !Item.IndexCount || Item.IndexCount % 3 || Item.IndexCount > IndexCount - D.IndexOffset
                    || D.VertexOffset > INT32_MAX || (Batch.Geometry != EGeometry::Rigid && D.ObjectIndex != Batch.ObjectIndex))
                    return false;
                if (Batch.Landscape != Surfaces[D.MaterialIndex].Landscape
                    || (Batch.Landscape.IsValid() && Batch.Geometry != EGeometry::Landscape)) return false;
                auto& Use = Used[D.MaterialIndex];
                if (Batch.Geometry == EGeometry::Rigid || Batch.Geometry == EGeometry::Spline)
                    Use = EUse::Quantized;
                else if (Use == EUse::None) Use = EUse::Fixed;
                const auto Mode = Surfaces[D.MaterialIndex].Blend;
                if (Mode > ESurfaceBlend::Translucent) return false;
                const auto Program=ProgramIds[D.MaterialIndex];
                if (Batch.Geometry != EGeometry::Rigid && Programs.UsesInstanceWord(Program)) return false;
                if (Mode!=ESurfaceBlend::Translucent)
                {
                    auto& Index=LastRun[Program];
                    if (Index==UINT32_MAX || Index<Start)
                    {
                        Index=static_cast<std::uint32_t>(Direct.size());
                        Direct.push_back({Item.Batch,Program,0,0,0});
                    }
                    ++Direct[Index].Count;
                    auto& Layers=Mode==ESurfaceBlend::Opaque ? Direct[Index].OpaqueLayers : Direct[Index].MaskedLayers;
                    Layers.Include(Item);
                }
                if (Mode == ESurfaceBlend::Translucent && Programs.Transparency())
                {
                    if (!Programs.Transparency()->Sorted)
                    {
                        if (UnsortedRuns.empty() || UnsortedRuns.back().Batch != Item.Batch || UnsortedRuns.back().Program != Program)
                            UnsortedRuns.push_back({Item.Batch, static_cast<std::uint32_t>(Transparent.size()), 0, Program, {}});
                        ++UnsortedRuns.back().Count;
                        UnsortedRuns.back().Layers.Include(Item);
                    }
                    TransparentLayers.Include(Item);
                    Transparent.push_back(static_cast<std::uint32_t>(RowIndex));
                }
                BatchMask |= BlendBit(Mode);
                if (Batch.Geometry == EGeometry::Rigid && Mode == ESurfaceBlend::Opaque)
                {
                    MaxRigidCorners = std::max(MaxRigidCorners, Item.IndexCount);
                    if (!ResolveLayers.empty()) ResolveLayers.at(Programs.ResolveIndex(Program)).Include(Item);
                }
                if (Item.Intent.Allows(Gameplay::ERenderParticipation::VertexDisplacement))
                    Displaced[D.MaterialIndex] = true;
                if (Batch.Geometry == EGeometry::Landscape ? D.VertexOffset != 0
                    : D.VertexOffset >= (Batch.Geometry == EGeometry::Skin ? Mesh.SkinVertices.size() : VertexCount))
                    return false;
            }
            Ranges.push_back(Batch.First);
            if (Direct.size()==Start+1)
            {
                auto& Run=Direct.back();
                Run.First=Batch.First;
                Run.Counter=Run.Batch;
            }
            else if (Direct.size()>Start)
            {
                if (Split.empty()) Split.resize(S.Candidates.size(),UINT32_MAX);
                for (auto& Run : std::span(Direct).subspan(Start))
                {
                    Run.Counter=static_cast<std::uint32_t>(S.Batches.size())+ExtraCounters++;
                    Run.First=static_cast<std::uint32_t>(S.Candidates.size())+ExtraCommands;
                    ExtraCommands+=Run.Count;
                }
                for (auto I=Next;I<Next+Batch.Count;++I)
                {
                    const auto Row=S.Candidates[I].Draw.MaterialIndex;
                    if (Surfaces[Row].Blend!=ESurfaceBlend::Translucent)
                        Split[I]=Direct[LastRun[ProgramIds[Row]]].Counter;
                }
            }
            Blends |= BatchMask;
            if (Batch.Geometry != EGeometry::Rigid) DeformedBlends |= BatchMask;
            Next += Batch.Count;
        }
        if (Next != S.Candidates.size()) return false;
        for (std::uint32_t I=0; I<ResolveLayers.size(); ++I)
        {
            const auto& L=ResolveLayers[I];
            if (L.Main || L.Capture || L.GI)
            {
                ActiveResolvePrograms.push_back(I);
                UniformResolveUses &= L.Main && L.Capture && L.GI;
            }
        }
        if (ExtraCounters)
        {
            if ((S.Candidates.size()+ExtraCommands)>Caps.MaxStorageBufferRange/CommandStride
                || (S.Batches.size()+ExtraCounters+63)/64>Caps.MaxComputeWorkGroupCount[0]) return false;
            for (const auto& Run : Direct)
                if (Run.Counter>=S.Batches.size()) Ranges.push_back(Run.First);
            Ranges.insert(Ranges.end(),Split.begin(),Split.end());
        }
        for (std::size_t I = 0; I < Used.size(); ++I)
        {
            if (Used[I] == EUse::None) continue;
            if (!WithTangents && Used[I] == EUse::Quantized)
                WithTangents = Surfaces[I].NormalMap.Texture.IsValid()
                    || Surfaces[I].Program.Body.find("WorldTangent") != std::string::npos;
            const auto Offset = Surfaces[I].Program.Silhouette.MaxDisplacement;
            if (Displaced[I] && Offset > 0 && (S.MaterialDisplacements.empty() || !(S.MaterialDisplacements[I] >= Offset)
                || !std::isfinite(S.MaterialDisplacements[I]))) return false;
            for (const auto* Image : {&Surfaces[I].Albedo, &Surfaces[I].NormalMap,
                                      &Surfaces[I].ORM, &Surfaces[I].EmissionMap})
                if (Image->Texture.IsValid()) Images.push_back(*Image);
            const auto Stages = Programs.TextureStages(ProgramIds[I]);
            const auto Active = Displaced[I] ? ESurfaceOutput::All
                : ESurfaceOutput::Surface | ESurfaceOutput::Coverage;
            if (Stages.size() != Surfaces[I].Samples.size()) return false;
            for (std::size_t J=0; J<Stages.size(); ++J)
                if (UsesAnySurfaceOutput(Stages[J], Active)) Images.push_back(Surfaces[I].Samples[J]);
        }
        std::ranges::sort(Images, {}, [](const auto& Image) { return Image.Texture.Index; });
        const auto Duplicate = std::ranges::unique(Images, {}, &FSurfaceImage::Texture);
        Images.erase(Duplicate.begin(), Duplicate.end());
        for (std::size_t I = 0; I < Used.size(); ++I)
        {
            const auto& Srf = Surfaces[I];
            if (Used[I] == EUse::None || Srf.Blend == ESurfaceBlend::Translucent) continue;
            const auto Mask = Srf.Blend == ESurfaceBlend::Masked;
            auto& ImageIndices = Mask ? MaskImages : DisplacementImages;
            const auto AddImage = [&](const FSurfaceImage& Source)
            {
                const auto It = std::ranges::lower_bound(Images, Source.Texture.Index, {},
                    [](const auto& Image){ return Image.Texture.Index; });
                if (It == Images.end() || It->Texture != Source.Texture) return false;
                ImageIndices.push_back(static_cast<std::size_t>(It - Images.begin()));
                return true;
            };
            if (Mask && Srf.Albedo.Texture.IsValid() && !AddImage(Srf.Albedo)) return false;
            const auto Stages = Programs.TextureStages(ProgramIds[I]);
            const auto Active = Displaced[I] ? ESurfaceOutput::Silhouette : ESurfaceOutput::Coverage;
            for (std::size_t J=0; J<Stages.size(); ++J)
                if (UsesAnySurfaceOutput(Stages[J], Active) && !AddImage(Srf.Samples[J])) return false;
        }
        for (auto* List : {&MaskImages, &DisplacementImages})
        {
            std::ranges::sort(*List);
            List->erase(std::ranges::unique(*List).begin(), List->end());
        }
        for (const auto& Image : Images)
        {
            const auto Payload = RHI::Texture2DPayloadBytes(Image.Desc);
            if (!Payload || Payload > Limits.MaterialTextureBytes - TextureBytes || !Budget.ReserveBytes(Payload)) return false;
            TextureBytes += Payload;
        }
        Device = &RHI;
        Writes.reserve(Buffers().size());
        // The CPU copy can be newer than the last successful GPU transfer
        // after rejection. A replacement then initializes all live windows.
        const bool Published = !Previous || Previous->Transfer.Ready();
        const auto Bytes = [](const auto& Data) { return std::as_bytes(std::span(Data)); };
        const auto Same = [&](const auto& A, const auto& B)
        {
            const auto L = Bytes(A), R = Bytes(B);
            return L.size() == R.size() && (L.empty() || L.data() == R.data()
                || !std::memcmp(L.data(), R.data(), L.size()));
        };
        // Borrow each allocation independently. In particular, changing the
        // candidate count must not invalidate stable geometry windows.
        const auto Allocate = [&](Private::FBuffer FResident::* Field, std::string_view Name, U Usage,
                                  std::uint64_t Size, auto&& Unchanged)
        {
            if (!Size) return true;
            if (HasFlag(Usage, U::Storage) && Size > Caps.MaxStorageBufferRange) return false;
            const bool DrawTable = Field == &FResident::Objects || Field == &FResident::Candidates
                || Field == &FResident::Windows;
            const bool Local = (!DrawTable || DeviceTables) && Field != &FResident::Rows
                && Field != &FResident::TransparentIDs;
            const auto Memory = Local ? ERHIMemoryUsage::GpuOnly : ERHIMemoryUsage::CpuToGpu;
            if (Local)
            {
                if (Size > Limits.DeviceGeometryBytes - DeviceBytes || !Budget.ReserveBytes(Size)) return false;
                DeviceBytes += Size;
            }
            auto& To = this->*Field;
            if (Previous && (Previous->*Field).Desc.SizeBytes == Size && (Previous->*Field).Desc.Memory == Memory)
            {
                auto& From = Previous->*Field;
                if (Exclusive && !From.Shared())
                {
                    // No other packet retains this buffer. Transfer ownership
                    // only at admission, after the slot is safe to mutate.
                    if (From.Readers) { From.Owned = true; From.Readers.reset(); }
                    To = From;
                    To.Owned = false;
                    return true;
                }
                const bool Reserve = Limits.bReserveInstanceTables && !Tree && !Nano && S.SharesRigidLayout(S)
                    && (Field == &FResident::Objects || Field == &FResident::Candidates);
                if (!Reserve && Published && !Streaming && !(Previous->Nano && Previous->Nano->BaseScene) && Unchanged())
                {
                    if (!From.Readers) From.Readers = std::make_shared<Private::FBuffer::FReaders>();
                    To = From;
                    To.Owned = false;
                    return true;
                }
            }
            To.Desc = {Size, Local ? Usage | U::TransferDst : Usage, Memory, Name};
            To.Handle = RHI.CreateBuffer(To.Desc);
            To.Owned = To.Handle.IsValid();
            Stats.ResidentBuffersCreated += To.Owned;
            return To.Owned;
        };
        const auto Diff = [&](const Private::FBuffer& To, std::span<const std::byte> Current,
                              std::span<const std::byte> Old, std::uint64_t Offset = 0)
        {
            if (Current.empty() || To.Readers) return;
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
            if (!Allocate(Field, Name, Usage, Bytes(Current).size(), [&]{ return Same(Current,Old); })) return false;
            Diff(this->*Field, Bytes(Current), Bytes(Old));
            return true;
        };
        const auto AddRows = [&]<class T>(Private::FBuffer FResident::* Field, std::string_view Name,
            const TSceneRows<T>& Current, const TSceneRows<T>& Before, std::uint64_t& Compared)
        {
            if (!Current.IsPaged() && !Before.IsPaged())
            {
                if (Previous && Current.Contiguous().data() != Before.Contiguous().data())
                    Compared += Current.size();
                return Add(Field, Name, U::Storage | U::TransferSrc, Current.Contiguous(), Before.Contiguous());
            }
            const auto Equal = [&]
            {
                if (Before.size() != Current.size()) return false;
                for (std::size_t I = 0; I < Current.PageCount(); ++I)
                {
                    const auto A = Current.Page(I), Other = Before.Page(I);
                    if (A.data() == Other.data()) continue;
                    Compared += A.size();
                    if (!Same(A, Other)) return false;
                }
                return true;
            };
            if (!Allocate(Field,Name,U::Storage | U::TransferSrc,Current.size()*sizeof(T),Equal)) return false;
            const auto& To = this->*Field;
            if (To.Readers) return true;
            for (std::size_t I = 0; I < Current.PageCount(); ++I)
            {
                const auto A = Current.Page(I);
                const auto Prior = !To.Owned ? Before.Page(I) : std::span<const T>{};
                if (!To.Owned && A.data()!=Prior.data()) Compared += A.size();
                Diff(To,Bytes(A),Bytes(Prior),I*Current.PageSize*sizeof(T));
            }
            return true;
        };
        const auto& Old = Previous ? *Previous->Scene : S;
        const auto& PriorMesh = Previous ? Previous->Geometry() : Mesh;
        FVertexChannelDirectory Directory, SkinDirectory;
        if (!Directory.Add(Mesh.Channels) || !SkinDirectory.Add(Mesh.SkinChannels)
            || !SkinDirectory.Build(SkinHeader, static_cast<std::uint32_t>(Mesh.SkinChannels.Words().size())))
            return false;
        const auto PrefixWords = static_cast<std::uint32_t>(Mesh.Channels.Words().size());
        std::uint32_t PageWords = 0;
        if (Streaming)
        {
            if (Nano->ChannelCapacity > UINT32_MAX-PrefixWords) return false;
            for (const auto& Window : Nano->Windows)
            {
                if (!Window.Geometry) return false;
                const auto& Packed = Window.Geometry->Packed;
                if (Packed.Channels.empty()) continue;
                if (Window.ChannelBase > Nano->ChannelCapacity
                    || Packed.Channels.Words().size() > Nano->ChannelCapacity - Window.ChannelBase
                    || Packed.Channels.EndVertex() > Packed.Positions.size()
                    || !Directory.Add(Packed.Channels,Window.VertexBase,PrefixWords+Window.ChannelBase))
                    return false;
                PageWords = Nano->ChannelCapacity;
            }
        }
        // Keep the payload addresses stable across evictions. Directory
        // changes alone never require copying a retained window's payload.
        const auto Reserve = PageWords && Previous && Previous->Nano && Previous->Nano->BaseScene == Nano->BaseScene
            ? static_cast<std::uint32_t>(Previous->ChannelHeader.size()) : 0u;
        if (!Directory.Build(ChannelHeader, PrefixWords + PageWords, Reserve)) return false;
        const auto ChannelWords = ChannelHeader.size() + PrefixWords + PageWords;
        std::uint64_t Size = 0;
        if (VertexCount && !FQuantizedVertexLayout::Make(VertexCount, S.QuantizationBounds.size(),
                WithTangents, Layout, Size, ChannelWords)) return false;
        const auto SameVertices = [&]
        {
            return Layout == Previous->Layout && Same(S.QuantizationBounds, Old.QuantizationBounds)
                && Same(Mesh.VertexDomains, PriorMesh.VertexDomains) && Same(Mesh.Vertices, PriorMesh.Vertices)
                && Same(ChannelHeader,Previous->ChannelHeader) && Same(Mesh.Channels.Words(), PriorMesh.Channels.Words());
        };
        if (!Allocate(&FResident::Vertices, "GPUDriven.Quantized", U::Storage, Size, SameVertices)
            || !Allocate(&FResident::Indices, "GPUDriven.Indices", U::Index | U::Storage,
                         std::uint64_t{IndexCount} * sizeof(std::uint32_t),
                         [&]{ return Same(Mesh.Indices,PriorMesh.Indices); })) return false;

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
        if (VertexCount)
        {
            if (Mesh.QuantizationBounds.size() > S.QuantizationBounds.size()
                || !Same(Mesh.QuantizationBounds, std::span(S.QuantizationBounds).first(Mesh.QuantizationBounds.size())))
                return false;
            if (!Reuse) Writes.push_back({Vertices.Handle, Bytes(std::span(&Layout, 1))});
            // A paint-only edit updates just the affected channel blocks.
            // Reuse of position, basis and texture-coordinate blocks is independent.
            Diff(Vertices, Bytes(ChannelHeader),
                Reuse ? Bytes(Previous->ChannelHeader) : std::span<const std::byte>{}, Layout.Channels() * Word);
            Diff(Vertices, Bytes(Mesh.Channels.Words()),
                Reuse && Previous->ChannelHeader.size() == ChannelHeader.size()
                    ? Bytes(PriorMesh.Channels.Words()) : std::span<const std::byte>{},
                (std::uint64_t{Layout.Channels()} + ChannelHeader.size()) * Word);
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
                const bool WriteChannels = !Chunk.Packed.Channels.empty()
                    && (WriteVertices || Window.ChannelBase != Prior[Cursor].ChannelBase
                        || Previous->ChannelHeader.size() + PriorMesh.Channels.Words().size()
                            != ChannelHeader.size() + PrefixWords);
                if (WriteVertices) Upload(Chunk.Packed, Window.VertexBase, nullptr);
                if (WriteChannels)
                {
                    const auto Offset = std::uint64_t{Layout.Channels()} + ChannelHeader.size()
                        + PrefixWords + Window.ChannelBase;
                    Writes.push_back({Vertices.Handle, Bytes(Chunk.Packed.Channels.Words()), Offset * Word});
                }
                if (WriteIndices)
                    Writes.push_back({Indices.Handle, Bytes(Chunk.Indices), Window.IndexBase * sizeof(std::uint32_t)});
                if (WriteVertices || WriteIndices || WriteChannels) ++Stats.GeometryUploadWindows;
            }
        }
        if ((Instances && !AddRows(&FResident::Objects, "GPUDriven.Objects", ObjectRows(),
                    Previous ? Previous->ObjectRows() : ObjectRows(), Stats.ObjectRowsCompared))
            || !Add(&FResident::SkinVertices, "GPUDriven.SkinVertices", U::Vertex,
                    Mesh.SkinVertices, PriorMesh.SkinVertices)
            || !Allocate(&FResident::SkinChannels, "GPUDriven.SkinChannels", U::Storage,
                         (SkinHeader.size() + Mesh.SkinChannels.Words().size()) * Word, [&]{
                             return Same(SkinHeader,Previous->SkinHeader)
                                 && Same(Mesh.SkinChannels.Words(),PriorMesh.SkinChannels.Words()); })
            || !AddRows(&FResident::Candidates, "GPUDriven.Candidates", S.Candidates, Old.Candidates, Stats.CandidateRowsCompared)
            || (!UnsortedRuns.empty() && !Add(&FResident::TransparentIDs, "Translucency.CandidateIDs", U::Storage,
                    Transparent, Previous ? Previous->Transparent : Transparent))
            || !Add(&FResident::Windows, "GPUDriven.Windows", U::Storage, Ranges, Previous ? Previous->Ranges : Ranges))
            return false;
        Diff(SkinChannels, Bytes(SkinHeader), Previous ? Bytes(Previous->SkinHeader) : std::span<const std::byte>{});
        Diff(SkinChannels, Bytes(Mesh.SkinChannels.Words()),
            Previous && Previous->SkinHeader.size() == SkinHeader.size()
                ? Bytes(PriorMesh.SkinChannels.Words()) : std::span<const std::byte>{},
            SkinHeader.size() * Word);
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
                Bytes(MaterialRows).size()+Remap.size_bytes(), []{return true;})) return false;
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
        return Transfer.Prepare(RHI,Buffers(),Writes,DeviceTables && Published && Previous && Previous->DeviceTables);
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
    if (View.Operations.empty() && View.GeometryHistoryKey) return false;
    const auto Finite = [](float V) { return std::isfinite(V); };
    if (!std::isfinite(View.LodScale) || View.LodScale <= 0) return false;
    if (!View.Scene || !View.Scene->Snapshot || !std::ranges::all_of(View.ViewProjection, Finite)
        || !std::ranges::all_of(View.MaterialEye(), Finite) || !Finite(View.MaterialTime)
        || !std::ranges::all_of(View.Sun, Finite) || View.Sun[3] < 0 || View.Sun[3] > 1) return false;
    if (View.Scene->bRequiresVirtualCut != (View.VirtualGeometry != nullptr)) return false;
    const auto& L = View.Sun;
    return L[3] == 0 || std::abs(L[0]*L[0] + L[1]*L[1] + L[2]*L[2] - 1) < .001f;
}

// The resident tables can have readers in other flight slots. Every writer
// receives a distinct target. Only the final full-capacity versions reach
// selection, direct raster, visibility, resolve and depth captures.
bool GenerateGeometry(const FRenderFrameContext& Context, const FView& View, bool CpuOrder,
                      const std::shared_ptr<FResident>& Pool, Private::FGeometryRangeCache& Cache,
                      FGeometryStreams& Streams, FSceneUploadStats& Stats)
{
    if (View.VirtualGeometry) return false; // Virtual page windows have separate owners.
    auto& Graph = Context.Builder;
    bool First = true;
    for (const auto* Op : View.Operations)
    {
        if (!Op) return false;
        const auto Mask = static_cast<std::uint32_t>(Op->Outputs());
        if (!Mask || (Mask & ~15u)) return false;
        const auto Writes = [Mask](EGeometryStream S) { return (Mask & static_cast<std::uint32_t>(S)) != 0; };
        // The CPU ordering and spatial nodes use the original centres.
        // Flat culling and device ordering consume the updated candidates.
        if (Writes(EGeometryStream::Candidates) && (CpuOrder || View.Hierarchy) && !Op->PreservesBounds()) return false;
        if (Writes(EGeometryStream::Objects) && Pool->DeformedBlends && !Op->PreservesFixedObjects()) return false;
        const auto Ranges = Op->WriteRanges();
        const bool Compact = Ranges != FGeometryWriteRanges{};
        const auto Valid = [&](EGeometryStream Field, FGeometryRowRange R, std::uint32_t Count)
        {
            return !Writes(Field) ? R == FGeometryRowRange{} :
                R.Count && R.First < Count && R.Count <= Count-R.First;
        };
        if (Compact && (!First || (Mask & ~3u)
            || !Valid(EGeometryStream::Objects, Ranges.Objects, Streams.ObjectCount)
            || !Valid(EGeometryStream::Candidates, Ranges.Candidates, Streams.CandidateCount))) return false;
        if (First && !Compact && !Cache.Retire(Graph)) return false;
        First = false;
        const auto InputWrites = [&]
        {
            return std::array{Graph.GetBufferWrites(Streams.Objects).PassCount,
                Graph.GetBufferWrites(Streams.Candidates).PassCount, Graph.GetBufferWrites(Streams.Vertices).PassCount,
                Graph.GetBufferWrites(Streams.Indices).PassCount};
        };
        const auto Before = InputWrites();
        auto Next = Streams;
        const auto Allocate = [&](EGeometryStream Field, FRDGBufferHandle& Target, std::string_view Name)
        {
            if (!Writes(Field)) return true;
            auto Size = Graph.GetBufferSize(Target);
            if (Compact && Field == EGeometryStream::Objects)
            {
                Next.ObjectCount = Ranges.Objects.Count;
                Size = sizeof(FVertexObjectData) * Next.ObjectCount;
            }
            if (Compact && Field == EGeometryStream::Candidates)
            {
                Next.CandidateCount = Ranges.Candidates.Count;
                Size = sizeof(FCandidate) * Next.CandidateCount;
            }
            if (!Size || !Context.Budget.ReserveBytes(Size)) return false;
            const auto Usage = U::Storage | (Compact ? U::TransferSrc :
                Field == EGeometryStream::Indices ? U::Index : U::None);
            Target = Graph.CreateTransientBuffer({Size, Usage, ERHIMemoryUsage::GpuOnly, Name});
            Stats.GeneratedBytes += Size;
            return Target.IsValid();
        };
        if (!Allocate(EGeometryStream::Objects, Next.Objects, "GPUDriven.GeneratedObjects")
            || !Allocate(EGeometryStream::Candidates, Next.Candidates, "GPUDriven.GeneratedCandidates")
            || !Allocate(EGeometryStream::Vertices, Next.Vertices, "GPUDriven.GeneratedVertices")
            || !Allocate(EGeometryStream::Indices, Next.Indices, "GPUDriven.GeneratedIndices")
            || !Op->Record(Context, Streams, Next) || Before != InputWrites()) return false;
        for (const auto& [Field, Target] : {std::pair{EGeometryStream::Objects, Next.Objects},
            {EGeometryStream::Candidates, Next.Candidates}, {EGeometryStream::Vertices, Next.Vertices},
            {EGeometryStream::Indices, Next.Indices}})
            if (Writes(Field) && !Graph.GetBufferWrites(Target).WriteFirst) return false;
        if (Compact && !Cache.Merge(Context, View, Pool, Ranges, Streams, Next, Stats)) return false;
        Streams = Next;
    }
    return true;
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
    FPreparedMaterialResources Extra;
    std::variant<TRDGPassInputs<FQuantizedVertexParameters>, TRDGPassInputs<FSkinSurfaceVertexParameters>,
                 TRDGPassInputs<FSkinDepthParameters>, TRDGPassInputs<FSkinClipParameters>,
                 TRDGPassInputs<FQuantizedSplineParameters>, TRDGPassInputs<FLandscapeVertexParameters>> Geometry;
};

bool DrawDirect(const FRenderFrameContext& Context, const FView& View, std::size_t ViewIndex, const FPrograms& Programs,
                const FInputs& Resources, const FOutput& Output, const FRDGRenderTargetBindingSlots& Targets,
                const FResident& Pool, std::uint32_t BlendMask,
                std::span<const Private::FTransparentRun> Runs = {}, FRDGBufferHandle Motion = {},
                float PreviousMaterialTime = 0)
{
    auto& Graph = Context.Builder;
    const auto& Scene = *View.Scene;
    const bool Translucent = BlendMask == TranslucentMask;
    const auto Use = View.Purpose(ViewIndex);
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
        else
        {
            for (const auto Index : BlendMask == MaskedMask ? Pool.MaskImages : Pool.DisplacementImages)
                if (!Pass.ReadTexture(Resources.Textures[Index])) return {};
        }

        FHeightTable Heights;
        for (const auto& Source : View.Heights)
            if (!Source.Heightmap.IsValid() || !Heights.emplace(Source.Heightmap, FHeightBinding{&Source}).second)
                return {};
        // Program runs may split a single batch or revisit it in alpha order.
        // Upload each deforming batch only once per pass.
        struct FDeformation { FRDGBufferHandle Object, Current, Previous; };
        std::unordered_map<std::uint32_t, FDeformation> Deformations;
        std::vector<FDraw> Draws;
        const auto RunCount = Translucent ? Runs.size() : Pool.Direct.size();
        Draws.reserve(RunCount);
        // Sparse cache: many deformed objects can use the same executable.
        std::unordered_map<std::uint64_t,FRHIPipelineHandle> Pipelines;
        for (std::uint32_t I=0; I<RunCount; ++I)
        {
            if (Translucent)
            {
                if (!(Runs[I].Layers.For(Use) & View.VisibilityMask)) continue;
            }
            else
            {
                const auto& Run=Pool.Direct[I];
                const auto Layers=((BlendMask & OpaqueMask) ? Run.OpaqueLayers.For(Use) : 0u)
                    | ((BlendMask & MaskedMask) ? Run.MaskedLayers.For(Use) : 0u);
                if (!(Layers & View.VisibilityMask)) continue;
            }
            const auto BatchIndex=Translucent ? Runs[I].Batch : Pool.Direct[I].Batch;
            const auto Program=Translucent ? Runs[I].Program : Pool.Direct[I].Program;
            const auto& Batch=Scene.Batches[BatchIndex];
            if (BlendMask == OpaqueMask && View.Visibility && Batch.Geometry == EGeometry::Rigid) continue;
            const auto Path = !View.DepthOnly ? EDepthPath::Position
                : BlendMask == MaskedMask ? EDepthPath::Masked
                : Programs.Displaced(Program) ? EDepthPath::Displaced : EDepthPath::Position;
            const bool Clip = Path != EDepthPath::Position;
            const auto Key=std::uint64_t{Program}*8+static_cast<unsigned>(Batch.Geometry)+(Clip ? 4u : 0u);
            auto& PSO=Pipelines[Key];
            if (!PSO.IsValid()) PSO=Programs.Pipeline(Program,Batch.Geometry,Target,
                Depth.ReverseZ ? ERHICompareOp::Greater : ERHICompareOp::Less, Path, Translucent);
            if (!PSO.IsValid()) return {};
            const auto& Binding=Programs.Bindings(Program,Batch.Geometry,View.DepthOnly!=nullptr,Path,Translucent);
            auto Extra=PrepareMaterialResources(Graph,Pass,Binding,View.Resources,Targets);
            if (!Extra) return {};
            const auto Fields = Binding.GetParameterBindings();
            if (Fields.size() != (Motion.IsValid() ? 6u : 5u)) return {};
            const auto Emit = [&](const auto& Factory, auto Values)
            {
                auto Inputs = Binding.PrepareGeometry(Graph, Pass, Factory, Values);
                if (!Inputs) return false;
                Draws.push_back({PSO, Binding.MaterialGlobalsUboSlot, Binding.MaterialParamSsboSlot,
                    Fields[4].Slot, Motion.IsValid() ? Fields[5].Slot : 0u,
                    Translucent ? Runs[I].First : Pool.Direct[I].First,
                    Translucent ? Runs[I].Count : Pool.Direct[I].Count,
                    Translucent ? BatchIndex : Pool.Direct[I].Counter, std::move(*Extra),std::move(*Inputs)});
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
                auto [Entry, New] = Deformations.try_emplace(BatchIndex);
                auto& [Object, Bones, Previous] = Entry->second;
                const bool HasChannels = !Pool.Geometry().SkinChannels.empty();
                if (New)
                {
                    auto Data = Pool.ObjectRows()[Batch.ObjectIndex];
                    Data.Padding[0] = HasChannels ? 1u : 0u;
                    Object = Uniform(Graph, Data);
                    Bones = Palette(Batch.Bones);
                    if (!View.DepthOnly)
                    {
                        const auto& Prior = Pool.PreviousBatch(BatchIndex);
                        if (Prior.Bones.size() != Batch.Bones.size()) return {};
                        Previous = &Prior == &Batch ? Bones : Palette(Prior.Bones);
                    }
                }
                // An empty directory makes the binding unreachable. Bind an
                // existing read-only buffer without inventing dummy geometry.
                const auto Channels = HasChannels ? Resources.SkinChannels : Bones;
                if (View.DepthOnly)
                {
                    FSkinDepthParameters P{Resources.SkinVertices, Resources.Indices, Object, Bones};
                    if (Programs.SkinWithoutUV(Program,Batch.Geometry,Path))
                    {
                        if (!Emit(TSkinDepthFactory<true,false>{}, FSkinClipParameters{P,Channels})) return {};
                    }
                    else if (!(Clip ? Emit(TSkinDepthFactory<true>{}, FSkinClipParameters{P,Channels})
                               : Emit(TSkinDepthFactory<false>{}, P))) return {};
                }
                else
                {
                    if (!Emit(FSkinSurfaceVertexFactory{}, FSkinSurfaceVertexParameters{
                        {Resources.SkinVertices, Resources.Indices, Object, Bones, Previous},
                        Channels})) return {};
                }
                break;
            }
            case EGeometry::Spline:
            {
                auto [Entry, New] = Deformations.try_emplace(BatchIndex);
                auto& D = Entry->second;
                if (New)
                {
                    D.Object = Uniform(Graph, Pool.ObjectRows()[Batch.ObjectIndex]);
                    auto Spline = Batch.Spline;
                    Spline.Previous = Pool.PreviousBatch(BatchIndex).Spline.Current;
                    D.Current = Uniform(Graph, Spline);
                }
                FQuantizedSplineParameters P{Resources.Vertices, Resources.Indices, D.Object, D.Current};
                if (!EmitGeometry(TQuantizedSplineFactory<>{}, TQuantizedSplineFactory<DepthFetch<false>>{},
                                  TQuantizedSplineFactory<DepthFetch<true>>{}, P)) return {};
                break;
            }
            case EGeometry::Landscape:
            {
                auto [Entry, New] = Deformations.try_emplace(BatchIndex);
                if (New)
                {
                    auto Tile = Batch.Tile;
                    Tile.Object = Pool.ObjectRows()[Batch.ObjectIndex];
                    Entry->second.Current = Uniform(Graph, Tile);
                }
                FLandscapeVertexParameters P{Resources.Indices, FindHeight(Graph, Heights, Batch), Entry->second.Current};
                if (!EmitGeometry(FLandscapeVertexFactory{}, TLandscapeDepthFactory<false>{},
                                  TLandscapeDepthFactory<true>{}, P)) return {};
                break;
            }
            }
        }
        return [Draws = std::move(Draws), Depth, Globals = Resources.Globals, Table = Resources.Table,
                Indirect = Output.Commands, CountBuffer = Output.Counts, Visible = Output.Visible, Translucent, Motion,
                Push = FPassParameters{View.ViewProjection, Sun,
                    {View.MaterialTime,Motion.IsValid() ? PreviousMaterialTime : View.MaterialTime,float(Context.TargetExtent.Width),float(Context.TargetExtent.Height)},
                    View.MaterialEye()}](const FRDGPassContext& Ctx)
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
                Draw.Extra.Bind(Ctx);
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
                            std::size_t ViewIndex)
    {
        if (!Shared->Resources || !Images.SceneColor.Texture.IsValid()
            || Images.DisplayColor.Texture.IsValid() || Images.OutputColor.Texture.IsValid()
            || !Images.SceneDepth.ReverseZ || View.Scene != Shared->Pool->Scene) return false;
        const auto Color = Images.SceneColor.Texture;
        const auto Desc = Context.Builder.GetTextureDesc(Color);
        if (!Desc || !IsSampledViewColor(*Desc, Context.TargetExtent, Images.SceneColor.Alpha)
            || Desc->Format != ERHIFormat::R16G16B16A16_SFloat || !HasFlag(Desc->Usage, T::ColorAttachment)
            || Images.SceneColor.Alpha != ERenderAlpha::Opaque || Color == Images.GBuffer.BaseColorMetallic
            || Color == Images.GBuffer.NormalRoughness || Color == Images.GBuffer.SurfaceData
            || std::ranges::find(Images.GBuffer.Attributes,Color) != Images.GBuffer.Attributes.end()) return false;
        const auto& Pool = *Shared->Pool;
        if ((Pool.TransparentLayers.For(View.Purpose(ViewIndex)) & View.VisibilityMask) == 0u) return true;
        const auto& Source = Shared->Inputs;
        auto& Graph = Context.Builder;
        std::vector<Private::FTransparentRun> SortedRuns;
        std::span<const Private::FTransparentRun> Runs = Pool.UnsortedRuns;
        auto Count = static_cast<std::uint32_t>(Pool.Transparent.size());
        FRDGBufferHandle Indices;
        if (Shared->Programs->Transparency()->Sorted)
        {
            std::vector<std::uint32_t> Order;
            if (!Private::OrderTranslucency(View, ViewIndex, Pool.Transparent, Shared->Programs->ProgramIds(), Order, SortedRuns)) return false;
            if (Order.empty()) return true;
            Runs = SortedRuns;
            Count = static_cast<std::uint32_t>(Order.size());
            Stats.Sorted += Count;
            const auto Bytes = std::as_bytes(std::span(Order));
            if (View.TranslucentOrder && !Context.Budget.ReserveBytes(2ull*Bytes.size())) return false;
            Indices = Graph.CreateTransientBuffer({Bytes.size(), U::Storage, ERHIMemoryUsage::CpuToGpu,
                "Translucency.Order"}, Bytes);
            if (View.TranslucentOrder)
            {
                if (!Indices.IsValid()) return false;
                const FOrderInputs Inputs{View.ViewProjection, Shared->Resources->Objects, Source.Candidates, Indices, Count};
                const auto Sorted = Graph.CreateTransientBuffer({Bytes.size(), U::Storage, ERHIMemoryUsage::GpuOnly,
                    "Translucency.DeviceOrder"});
                const auto Writes = [&]
                {
                    return std::array{Graph.GetBufferWrites(Inputs.Objects).PassCount,
                        Graph.GetBufferWrites(Inputs.Candidates).PassCount, Graph.GetBufferWrites(Indices).PassCount};
                };
                const auto Before = Writes();
                if (!Sorted.IsValid() || !View.TranslucentOrder->Record(Context,Inputs,Sorted)
                    || Writes()!=Before || !Graph.GetBufferWrites(Sorted).WriteFirst) return false;
                Indices = Sorted;
            }
        }
        else Indices = Pool.TransparentIDs.Import(Graph);
        if (!Indices.IsValid() || Runs.empty()) return false;
        FOutput Work{};
        if (!Selection->Backend->Compact(Context, View, ViewIndex, Source.Candidates, Source.Rows,
                Indices, Count, Geometry, Work)) return false;
        FRDGRenderTargetBindingSlots Targets{};
        if (!Composite.Begin(Context, Images.SceneColor, Targets)) return false;
        Targets.DepthStencil = {Images.SceneDepth.Texture, ERHILoadOp::Load, ERHIStoreOp::Store};
        Targets.DepthStencil.ReadOnly = true;
        if (!DrawDirect(Context, View, ViewIndex, *Shared->Programs, *Shared->Resources, Work, Targets, Pool, TranslucentMask, Runs)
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
    std::uint64_t PreviousGraphId = 0;
    bool RejectGeometryHistory = false;
    float PreviousMaterialTime = 0;
};
} // namespace

struct FGeometryBackend::FState
{
    std::vector<FSurface> Surfaces;
    FRenderRequirements ConfigRequirements{};
    const Translucency::FPass* TranslucentPass{};
    bool bResolve{}, bVelocity{};
    bool OrderedHistory{};
    MaterialLighting::FModels Models{};
    std::string AttachError;
    FPrograms Programs;
    IRHIResources* Device = nullptr;
    std::vector<std::shared_ptr<FResident>> Slots;
    Private::FGeometryPins Pins;
    Private::FGeometryRangeCache Ranges;
    struct FSubmittedScene
    {
        FRDGSubmissionTicket Ticket;
        std::shared_ptr<const FScene> Scene;
        float MaterialTime = 0;
        bool Generated = false;
        std::uint64_t GeometryHistoryKey = 0;
        std::uint32_t Width{}, Height{};
    };
    FSubmittedScene Accepted;
    std::deque<FSubmittedScene> Candidates;

    // Graph ids identify projections, not ordering across slots. Consume the
    // driver's actual submission order and never advance on a rejected graph.
    bool ConfirmScenes() noexcept
    {
        // Do not let an earlier asynchronous submission hide a cancelled
        // tail or a second draft that could execute out of declaration order.
        while (!Candidates.empty() && !Candidates.back().Ticket.IsScheduled())
        {
            if (Candidates.back().Ticket.GetStatus() == ERDGSubmitStatus::Pending) return false;
            Candidates.pop_back();
        }
        while (!Candidates.empty())
        {
            auto& Next = Candidates.front();
            const auto Status = Next.Ticket.GetStatus();
            if (Status == ERDGSubmitStatus::Pending) break;
            if (Status == ERDGSubmitStatus::Accepted) Accepted = std::move(Next);
            Candidates.pop_front();
        }
        return true;
    }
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
        const auto Base = bVelocity && Accepted.Scene != View.Scene ? Accepted.Scene : nullptr;
        const auto Matches = [&](const auto& Entry)
        {
            return Entry && Entry->Scene == View.Scene && Entry->MotionBase == Base && Entry->Tree == View.Hierarchy
                && Entry->Nano == Nano && Entry->DeviceTables == (View.Residency.bDeviceHierarchyTables && View.Hierarchy && !Nano);
        };
        const bool Reserve = View.Residency.bReserveInstanceTables && !View.Hierarchy && !Nano
            && View.Scene->SharesRigidLayout(*View.Scene);
        if (Matches(Slots[Index]) && (!Reserve || (Slots[Index].use_count()==1 && Slots[Index]->PrivateTables())))
        {
            if (!Slots[Index]->AdmitResidency(View.Residency, Context.Budget)) return {};
            Slots[Index]->DescribeResidency(Stats);
            return Slots[Index];
        }

        std::shared_ptr<FResident> Resources;
        std::vector<FRHIHostBufferWrite> Writes;
        FResident* Previous = nullptr;
        // Mutable streaming cuts use a separate high-water allocation per
        // flight slot. Sharing those would force a full copy at every change.
        if (!Reserve && (!Nano || !Nano->BaseScene))
            for (const auto& Entry : Slots)
                if (Matches(Entry)) { Resources = Entry; break; }
        if (!Resources)
        {
            Resources = std::make_shared<FResident>();
            Resources->Scene = View.Scene;
            Resources->MotionBase = Base;
            if (Base && !ResolveObjectHistory(*View.Scene, Base.get(), Resources->MotionObjects,
                    &Resources->PriorBatches, Stats.HistoryRowsCompared)) return {};
            Resources->Tree = View.Hierarchy;
            Resources->Nano = Nano;
            // Only the driver reads or writes Slots. A shared entry is immutable.
            auto* Source = Slots[Index].get();
            // A cold slot can borrow another slot's admitted rigid draw
            // plan. It never inherits that slot's motion or writable tables.
            if (Reserve && (!Source || !Source->ReusableLayout(*View.Scene)))
                for (const auto& Entry : Slots)
                    if (Entry && Entry->ReusableLayout(*View.Scene)) { Source = Entry.get(); break; }
            if (Source == Slots[Index].get() && Slots[Index].use_count() == 1) Previous = Source;
            if (!Resources->Plan(*Device, Context.Caps->Raw, Programs, Surfaces, Source,
                    Previous != nullptr, View.Residency, Context.Budget, Writes, Stats)) return {};
        }
        else if (!Resources->AdmitResidency(View.Residency, Context.Budget)) return {};
        Resources->DescribeResidency(Stats);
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
        const auto ValidOrder = [&](const FView& V)
        {
            return !V.TranslucentOrder || (!V.DepthOnly && TranslucentPass && TranslucentPass->Sorted);
        };
        if (!ValidOrder(View)) return false;
        const bool Generated = !View.Operations.empty();
        if (Generated && S.Batches.empty()) return false;
        if (!Generated && !Ranges.Retire(Graph)) return false;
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
            if (X && Y && (X->Current() == Y->Current() || X->Current() == Y->Previous()
                || Y->Current() == X->Previous())) return true;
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
                if (!ValidOrder(Capture)) return false;
                if (!Capture.Operations.empty() && (Capture.GeometryHistoryKey != View.GeometryHistoryKey
                    || !std::ranges::equal(Capture.Operations, View.Operations))) return false;
                if (Conflicts(Capture.DepthOnly, View.DepthOnly) || !ValidView(Capture) || Capture.Scene != View.Scene || SharesWrites(Capture, View)
                    || std::bit_cast<std::uint32_t>(Capture.MaterialTime) != std::bit_cast<std::uint32_t>(View.MaterialTime)
                    || (Capture.Hierarchy && Capture.Hierarchy != View.Hierarchy)
                    || (Capture.VirtualGeometry && Capture.VirtualGeometry->Packet != View.VirtualGeometry->Packet))
                    return false;
                for (const auto& Prior : Captures->Views.first(I))
                    if (SharesWrites(Prior, Capture) || Conflicts(Prior.DepthOnly, Capture.DepthOnly)) return false;
            }
        }
        if (bVelocity && !ConfirmScenes()) return false;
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
            // Host writes include any staging payload. Do not double charge
            // the subsequent device copy or a second view of this scene.
            Context.Budget.Charge(Stats.ResidentUploadBytes);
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
        if (bVelocity)
        {
            Raster.Motion.resize(Count + 1);
            const bool Matched = Generated == Accepted.Generated && (!Generated
                || (View.GeometryHistoryKey && View.GeometryHistoryKey == Accepted.GeometryHistoryKey));
            Raster.PreviousGraphId = Matched ? Accepted.Ticket.GraphId : 0;
            Raster.RejectGeometryHistory = !Matched;
            Raster.PreviousMaterialTime = Accepted.Scene ? Accepted.MaterialTime : View.MaterialTime;
        }
        Raster.Pool = Pool.get();
        Raster.Programs = &Programs;
        if (Pool)
        {
            Requests.Blends = Pool->Blends;
            Requests.Candidates = Pool->Candidates.Import(Graph);
            Requests.Windows = Pool->Windows.Import(Graph);
            Requests.ExtraCommands=Pool->ExtraCommands;
            Requests.ExtraCounters=Pool->ExtraCounters;
            Requests.DeformedBlends=Pool->DeformedBlends;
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
            if (Generated)
            {
                FGeometryStreams Streams{Resources.Objects, Requests.Candidates, Resources.Vertices, Resources.Indices,
                    static_cast<std::uint32_t>(S.Objects.size()), static_cast<std::uint32_t>(S.Candidates.size()),
                    static_cast<std::uint32_t>(S.Vertices.size()), static_cast<std::uint32_t>(S.Indices.size()),
                    Raster.PreviousGraphId};
                bool CpuOrder = false;
                if (!Pool->Transparent.empty() && TranslucentPass && TranslucentPass->Sorted)
                {
                    const auto NeedsCentres = [&](const FView& V, std::size_t Index)
                    {
                        return !V.DepthOnly && !V.TranslucentOrder
                            && (Pool->TransparentLayers.For(V.Purpose(Index)) & V.VisibilityMask) != 0u;
                    };
                    CpuOrder = NeedsCentres(View,0);
                    for (std::size_t I=0; !CpuOrder && I<Count; ++I)
                        CpuOrder = NeedsCentres(Captures->Views[I],I+1);
                }
                if (!GenerateGeometry(Context, View, CpuOrder, Pool, Ranges, Streams, Main.Uploads)) return false;
                Requests.Candidates = Streams.Candidates;
                Resources.Objects = Streams.Objects;
                Resources.Vertices = Streams.Vertices;
                Resources.Indices = Streams.Indices;
            }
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
        if (bVelocity)
        {
            Candidates.push_back({Graph.SubmissionTicket(),View.Scene,View.MaterialTime,
                Generated,View.GeometryHistoryKey,Context.TargetExtent.Width,Context.TargetExtent.Height});
        }
        return true;
    }

    bool PrepareView(const FRenderFrameContext& Context, const FView& View, FRasterInputs& Raster,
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
                if (!View.Occlusion->Import(Graph, Extent, Output.Pyramid, Previous)) return false;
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
                struct FMotionView
                {
                    FShaderMatrix4 Stable, Previous;
                    std::array<std::uint32_t,4> Selection;
                };
                static_assert(sizeof(FMotionView)==9*16);
                // A skipped capture can reference an older camera than the last
                // accepted object pose. No object layer may reuse that pair.
                const bool Stale = Raster.RejectGeometryHistory || (Projection->HasHistory && (!Projection->PreviousGraphId
                    || Projection->PreviousGraphId != Raster.PreviousGraphId));
                FShaderFloat2 Phase{};
                if (OrderedHistory)
                {
                    // The camera's history follows its identity across capture reordering.
                    // The geometry submission proves correspondence and sampling grid only.
                    if (!std::ranges::all_of(Projection->JitterUV,Finite)
                        || !std::ranges::all_of(Projection->PreviousJitterUV,Finite)) return false;
                    if (Projection->HasHistory && Accepted.Width==Extent.Width && Accepted.Height==Extent.Height)
                        Phase=Projection->PreviousJitterUV;
                    else Phase.fill(std::numeric_limits<float>::infinity());
                }
                Raster.Motion[Index] = Uniform(Graph, FMotionView{Projection->StableViewProjection,
                    Projection->PreviousViewProjection, {static_cast<std::uint32_t>(View.Purpose(Index)),
                        Stale ? 0u : View.VisibilityMask,std::bit_cast<std::uint32_t>(Phase[0]),
                        std::bit_cast<std::uint32_t>(Phase[1])}});
                if (!Raster.Motion[Index].IsValid()) return false;
                Images.Velocity.Texture = Graph.CreateTransientTexture({Extent.Width,Extent.Height,1,
                    ERHIFormat::R16G16B16A16_SFloat, T::ColorAttachment | T::Sampled | T::TransferSrc,
                    "GPUDriven.Velocity"});
                Targets[3] = {Images.Velocity.Texture, ERHILoadOp::Clear, ERHIStoreOp::Store, {0,0,0,0}};
            }
            Targets[2] = {Images.GBuffer.SurfaceData, ERHILoadOp::Clear, ERHIStoreOp::Store, {0,0,0,0}};
            const auto Signature = Raster.Programs->ShadingSignature();
            Images.GBuffer.ShadingSignature = {Signature.High, Signature.Low};
            const auto First = Raster.Motion.empty() ? 3u : 4u;
            for (std::uint32_t I = 0; I < Raster.Programs->PayloadCount(); ++I)
            {
                const auto Attribute = MakeTarget("GPUDriven.ModelAttributes");
                if (!Attribute.IsValid()) return false;
                Images.GBuffer.Attributes[I] = Attribute;
                Targets[First + I] = {Attribute, ERHILoadOp::Clear, ERHIStoreOp::Store, {0,0,0,0}};
            }
            Targets.DepthStencil = {Images.SceneDepth.Texture, ERHILoadOp::Clear, ERHIStoreOp::Store, 0.f};
        }
        Input = {&View, Extent, Previous, View.Visibility && Raster.Pool && Raster.Pool->MaxRigidCorners};
        return true;
    }
};

FGeometryBackend::FGeometryBackend(std::vector<FSurface> Surfaces, FRenderRequirements Requirements,
    const Translucency::FPass* Transparency, bool Resolve, bool Velocity, MaterialLighting::FModels Models)
    : State(std::make_unique<FState>())
{
    State->ConfigRequirements = Requirements;
    State->TranslucentPass = Transparency;
    State->bResolve = Resolve;
    State->bVelocity = Velocity;
    State->OrderedHistory = Velocity && std::ranges::any_of(Surfaces,[](const FSurface& S)
    {
        return S.Program.Silhouette.Coverage.find("OrderedCoverage") != std::string::npos;
    });
    State->Models = Models;
    State->Surfaces = std::move(Surfaces);
    auto& R = State->ConfigRequirements;
    // Slots can be sparse. The packed material slot mask excludes the invalid
    // sentinel and bounds the addition. Malformed images fail surface validation.
    const auto RequireImage = [&R](const FSurfaceImage& Image)
    {
        if (!Image.Texture.IsValid() || Image.BindlessIndex > FMaterialTextureRef::KSlotMask) return;
        R.MinBindlessTextures = std::max(R.MinBindlessTextures, Image.BindlessIndex + 1u);
        R.MinTextureDimension2D = std::max({R.MinTextureDimension2D, Image.Desc.Width, Image.Desc.Height});
    };
    for (const auto& S : State->Surfaces)
    {
        for (const auto* Image : {&S.Albedo, &S.NormalMap, &S.ORM, &S.EmissionMap}) RequireImage(*Image);
        for (const auto& Image : S.Samples) RequireImage(Image);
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

bool FGeometryBackend::SetSurfaceValue(FAssetGuid Id, std::string_view Name, FVec4 Value)
{
    return State->Programs.SetSurfaceValue(Id, Name, Value);
}

bool FGeometryBackend::SetSurfaceValue(FAssetGuid Id, std::uint32_t Index, FVec4 Value)
{
    return State->Programs.SetSurfaceValue(Id, Index, Value);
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
    if (!CheckRenderRequirements(S.ConfigRequirements, *Context.Caps, &S.AttachError)) return false;
    S.Device = Context.RHI;
    S.Released = false;
    try
    {
        auto& Diagnostic = S.AttachError;
        Diagnostic.clear();
        S.Slots.resize(Context.RDG->GetSlotCount());
        if (!S.Slots.empty() && S.Programs.Initialize(Context, S.Surfaces, Diagnostic, S.TranslucentPass, S.bResolve, S.bVelocity, S.Models))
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
    const auto* View = Context.Blackboard ? Context.Blackboard->Find<FView>() : nullptr;
    if (!Context.Caps || !State->Device || !View || !ValidView(*View) || !State->Record(Context, *View))
        Context.RequestAbort();
}

void FGeometryBackend::OnDetach(const FRenderContext& Context) noexcept
{
    auto& S = *State;
    S.Candidates.clear();
    S.Accepted = {};
    S.Slots.clear();
    S.Pins = {};
    S.Ranges = {};
    S.Released = S.Programs.Release(Context);
    if (S.Released) S.Device = nullptr;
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
    S.Ranges.OnDeviceFault();
    S.Candidates.clear();
    S.Accepted = {};
    S.Slots.clear();
    S.Programs.OnDeviceFault();
    S.Device = nullptr;
}
namespace
{
void LoadAttachments(FRDGRenderTargetBindingSlots& Targets)
{
    for (auto& Target : Targets.Colors)
        if (Target.Texture.IsValid()) Target.Load = ERHILoadOp::Load;
    Targets.DepthStencil.Load = ERHILoadOp::Load;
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
        // Only declarations potentially reachable from this view may add
        // resource edges. Hardware occlusion still happens entirely on GPU.
        std::span<const std::uint32_t> Active=Pool.ActiveResolvePrograms;
        std::vector<std::uint32_t> Filtered;
        if (View.VisibilityMask!=~0u || !Pool.UniformResolveUses)
        {
            for (const auto Id : Active)
                if (Pool.ResolveLayers[Id].For(View.Purpose(Index)) & View.VisibilityMask) Filtered.push_back(Id);
            Active=Filtered;
        }
        if (!Resolve || !Resolve->Record(Context, View, Pass, {Programs.Service(), Programs.ResolvePrograms(),
            Resources.Globals, Resources.Table, Resources.Objects, Resources.Vertices, Resources.Indices,
            Resources.Textures, Late, Pool.MaxRigidCorners, Targets, Motion,
            Programs.Visibility(), Raster.SelectionRows, Pool.DisplacementImages, Active, Raster.PreviousMaterialTime})) return false;
        LoadAttachments(Targets);
        if ((Pool.DeformedBlends & OpaqueMask)
            && !DrawDirect(Context, View, Index, Programs, Resources, Pass, Targets, Pool, OpaqueMask, {}, Motion, Raster.PreviousMaterialTime)) return false;
    }
    else
    {
        const auto Mask = View.DepthOnly ? OpaqueMask : OpaqueMask | MaskedMask;
        if (!DrawDirect(Context, View, Index, Programs, Resources, Pass, Targets, Pool, Mask, {}, Motion, Raster.PreviousMaterialTime)) return false;
    }
    if (Selected.Masked.Counts.IsValid())
    {
        Targets.DepthStencil.Load = ERHILoadOp::Load;
        if (!DrawDirect(Context, View, Index, Programs, Resources, Selected.Masked, Targets, Pool, MaskedMask, {}, Motion, Raster.PreviousMaterialTime)) return false;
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
