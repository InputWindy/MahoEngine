// Copyright (c) 2026 Maho Engine contributors.
// This consumer has no gameplay, input or UI backend in its build manifest.
#include <EntryPoint.h>
#include <RenderFramework/RenderFramework.h>
#include <Runtime/EngineBase.h>
#include <UIRenderFeature/UIRenderFeature.h>

#include <cstddef>
#include <cstdio>
#include <memory>
#include <span>

#if __has_include(<UI/UI.h>) || __has_include(<UI/IUIBackend.h>) || __has_include(<UIFeature/UIFeature.h>) \
    || __has_include(<GameplayFramework/GameplayFramework.h>) || __has_include(<ECS/IECS.h>) \
    || __has_include(<Input/IInput.h>) || __has_include(<Window/IWindow.h>) || __has_include(<imgui.h>)
#error A draw-only consumer must not depend on the UI producer or platform plugins
#endif

namespace
{
using namespace Maho;
constexpr FRHIExtent2D Extent{16, 16};

struct FOffscreen : FEmptyRenderPolicy
{
    static constexpr bool bUseWindowSurface = false;
    static constexpr bool bUseMaterial = false;
    static constexpr bool bUseShaderCompiler = true;
    static constexpr bool bHasInlineFrameHooks = true;
    static constexpr ERHIFormat DepthFormat = ERHIFormat::Unknown;

    static void OnBeforeRecordInline(FRenderFrameContext& Ctx)
    {
        const auto Color = Ctx.Builder.ImportRenderTarget("SceneColor");
        Ctx.Blackboard->SetTexture("SceneColor", Color);
        Ctx.Blackboard->Emplace<FUIDrawSnapshot>(*static_cast<const FUIDrawSnapshot*>(Ctx.UserFrameData));
        if (!Ctx.Builder.AddPass("Clear", [Color](IRDGPassBuilder& Pass) -> FRDGExecuteFn
        {
            if (!Pass.WriteTexture(Color, ERHITextureState::ColorAttachment)) return {};
            return [Color](const FRDGPassContext& C)
            {
                FRHIRenderingColorAttachment Target{};
                Target.Texture = C.GetRHITexture(Color);
                Target.LoadOp = ERHILoadOp::Clear;
                FRHIRenderingInfo Info{};
                Info.RenderArea = Extent;
                Info.ColorAttachments = std::span(&Target, 1);
                C.CommandList.BeginRendering(Info);
                C.CommandList.EndRendering();
            };
        })) Ctx.RequestAbort();
    }
};

FUIDrawSnapshot Triangle(std::byte Red)
{
    auto Atlas = std::make_shared<FUIDrawAtlas>();
    Atlas->Revision = 1;
    Atlas->Width = Atlas->Height = 1;
    Atlas->RGBA = {Red, std::byte{}, std::byte{}, std::byte{255}};
    auto Packet = std::make_shared<FUIDrawPacket>();
    Packet->Revision = 1;
    Packet->Width = Packet->Height = 1;
    Packet->Vertices = {{0, 0, .5f, .5f, 0xFFFFFFFFu}, {1, 0, .5f, .5f, 0xFFFFFFFFu},
                        {0, 1, .5f, .5f, 0xFFFFFFFFu}};
    Packet->Indices = {0, 1, 2};
    Packet->Commands.push_back({0, 3, 0, 0, 1, 1});
    Packet->Atlases.push_back(std::move(Atlas));
    return Packet;
}

class FDrawOnlyApp final : public FEngineBase
{
    int OnRun() override
    {
        TRenderFrameworkWithPolicy<FOffscreen> Renderer;
        auto* Draw = Renderer.AddFeature<FUIRenderFeature>();
        if (!Draw || !Renderer.Initialize(WorkerPool(), {.InitialExtent = Extent})) return 1;
        FRHITextureDesc Color{};
        Color.Width = Extent.Width;
        Color.Height = Extent.Height;
        Color.Format = ERHIFormat::R8G8B8A8_UNorm;
        Color.Usage = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc;
        auto& RDG = *Renderer.GetRDG();
        if (!RDG.CreateOrResizeRenderTarget("SceneColor", Color)) return 2;
        TaskSystem().Advance(1);
        const auto Slots = RDG.GetSlotCount();
        const auto First = Triangle(std::byte{255});
        const auto Second = Triangle(std::byte{128});
        if (!Slots) return 3;
        for (const auto* Source : {&First, &Second, &First})
        {
            // Each page has the same revision. Every slot must upload once
            // on a producer change, then reuse the new page on its second graph.
            for (std::size_t I = 0; I < 2 * Slots; ++I)
            {
                if (!Renderer.RenderFrame(TaskSystem(), {.UserFrameData = Source})) return 4;
                const auto Stats = Draw->GetLastFrameStats();
                if (Stats.DrawCalls != 1 || Stats.TotalIndexCount != 3 || Stats.AtlasUploads != (I < Slots ? 1u : 0u)
                    || Renderer.GetLastCompileStats().ExecutedPassCount != 2) return 5;
            }
        }
        // A packet-local page index is not the identity of a font page. A,B
        // and B,A should hit the same warm GPU pages regardless of command order.
        auto Pair = std::make_shared<FUIDrawPacket>(*First);
        Pair->Atlases.push_back(Second->Atlases[0]);
        Pair->Commands.push_back({0, 3, 0, 0, 1, 1, {}, 1});
        auto Reverse = std::make_shared<FUIDrawPacket>(*Pair);
        std::swap(Reverse->Atlases[0], Reverse->Atlases[1]);
        const FUIDrawSnapshot AB = std::move(Pair);
        const FUIDrawSnapshot BA = std::move(Reverse);
        bool Warmed = false;
        for (const auto* Source : {&AB, &BA, &AB, &Second, &Second})
        {
            for (std::size_t I = 0; I < Slots; ++I)
            {
                if (!Renderer.RenderFrame(TaskSystem(), {.UserFrameData = Source})) return 7;
                const auto Stats = Draw->GetLastFrameStats();
                if (Stats.AtlasUploads != (Source == &AB && !Warmed ? 1u : 0u)
                    || Stats.DrawCalls != (*Source)->Commands.size())
                {
                    std::fprintf(stderr, "Unexpected multi-page upload count: %u\n", Stats.AtlasUploads);
                    return 8;
                }
            }
            Warmed = true;
        }
        if (!Renderer.WaitForSubmissions() || Renderer.GetRHI()->GetCounters().ValidationErrors) return 6;
        std::printf("UI draw-only: %zu graphs, %zu uploads, no UI backend\n", 11 * Slots, 4 * Slots);
        return 0;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FDrawOnlyApp)
