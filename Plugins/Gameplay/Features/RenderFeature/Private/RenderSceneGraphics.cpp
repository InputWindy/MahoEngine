// Copyright (c) 2026 Maho Engine contributors.
#include <RenderScene/RenderSceneGraphics.h>

#include <Asset/AssetFormat.h>
#include <RenderFramework/IRenderFeature.h>

#include <algorithm>
#include <cmath>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace Maho::Gameplay
{
namespace
{
struct FKeyHash
{
    std::size_t operator()(const FRenderResourceKey& Key) const noexcept
    {
        return FAssetGuidHasher{}(Key.Asset) ^ (Key.Slot * 0x9e3779b9u);
    }
};

// Owned by the host's blackboard. No callbacks or objects from the scene module.
struct FSceneGraph
{
    std::uint64_t GraphId;
    FRenderSceneSnapshot Scene;
    std::unordered_map<FRenderResourceKey, FRDGTextureHandle, FKeyHash> Textures;
    std::unordered_map<FRenderResourceKey, FRDGBufferHandle, FKeyHash> Buffers;
};

FSceneGraph* Current(const FRenderFrameContext& Context) noexcept
{
    auto* Entry = Context.Blackboard ? Context.Blackboard->Find<FSceneGraph>() : nullptr;
    return Entry && Entry->GraphId == Context.Builder.GetGraphId() ? Entry : nullptr;
}

template<class T>
T Lookup(const std::unordered_map<FRenderResourceKey, T, FKeyHash>& Resources, FRenderResourceKey Key) noexcept
{
    const auto It = Resources.find(Key);
    return It != Resources.end() ? It->second : T{};
}

bool ResolveMaterials(const FMeshAssetMeta& Mesh, std::uint32_t LodIndex,
                      const FMeshMaterialOverrides& Batch, const FMeshMaterialOverrides* Instance,
                      std::vector<FResolvedMeshSection>& Out)
{
    if (LodIndex >= Mesh.Lods.size() || !Batch.Fits(Mesh.MaterialSlots.size())
        || (Instance && !Instance->Fits(Mesh.MaterialSlots.size())))
    {
        return false;
    }
    const auto& Lod = Mesh.Lods[LodIndex];
    if (Lod.LodIndex != LodIndex || !IsValidMeshLod(Lod, Mesh.MaterialSlots.size())) { return false; }
    Out.reserve(Lod.Submeshes.size());
    for (const auto& Section : Lod.Submeshes)
    {
        auto Material = Instance ? Instance->GetMaterial(Section.MaterialSlot) : FAssetGuid{};
        if (!Material.IsValid()) { Material = Batch.Resolve(Section.MaterialSlot, Mesh.MaterialSlots); }
        if (!Material.IsValid()) { Out.clear(); return false; }
        Out.push_back({Section.IndexOffset, Section.IndexCount, Section.MeshletOffset, Section.MeshletCount,
                       Section.MaterialSlot, Material});
    }
    return true;
}

template <typename T>
bool ResolveLod(const T& Proxy, const FMeshAssetMeta& Mesh, std::uint32_t LodIndex,
                std::vector<FResolvedMeshSection>& Out, const FMeshMaterialOverrides* Instance = nullptr)
{
    Out.clear();
    return Proxy.IsValid() && Proxy.Lod.Contains(LodIndex)
        && Mesh.bIsSkinned == std::is_same_v<T, FSkeletalMeshProxy>
        && ResolveMaterials(Mesh, LodIndex, Proxy.OverrideMaterials, Instance, Out);
}
} // namespace

std::optional<std::uint32_t> FRenderSceneGraphics::SelectMeshLod(
    const FRenderLod& Lod, const FMeshAssetMeta& Mesh, float ScreenSize) noexcept
{
    const auto& Levels = Mesh.Lods;
    if (!Lod.IsValid() || Lod.Min >= Levels.size() || Levels.size() > KMaxMeshLods
        || !std::isfinite(ScreenSize) || ScreenSize < 0) { return std::nullopt; }
    int Selected = 0;
    for (std::size_t I = 0; I < Levels.size(); ++I)
    {
        const float Hint = Levels[I].ScreenSizeHint;
        if (Levels[I].LodIndex != I || !std::isfinite(Hint) || Hint <= 0
            || (I && Hint >= Levels[I - 1].ScreenSizeHint)) { return std::nullopt; }
        if (ScreenSize <= Hint) { Selected = static_cast<int>(I); }
    }
    const int Last = std::min<int>(Lod.Max, static_cast<int>(Levels.size()) - 1);
    return static_cast<std::uint32_t>(std::clamp<int>(Selected + Lod.Bias, Lod.Min, Last));
}

bool FRenderSceneGraphics::ResolveSections(const FStaticMeshProxy& Proxy, const FMeshAssetMeta& Mesh,
                                            std::uint32_t LodIndex, std::vector<FResolvedMeshSection>& Out)
{
    return ResolveLod(Proxy, Mesh, LodIndex, Out);
}

bool FRenderSceneGraphics::ResolveSections(const FSkeletalMeshProxy& Proxy, const FMeshAssetMeta& Mesh,
                                            std::uint32_t LodIndex, std::vector<FResolvedMeshSection>& Out)
{
    return ResolveLod(Proxy, Mesh, LodIndex, Out);
}

bool FRenderSceneGraphics::ResolveSections(const FInstancedStaticMeshProxy& Proxy, const FMeshAssetMeta& Mesh,
                                            std::uint32_t LodIndex, std::vector<FResolvedMeshSection>& Out)
{
    return ResolveLod(Proxy, Mesh, LodIndex, Out);
}

bool FRenderSceneGraphics::ResolveInstanceSections(const FInstancedStaticMeshProxy& Proxy,
    const FMeshAssetMeta& Mesh, std::uint32_t LodIndex, const FMeshInstanceStreamView& Stream,
    std::uint32_t LocalIndex, std::vector<FResolvedMeshSection>& Out)
{
    const auto* Instance = Stream.Find(Proxy.Instances, LocalIndex);
    if (!Instance || !Instance->IsValid()) { Out.clear(); return false; }
    return ResolveLod(Proxy, Mesh, LodIndex, Out, &Instance->OverrideMaterials);
}

bool FRenderSceneGraphics::ResolveSections(const FSplineMeshProxy& Proxy, const FMeshAssetMeta& Mesh,
                                            std::uint32_t LodIndex, std::vector<FResolvedMeshSection>& Out)
{
    return ResolveLod(Proxy, Mesh, LodIndex, Out);
}

bool FRenderSceneGraphics::ResolveSections(const FDynamicMeshProxy& Proxy, FDynamicMeshView Geometry,
                                            std::uint32_t LodIndex, std::vector<FResolvedMeshSection>& Out)
{
    if (Geometry.Mesh != Proxy.Mesh || Geometry.GeometryRevision != Proxy.GeometryRevision)
    {
        Out.clear();
        return false;
    }
    return ResolveLod(Proxy, Geometry.Meta, LodIndex, Out);
}

bool FRenderSceneGraphics::ResolveSections(const FHLODProxy& Proxy, const FMeshAssetMeta& Mesh,
                                            std::uint32_t LodIndex, std::vector<FResolvedMeshSection>& Out)
{
    return ResolveLod(Proxy, Mesh, LodIndex, Out);
}

bool FRenderSceneGraphics::Publish(const FRenderFrameContext& Context, FRenderSceneSnapshot Scene)
{
    const auto GraphId = Context.Builder.GetGraphId();
    if (!Scene || !GraphId || !Context.Blackboard || Context.Blackboard->Contains<FSceneGraph>()) return false;
    Context.Blackboard->Emplace<FSceneGraph>(FSceneGraph{GraphId, std::move(Scene), {}, {}});
    return true;
}

FRenderSceneSnapshot FRenderSceneGraphics::FindScene(const FRenderFrameContext& Context) noexcept
{
    const auto* Entry = Current(Context);
    return Entry ? Entry->Scene : FRenderSceneSnapshot{};
}

bool FRenderSceneGraphics::BindTexture(const FRenderFrameContext& Context, FRenderResourceKey Key,
                                       FRDGTextureHandle Texture)
{
    auto* Entry = Current(Context);
    return Entry && Key.Asset.IsValid() && Context.Builder.GetTextureDesc(Texture)
        && Entry->Textures.try_emplace(Key, Texture).second;
}

bool FRenderSceneGraphics::BindBuffer(const FRenderFrameContext& Context, FRenderResourceKey Key,
                                      FRDGBufferHandle Buffer)
{
    auto* Entry = Current(Context);
    return Entry && Key.Asset.IsValid() && Context.Builder.GetBufferSize(Buffer)
        && Entry->Buffers.try_emplace(Key, Buffer).second;
}

FRDGTextureHandle FRenderSceneGraphics::FindTexture(const FRenderFrameContext& Context,
                                                    FRenderResourceKey Key) noexcept
{
    const auto* Entry = Current(Context);
    return Entry ? Lookup(Entry->Textures, Key) : FRDGTextureHandle{};
}

FRDGBufferHandle FRenderSceneGraphics::FindBuffer(const FRenderFrameContext& Context,
                                                  FRenderResourceKey Key) noexcept
{
    const auto* Entry = Current(Context);
    return Entry ? Lookup(Entry->Buffers, Key) : FRDGBufferHandle{};
}
} // namespace Maho::Gameplay
