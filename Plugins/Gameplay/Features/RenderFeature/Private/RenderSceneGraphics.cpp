// Copyright (c) 2026 Maho Engine contributors.
#include <RenderScene/RenderSceneGraphics.h>

#include <RenderFramework/IRenderFeature.h>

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
} // namespace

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
