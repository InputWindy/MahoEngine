// Copyright (c) 2026 Maho Engine contributors.
// Build the same graphics consumer with isolated and gameplay-produced inputs.
#include <RenderScene/RenderSceneGraphics.h>
#include <EntryPoint.h>
#include <RenderFramework/RenderFramework.h>
#include <Runtime/EngineBase.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <span>
#include <variant>
#include <vector>

#if defined(MAHO_TEST_RENDER_SCENE_GAMEPLAY)
#include <GameplayFramework/GameplayFramework.h>
#include <RenderFeature/RenderFeature.h>
#include <SceneFeature/SceneFeature.h>
#elif __has_include(<ECS/IECS.h>) || __has_include(<GameplayFramework/GameplayFramework.h>) \
    || __has_include(<RenderFeature/RenderFeature.h>) || __has_include(<RenderScene/IRenderScene.h>)
#error A render-only consumer must be independent of gameplay and its backend.
#endif

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using FBridge = FRenderSceneGraphics;

constexpr FRHIExtent2D Extent{8, 8};
constexpr FAssetGuid Image{1, 2};
constexpr auto Bytes = Extent.Width * Extent.Height * 4;

template<ESpaceDimType Dimension>
FRenderSceneSnapshot MakeScene(std::uint32_t Frame)
{
#if defined(MAHO_TEST_RENDER_SCENE_GAMEPLAY)
    // Release both worlds before the renderer starts consuming either packet.
    TGameplayFramework<Dimension> World;
    auto* Scene = World.template AddFeature<TSceneFeature<Dimension>>();
    auto* Render = World.template AddFeature<TRenderFeature<Dimension>>();
    if (!Scene || !Render || !World.Initialize()) { return {}; }
    FSpriteComponent Sprite{};
    Sprite.Proxy.Texture = Image;
    Sprite.Proxy.Frame = Frame;
    auto Entity = Scene->SpawnNode({}, {});
    if (!Entity.IsValid() || !World.GetRegistry().AddComponent(Entity, Sprite)
        || World.Tick({}) != EGameplayTickResult::Success) { return {}; }
    return Render->Snapshot();
#else
    FSpriteProxy Sprite{};
    Sprite.Texture = Image;
    Sprite.Frame = Frame;
    auto Page = std::make_shared<FRenderProxyPage>();
    auto& Proxy = Page->Proxies.emplace_back();
    Proxy.Object = 1;
    Proxy.Payload = Sprite;
    auto Scene = std::make_shared<FRenderScenePacket>();
    Scene->Dimension = Dimension;
    Scene->Revision = 1; // Different scenes may have matching revisions.
    Scene->Pages.push_back(std::move(Page));
    return Scene;
#endif
}

struct FInput
{
    FRenderSceneSnapshot Scene;
    std::byte Pattern;
    bool SkipUpload = false;
};

struct FOffscreen : FEmptyRenderPolicy
{
    static constexpr bool bUseWindowSurface = false;
    static constexpr bool bUseMaterial = false;
    static constexpr bool bHasInlineFrameHooks = true;
    static constexpr ERHIFormat DepthFormat = ERHIFormat::Unknown;

    static void OnBeforeRecordInline(FRenderFrameContext& Ctx)
    {
        const auto& Input = *static_cast<const FInput*>(Ctx.UserFrameData);
        if (FBridge::FindScene(Ctx) || FBridge::Publish(Ctx, {}) ||
            !FBridge::Publish(Ctx, Input.Scene) || FBridge::Publish(Ctx, Input.Scene) ||
            FBridge::FindScene(Ctx) != Input.Scene) return Ctx.RequestAbort();

        // A project maps a sprite asset to a graph texture. Its two animation
        // frames are separate upload buffers, selected by the consumer below.
        const auto Target = Ctx.Builder.ImportRenderTarget("Image");
        if (FBridge::BindTexture(Ctx, {}, Target) || !FBridge::BindTexture(Ctx, {Image}, Target) ||
            FBridge::BindTexture(Ctx, {Image}, Target) || FBridge::FindTexture(Ctx, {Image, 1}).IsValid())
            return Ctx.RequestAbort();
        if (Input.SkipUpload) return;
        for (std::uint32_t Frame = 1; Frame <= 2; ++Frame)
        {
            std::array<std::byte, Bytes> Data;
            Data.fill(Frame == 1 ? Input.Pattern : ~Input.Pattern);
            const auto Upload = Ctx.Builder.CreateTransientBuffer(
                {Bytes, ERHIBufferUsage::TransferSrc, ERHIMemoryUsage::CpuToGpu, "Upload"},
                std::as_bytes(std::span(Data)));
            if (!FBridge::BindBuffer(Ctx, {Image, Frame}, Upload)
                || FBridge::BindBuffer(Ctx, {Image, Frame}, Upload)) return Ctx.RequestAbort();
        }
    }
};

class FUpload final : public IRenderFeature
{
public:
    std::size_t Slot = 0;
    bool MissingUpload = false;
    FRDGTextureHandle OldTexture{};
    FRDGBufferHandle OldBuffer{};

    std::string_view GetName() const noexcept override { return "Test.SpriteUpload"; }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        // Use a fresh key so duplicate detection cannot hide a stale handle.
        if (FBridge::BindTexture(Ctx, {Image, 7}, OldTexture)
            || FBridge::BindBuffer(Ctx, {Image, 7}, OldBuffer)) return Ctx.RequestAbort();
        const auto Scene = FBridge::FindScene(Ctx);
        if (!Scene || Scene->Size() != 1) return Ctx.RequestAbort();
        const auto& Sprite = std::get<FSpriteProxy>((*Scene)[0].Payload);
        const auto ImageHandle = FBridge::FindTexture(Ctx, {Sprite.Texture});
        const auto Pixels = FBridge::FindBuffer(Ctx, {Sprite.Texture, Sprite.Frame});
        MissingUpload = !Pixels.IsValid();
        if (MissingUpload || !ImageHandle.IsValid()) return Ctx.RequestAbort();
        OldTexture = ImageHandle;
        OldBuffer = Pixels;
        Slot = Ctx.Builder.GetSlot();
        if (!Ctx.Builder.AddPass("Upload", [=](IRDGPassBuilder& Pass) -> FRDGExecuteFn
        {
            if (!Pass.ReadBuffer(Pixels, ERHIBufferState::TransferSrc)
                || !Pass.WriteTexture(ImageHandle, ERHITextureState::TransferDst)) return {};
            return [=](const FRDGPassContext& C)
            {
                C.CommandList.CopyBufferToTexture(C.GetRHIBuffer(Pixels), C.GetRHITexture(ImageHandle));
            };
        })) Ctx.RequestAbort();
    }
};

class FRenderOnlyApp final : public FEngineBase
{
    int OnRun() override
    {
        const auto A = MakeScene<ESpaceDimType::Space2D>(1);
        const auto B = MakeScene<ESpaceDimType::Space3D>(2);
        if (!A || !B || A->Dimension != ESpaceDimType::Space2D || B->Dimension != ESpaceDimType::Space3D) return 8;
        TRenderFrameworkWithPolicy<FOffscreen> Renderer;
        auto* Upload = Renderer.AddFeature<FUpload>();
        if (!Upload || !Renderer.Initialize(WorkerPool(), {.InitialExtent = Extent})) return 1;
        auto& RDG = *Renderer.GetRDG();
        FRHITextureDesc Desc{};
        Desc.Width = Extent.Width;
        Desc.Height = Extent.Height;
        Desc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst | ERHITextureUsage::TransferSrc;
        if (!RDG.CreateOrResizeRenderTarget("Image", Desc)) return 2;
        const auto Render = [&](const FInput& Input)
        {
            return Renderer.RenderFrame(TaskSystem(), {.UserFrameData = &Input});
        };
        TaskSystem().Advance(1);
        const auto Count = 4 * RDG.GetSlotCount();
        if (!Count) return 3;
        for (std::size_t I = 0; I < Count; ++I)
        {
            if (I == 2 && (Render({A, {}, true}) || !Upload->MissingUpload)) return 4;
            const auto Pattern = static_cast<std::byte>(I + 1);
            if (!Render({I % 2 ? A : B, Pattern}) || !Renderer.WaitForSubmissions()
                || Renderer.GetLastCompileStats().ExecutedPassCount != 1) return 5;
            std::vector<std::byte> Pixels;
            std::uint32_t W{}, H{};
            if (!RDG.ReadbackRenderTarget("Image", Upload->Slot, W, H, Pixels)
                || W != Extent.Width || H != Extent.Height || Pixels.size() != Bytes
                || !std::ranges::all_of(Pixels, [=](std::byte V) { return V == (I % 2 ? Pattern : ~Pattern); }))
                return 6;
        }
        if (Renderer.GetRHI()->GetCounters().ValidationErrors) return 7;
        std::printf("Scene bridge: %zu verified GPU readbacks and one aborted graph\n", Count);
        return 0;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FRenderOnlyApp)
