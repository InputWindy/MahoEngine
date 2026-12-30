// Copyright (c) 2026 Maho Engine contributors.
#include <GPUDriven/Backend.h>

#include <type_traits>

namespace Maho::GPUDriven
{
namespace
{
using namespace Gameplay;

bool Instanced(ERenderProxyKind Kind) noexcept
{
    return Kind == ERenderProxyKind::InstancedStaticMesh || Kind == ERenderProxyKind::Foliage;
}

bool ValidRows(const FScene& S)
{
    if (!S.Snapshot || S.Batches.size() > UINT32_MAX) return false;
    if (S.Identities.empty()) return true;
    if (S.Identities.size() != S.Objects.size()) return false;
    const auto& Pages = S.Snapshot->Pages;
    if (Pages.empty() || !Pages.back()) return false;
    for (std::size_t I = 0; I < Pages.size(); ++I)
        if (!Pages[I] || Pages[I]->Proxies.size() > FRenderProxyPage::Capacity
            || (I+1 < Pages.size() && Pages[I]->Proxies.size() != FRenderProxyPage::Capacity)) return false;
    // Ordered producers need no scratch. After the first permutation, check
    // that a replacement producer did not bind two identities to one row.
    std::vector<bool> Seen;
    std::size_t Prefix = 0;
    const auto Sections = S.SourceMaterialRows.empty() ? S.Candidates.size() : S.SourceMaterialRows.size();
    for (std::size_t I = 0; I < S.Identities.size(); ++I)
    {
        const auto& Row = S.Identities[I];
        if (Row.Proxy >= S.Snapshot->Size() || Row.Batch >= S.Batches.size() || Row.Object >= S.Objects.size()
            || !Row.Intent.IsValid() || (!Row.Instance.IsKnown() && Row.Instance.Index)
            || !Row.SectionCount || Row.FirstSection > Sections || Row.SectionCount > Sections-Row.FirstSection)
            return false;
        if (Row.Object != I || !Seen.empty())
        {
            if (Seen.empty())
            {
                Prefix = I;
                Seen.resize(S.Objects.size()-Prefix);
            }
            if (Row.Object < Prefix || Seen[Row.Object-Prefix]) return false;
            Seen[Row.Object-Prefix] = true;
        }
        const auto& Batch = S.Batches[Row.Batch];
        if (Batch.Geometry != EGeometry::Rigid && Batch.ObjectIndex != Row.Object) return false;
        if (I)
        {
            const auto Key = Row.Key(*S.Snapshot);
            const auto Before = S.Identities[I-1].Key(*S.Snapshot);
            if (Key < Before || (Key == Before && (Row.Instance.IsKnown() || !Instanced(std::get<1>(Key)))))
                return false;
        }
    }
    return true;
}

// The current program evaluates both positions and coverage. A different
// per-section material can change either even at a constant pose. Compare
// resolved asset IDs in section order, independent of material table order.
bool SameMaterials(const FScene& Current, const FObjectIdentity& Row,
                   const FScene& Previous, const FObjectIdentity& Old)
{
    if (Row.SectionCount != Old.SectionCount) return false;
    const auto At = [](const FScene& Scene, std::size_t Index)
    {
        return Scene.SourceMaterialRows.empty() ? Scene.Candidates[Index].Draw.MaterialIndex
                                                : Scene.SourceMaterialRows[Index];
    };
    for (std::size_t I = 0; I < Row.SectionCount; ++I)
    {
        const auto A = At(Current, Row.FirstSection+I);
        const auto B = At(Previous, Old.FirstSection+I);
        if (A >= Current.Materials.size() || B >= Previous.Materials.size()
            || Current.Materials[A] != Previous.Materials[B]) return false;
    }
    return true;
}

bool Compatible(const FRenderProxy& Current, const FRenderProxy& Previous, const FBatch& Batch, const FBatch& Prior)
{
    if (Batch.Geometry != Prior.Geometry) return false;
    return std::visit([&](const auto& Now)
    {
        using T = std::decay_t<decltype(Now)>;
        const auto* Old = std::get_if<T>(&Previous.Payload);
        if (!Old) return false;
        if constexpr (std::is_same_v<T, FLandscapeProxy>)
        {
            // The height factory samples the current grid for both projections.
            const auto& A = Batch.Tile;
            const auto& B = Prior.Tile;
            return Now.Heightmap == Old->Heightmap && Now.Weightmap == Old->Weightmap && Now.Material == Old->Material
                && A.QuadsX == B.QuadsX && A.QuadsY == B.QuadsY
                && A.OffsetX == B.OffsetX && A.OffsetY == B.OffsetY && A.Spacing == B.Spacing
                && A.HeightScale == B.HeightScale && A.HeightBias == B.HeightBias;
        }
        else if constexpr (requires { Now.Mesh; })
        {
            if (Now.Mesh != Old->Mesh) return false;
            if constexpr (std::is_base_of_v<FInstancedStaticMeshProxy, T>)
                return Now.Instances.Stream == Old->Instances.Stream;
            if constexpr (std::is_same_v<T, FDynamicMeshProxy>)
                return Now.GeometryRevision == Old->GeometryRevision;
            if constexpr (std::is_same_v<T, FHLODProxy>)
                return Now.Cluster == Old->Cluster && Now.Layer == Old->Layer;
            // Each input palette has already been validated for the selected LODs.
            if constexpr (std::is_same_v<T, FSkeletalMeshProxy>)
                return Now.Lod == Old->Lod && Batch.Bones.size() == Prior.Bones.size();
            if constexpr (std::is_same_v<T, FSplineMeshProxy>) return Now.Lod == Old->Lod;
            return true;
        }
        else return false;
    }, Current.Payload);
}
} // namespace

bool ResolveObjectHistory(const FScene& Current, const FScene* Previous, std::vector<FVertexObjectData>& Out,
    std::vector<std::uint32_t>* PriorBatches)
{
    if (Current.Objects.Owns(Out) || (Previous && Previous->Objects.Owns(Out))) return false;
    Out.clear();
    if (PriorBatches) PriorBatches->clear();
    if (Previous == &Current) return true;
    if (!ValidRows(Current) || (Previous && !ValidRows(*Previous))) return false;
    using E = ERenderParticipation;
    constexpr auto Views = static_cast<std::uint32_t>(E::MainView) | static_cast<std::uint32_t>(E::Capture)
        | static_cast<std::uint32_t>(E::ContributeGI);
    if (!Previous || Previous->Identities.empty() || Current.Identities.empty()
        || !FRenderScenePacket::SameScene(Current.Snapshot, Previous->Snapshot)
        || Current.Snapshot->Origin != Previous->Snapshot->Origin)
    {
        Current.Objects.CopyTo(Out);
        for (auto& Row : Out) Row.Padding[2] = Views;
        return true;
    }

    // Consume each sorted key at most once. A permutation alone needs
    // neither a hash index nor a copy of the GPU object rows.
    auto Prior = Previous->Identities.begin();
    const auto End = Previous->Identities.end();
    for (const auto& Row : Current.Identities)
    {
        const auto Key = Row.Key(*Current.Snapshot);
        const auto I = Row.Object;
        while (Prior != End && Prior->Key(*Previous->Snapshot) < Key) ++Prior;
        const auto& Batch = Current.Batches[Row.Batch];
        if ((!Row.Instance.IsKnown() && Instanced(std::get<1>(Key))) || Prior == End
            || Key != Prior->Key(*Previous->Snapshot)
            || !SameMaterials(Current, Row, *Previous, *Prior)
            || !Compatible((*Current.Snapshot)[Row.Proxy], (*Previous->Snapshot)[Prior->Proxy],
                           Batch, Previous->Batches[Prior->Batch]))
        {
            if (Out.empty()) Current.Objects.CopyTo(Out);
            Out[I].Padding[2] = Views;
            continue;
        }
        const auto& Old = *Prior++;
        if (PriorBatches && (Batch.Geometry == EGeometry::Skin || Batch.Geometry == EGeometry::Spline))
        {
            if (PriorBatches->empty()) PriorBatches->assign(Current.Batches.size(), UINT32_MAX);
            (*PriorBatches)[Row.Batch] = Old.Batch;
        }
        const auto& Transform = Previous->Objects[Old.Object].World;
        const auto Excluded = (Row.VisibilityMask & ~Old.VisibilityMask) ? ~Old.VisibilityMask : 0u;
        const auto Reject = Row.Intent.Allows(E::VertexDisplacement) != Old.Intent.Allows(E::VertexDisplacement)
            ? Views : Row.Intent.Flags & ~Old.Intent.Flags & Views;
        if (!Excluded && !Reject && Transform == Current.Objects[I].World) continue;
        if (Out.empty()) Current.Objects.CopyTo(Out);
        Out[I].PreviousWorld = Transform;
        Out[I].Padding[1] = Excluded;
        Out[I].Padding[2] = Reject;
    }
    return true;
}

bool ResolveObjectHistory(const FScene& Current, const FScene* Previous, TSceneRows<FVertexObjectData>& Out,
    std::vector<std::uint32_t>* PriorBatches, std::uint64_t& Compared)
{
    if (&Out == &Current.Objects || (Previous && &Out == &Previous->Objects)) return false;
    Compared = 0;
    if (!Previous || !Current.SharesMotionLayout(*Previous))
    {
        if (&Current != Previous) Compared = Current.Objects.size();
        return ResolveObjectHistory(Current, Previous, Out.Edit(), PriorBatches);
    }
    if (PriorBatches) PriorBatches->clear();
    Out = {};
    if (&Current == Previous) return true;
    if (PriorBatches)
        for (std::size_t I = 0; I < Current.Batches.size(); ++I)
            if (Current.Batches[I].Geometry == EGeometry::Skin)
            {
                if (PriorBatches->empty()) PriorBatches->assign(Current.Batches.size(), UINT32_MAX);
                (*PriorBatches)[I] = static_cast<std::uint32_t>(I);
            }
    // The common layout proves non-anonymous identities, object indices,
    // materials, layers and eligibility unchanged, including over skipped
    // or rejected publications. The old transform is always read from the
    // accepted scene, never from a resident slot or attempted submission.
    Current.Objects.VisitChangedPages(Previous->Objects, [&](std::size_t I, auto Now, auto Old)
    {
        Compared += Now.size();
        for (std::size_t J = 0; J < Now.size(); ++J)
        {
            if (Now[J].World == Old[J].World) continue;
            if (Out.empty()) Out = Current.Objects;
            Out.EditPage(I)[J].PreviousWorld = Old[J].World;
        }
    });
    return true;
}
} // namespace Maho::GPUDriven
