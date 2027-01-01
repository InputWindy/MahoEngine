// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include "ShadowVertex.h"
#include <Material/MaterialTypes.h>
#include <Material/SurfaceDependencies.h>
#include <ShadowRenderFeature/SilhouetteInputs.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <vector>

namespace Maho::GPUDriven::Private
{
// Keep the RDG texture set unique even when a sample aliases a mask or
// when multiple samplers point at the same image. Bindless slots are unique
// by registration, not by texture. A slot never names two images.
struct FShadowImages
{
    using U32 = std::uint32_t;
    const FRHICapabilities& Caps;
    std::vector<FSurfaceImage>& Images;
    std::unordered_map<U32, FRHITextureHandle> Slots;
    std::unordered_map<U32, U32> Indices;

    bool Add(const FSurfaceImage& Image, U32& Id, bool Bindless)
    {
        const auto Slot = Image.BindlessIndex;
        const auto& D = Image.Desc;
        if (!Image.Texture.IsValid() || !Shadow::Detail::IsSilhouetteImage(D)) return false;
        if (Bindless)
        {
            if (!Caps.bBindless || Slot >= Caps.MaxBindlessTextures || Slot > FMaterialTextureRef::KSlotMask)
                return false;
            const auto [It, Added] = Slots.emplace(Slot, Image.Texture);
            if (!Added && It->second != Image.Texture) return false;
        }
        const auto [It, Added] = Indices.emplace(Image.Texture.Index, static_cast<U32>(Images.size()));
        Id = It->second;
        if (!Added)
        {
            const auto& Prior = Images[Id];
            return Prior.Texture == Image.Texture && Prior.Desc.Format == D.Format && Prior.Desc.Width == D.Width
                && Prior.Desc.Height == D.Height && Prior.Desc.MipLevels == D.MipLevels && Prior.Desc.Usage == D.Usage;
        }
        Images.push_back(Image);
        Images.back().Desc.DebugName = "Shadow.MaterialImage";
        return true;
    }
};

struct FShadowInputs
{
    using U32 = std::uint32_t;
    Shadow::FSilhouetteLayout Layout{};
    std::vector<U32> Materials;
    std::vector<U32> Vertices;

    bool AddMaterial(const FSurface& S, ESurfaceOutput Stages, FShadowImages& Images,
                     std::vector<U32>* Sampled = nullptr)
    {
        if (Stages != ESurfaceOutput{} && !S.Program.Supports(Stages)) return false;
        const auto Words = Layout.MaterialWords();
        if (!Words) return true;
        const auto Base = Materials.size();
        if (Words > UINT32_MAX - Base || Base + Words > Images.Caps.MaxStorageBufferRange / 4) return false;
        // Keep the original shader ABI. A skipped displacement can leave a
        // hole before a higher numbered slot that is still read by coverage.
        Materials.resize(Base + Words);
        if (Stages == ESurfaceOutput{}) return true;
        const auto Used = GetMaterialSilhouetteDependencies(S.Program.Silhouette, Stages);
        if (!Used || Used->Textures.size() > S.Program.TextureCount || Used->Textures.size() > S.Samples.size()
            || Used->Values.size() > S.Values.size()) return false;
        for (U32 I = 0; I < Used->Textures.size(); ++I)
        {
            if (!Used->Textures[I]) continue;
            U32 Image;
            if (!Images.Add(S.Samples[I], Image, true)) return false;
            Materials[Base + I] = S.Samples[I].BindlessIndex;
            if (Sampled) Sampled->push_back(Image);
        }
        for (U32 I = 0; I < Used->Values.size(); ++I)
        {
            if (!Used->Values[I]) continue;
            auto Offset = Base + Layout.Inputs.Textures + 4u * I;
            for (float F : S.Values[I])
            {
                if (!std::isfinite(F)) return false;
                Materials[Offset++] = std::bit_cast<U32>(F);
            }
        }
        return true;
    }

    bool AddVertex(const FVertexChannelStore& Channels, U32 Id)
    {
        const auto& Used = Layout.Vertex;
        const auto Write = [&](const auto& Values)
        {
            for (const float V : Values)
            {
                if (!std::isfinite(V)) return false;
                Vertices.push_back(std::bit_cast<U32>(V));
            }
            return true;
        };
        for (const U32 I : Used.UVs)
            if (!Write(Channels.ReadUV(Id, I))) return false;
        for (const U32 I : Used.Colors)
            if (!Write(Channels.ReadColor(Id, I))) return false;
        for (const U32 I : Used.Data)
            if (!Write(Channels.ReadData(Id, I))) return false;
        return true;
    }

    bool AddVertex(const FScene& Scene, const FCandidate& C, U32 Local)
    {
        static const FVertexChannelStore TileDefaults{};
        const auto Type = Scene.Batches[C.Batch].Geometry;
        const auto& Store = Type == EGeometry::Landscape ? TileDefaults :
            (Type == EGeometry::Skin ? Scene.SkinChannels : Scene.Channels);
        if (Local > UINT32_MAX - C.Draw.VertexOffset) return false;
        return AddVertex(Store, C.Draw.VertexOffset + Local);
    }
};

// Every section of an object uses the same diameter. Authored thresholds
// refer to a 1024-pixel view. A zero upper endpoint means unbounded.
struct FShadowSection
{
    const FCandidate* Candidate;
    std::uint32_t CandidateIndex;
    float MinTexel = 0, MaxTexel = 0;
    bool Programmed = false;
    bool DisableDisplacement = false;
};

// One material row may serve both displaced and stationary objects.
// Collect the union before the first row is packed, independent of draw order.
inline void IncludeShadowStages(std::span<const FShadowSection> Sections, std::span<const FSurface> Surfaces,
                                std::vector<ESurfaceOutput>& Stages)
{
    Stages.resize(Surfaces.size());
    for (const auto& Section : Sections)
    {
        if (!Section.Programmed) continue;
        const auto Row = Section.Candidate->Draw.MaterialIndex;
        const auto& Silhouette = Surfaces[Row].Program.Silhouette;
        if (!Silhouette.Coverage.empty()) Stages[Row] = Stages[Row] | ESurfaceOutput::Coverage;
        if (!Section.DisableDisplacement && !Silhouette.WorldPositionOffset.empty())
            Stages[Row] = Stages[Row] | ESurfaceOutput::Position;
    }
}

inline bool SelectShadowSections(const FShadowScene& Input, std::vector<FShadowSection>& Selected,
                                 FMaterialSilhouettes& Silhouettes, std::string& Error, std::size_t Begin = 0,
                                 std::vector<std::uint32_t>* Programs = nullptr)
{
    const auto Fail = [&](const char* Reason) { Error = Reason; return false; };
    const auto& Scene = Input.Scene;
    const auto Rows = Input.Surfaces;
    constexpr auto Largest = std::numeric_limits<float>::max();
    if (Scene.bRequiresVirtualCut) return Fail("Use the source scene before a camera-specific virtual cut");
    if (Rows.size() > UINT32_MAX || Scene.Candidates.size() > UINT32_MAX
        || Scene.Objects.size() > UINT32_MAX || Scene.VertexDomains.size() != Scene.Vertices.size()
        || Scene.QuantizationBounds.size() > std::size_t{UINT16_MAX} + 1
        || !std::ranges::equal(Scene.Materials, Rows, {}, std::identity{}, &FSurface::Material))
        return Fail("Invalid shadow surface or geometry table");
    // Keep a stable program table across masks. Independent shadow shaders
    // have no object stream, so exclude instance coverage from their GLSL
    // even when another, programmable caster uses the same material table.
    std::vector<bool> InstanceCoverage;
    if (Programs) Programs->resize(Rows.size());
    for (std::size_t I = 0; I < Rows.size(); ++I)
    {
        const auto& Program = Rows[I].Program.Silhouette;
        if (!Program.Coverage.empty() && Program.Inputs().InstanceWord)
        {
            if (!Program.IsValid()) return Fail("Invalid shadow silhouette expression");
            if (InstanceCoverage.empty()) InstanceCoverage.resize(Rows.size());
            InstanceCoverage[I] = true;
            continue;
        }
        const auto Id = Silhouettes.Add(Program);
        if (Id == UINT32_MAX) return Fail("Invalid shadow silhouette expression");
        if (Programs) (*Programs)[I] = Id;
    }
    if (!Input.Mask) return true;

    // Begin is an already validated, unchanged rigid range. No object
    // may contribute sections on both sides of the boundary.
    if (Begin > Scene.Candidates.size()) return Fail("Invalid shadow section range");
    if (Input.Mask == UINT32_MAX) Selected.reserve(Scene.Candidates.size()-Begin);
    std::vector<const FCandidate*> Last(Scene.Objects.size());
    for (std::size_t I = Begin; I < Scene.Candidates.size(); ++I)
    {
        const auto& C = Scene.Candidates[I];
        if (!C.Intent.IsValid()) return Fail("Invalid shadow render intent");
        // View visibility and receiving shadows are independent of casting.
        if (!(C.VisibilityMask & Input.Mask) || !C.Intent.Allows(Gameplay::ERenderParticipation::CastShadow))
            continue;
        const auto& D = C.Draw;
        if (C.Batch >= Scene.Batches.size() || D.ObjectIndex >= Last.size() || D.MaterialIndex >= Rows.size())
            return Fail("Invalid shadow batch, object or material index");
        const auto& Batch = Scene.Batches[C.Batch];
        if (I < Batch.First || I - Batch.First >= Batch.Count || !C.IndexCount || C.IndexCount % 3
            || D.IndexOffset >= Scene.Indices.size() || C.IndexCount > Scene.Indices.size() - D.IndexOffset)
            return Fail("Invalid shadow batch or index range");

        const auto& H = C.HalfSize;
        if (!(H[0] >= 0 && H[0] <= Largest && H[1] >= 0 && H[1] <= Largest && H[2] >= 0 && H[2] <= Largest))
            return Fail("Invalid shadow bounds");
        const float Low = C.Center[3], High = H[3];
        auto& Prev = Last[D.ObjectIndex];
        if (!(Low == -1 || Low > 0) || !(High > 0 && High > Low && High <= Largest)
            || (!Prev && High != Largest)) return Fail("Invalid or incomplete shadow LOD range");
        if (Prev)
        {
            if (High != (Low == Prev->Center[3] ? Prev->HalfSize[3] : Prev->Center[3]))
                return Fail("Shadow LOD windows must be ordered and continuous");
            for (unsigned K = 0; K < 3; ++K)
                if (H[K] != Prev->HalfSize[K]) return Fail("Inconsistent shadow LOD projection scale");
        }
        Prev = &C;
        const auto& S = Rows[D.MaterialIndex];
        if (S.Blend == ESurfaceBlend::Translucent) continue;
        if (!InstanceCoverage.empty() && InstanceCoverage[D.MaterialIndex])
            return Fail("GetInstanceWord coverage requires an in-graph GPUDriven depth view");
        if (!S.Material.IsValid() || S.Blend > ESurfaceBlend::Masked || !S.UVScaleOffset.IsFinite()
            || (S.Blend == ESurfaceBlend::Opaque && !S.Program.Silhouette.Coverage.empty())
            || !(S.Color.W >= 0 && S.Color.W <= 1 && S.AlphaCutoff >= 0 && S.AlphaCutoff <= 1))
            return Fail("Invalid shadow caster material");
        if (S.Blend == ESurfaceBlend::Masked && !S.Albedo.Texture.IsValid())
        {
            if (S.Albedo.Texture != FRHITextureHandle{} || S.Albedo.BindlessIndex != KInvalidBindlessIndex)
                return Fail("Incomplete shadow mask binding");
        }
        auto& Section = Selected.emplace_back(FShadowSection{&C, static_cast<std::uint32_t>(I)});
        const auto& Silhouette = S.Program.Silhouette;
        Section.DisableDisplacement = !Silhouette.WorldPositionOffset.empty()
            && !C.Intent.Allows(Gameplay::ERenderParticipation::VertexDisplacement);
        // Coverage is independent. A disabled displacement-only material
        // takes the static path, with no animated vertex rows or page churn.
        Section.Programmed = !Silhouette.Coverage.empty()
            || (!Silhouette.WorldPositionOffset.empty() && !Section.DisableDisplacement);
        if (Low == -1 && High == Largest) continue;
        // Squaring a binary32 extent in binary64 cannot overflow or underflow.
        const double Width = std::sqrt(double(H[0])*H[0] + double(H[1])*H[1] + double(H[2])*H[2]) * (2. / 1024.);
        if (!(Width > 0 && std::isfinite(Width))) return Fail("Invalid shadow diameter");
        if (High != Largest) Section.MinTexel = static_cast<float>(Width / High);
        if (Low > 0) Section.MaxTexel = static_cast<float>(Width / Low);
        if (!std::isfinite(Section.MinTexel) || !std::isfinite(Section.MaxTexel)
            || (High != Largest && !Section.MinTexel) || (Low > 0 && Section.MaxTexel <= Section.MinTexel))
            return Fail("Unrepresentable shadow LOD boundary");
    }
    for (const auto* C : Last)
        if (C && C->Center[3] != -1) return Fail("Missing coarsest shadow LOD");
    return true;
}

// Bound capacity by the referenced indices, without reserving six copies
// per vertex for a dense triangle grid. Grow as needed for sparse meshes.
inline std::size_t ShadowVertexReserve(const FScene& Scene, std::size_t Count) noexcept
{
    return std::min(Count, std::max({Count / 3, Scene.Vertices.size(), Scene.SkinVertices.size()}));
}

// Retain even a constant hole until explicit NanoMesh bindings have been checked.
inline bool ConstantHole(const FSurface& S) noexcept
{
    return S.Blend == ESurfaceBlend::Masked && !S.Albedo.Texture.IsValid()
        && S.Program.Silhouette.Coverage.empty() && S.Color.W < S.AlphaCutoff;
}

inline bool ShadowUV(const FVec4& Transform, FQuantizedUV UV, FShaderFloat2& Out) noexcept
{
    const auto Decoded = DecodeQuantizedUV(UV);
    Out = {Decoded[0] * Transform.X + Transform.Z, Decoded[1] * Transform.Y + Transform.W};
    return std::isfinite(Out[0]) && std::isfinite(Out[1]);
}

// Reuse a transformed vertex across sections only when all its inputs match.
// Changing objects or UV transforms starts a fresh range without clearing
// the remap. Local indices keep scratch memory proportional to one mesh.
class FShadowRemap
{
    FShadowVertices Reader;
    std::vector<std::uint32_t> Remap;
    std::uint32_t Object = UINT32_MAX, Batch = 0, Base = 0, Binding = 0, First = 0;
public:
    explicit FShadowRemap(const FShadowScene& Input) : Reader(Input.Scene, Input.Heights) {}

    // Local indices restart at zero when the preceding stream was sealed.
    void Reset() noexcept
    {
        Remap.clear();
        Object = UINT32_MAX;
    }

    template<class TAppend>
    bool Map(const FCandidate& C, std::span<const std::uint32_t> Source, std::uint32_t Group,
             std::size_t Start, TAppend Append)
    {
        if (Start >= UINT32_MAX) return false;
        if (Object != C.Draw.ObjectIndex || Batch != C.Batch || Base != C.Draw.VertexOffset || Binding != Group)
        {
            if (!Reader.Select(C)) return false;
            First = static_cast<std::uint32_t>(Start);
            Object = C.Draw.ObjectIndex;
            Batch = C.Batch;
            Base = C.Draw.VertexOffset;
            Binding = Group;
        }
        std::size_t Next = Start;
        for (const auto I : Source)
        {
            if (I >= Reader.Count()) return false;
            if (I >= Remap.size()) Remap.resize(std::size_t{I} + 1, UINT32_MAX);
            auto& Mapped = Remap[I];
            if (Mapped != UINT32_MAX && Mapped >= First) continue;
            FShaderFloat3 P;
            FQuantizedUV UV;
            if (Next >= UINT32_MAX || !Reader.Read(I, P, UV, Group != UINT32_MAX) || !Append(P, UV, I)) return false;
            Mapped = static_cast<std::uint32_t>(Next++);
        }
        return true;
    }
    std::uint32_t operator[](std::uint32_t I) const noexcept { return Remap[I]; }
};
} // namespace Maho::GPUDriven::Private
