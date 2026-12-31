// Copyright (c) 2026 Maho Engine contributors.
// This consumer has no gameplay, input or UI backend in its build manifest.
#include <EntryPoint.h>
#include <RenderFramework/RenderFramework.h>
#include "RenderTestPolicies.h"
#include <PostProcessRenderFeature/PostProcessRenderFeature.h>
#include <OutputRenderFeature/OutputRenderFeature.h>
#include <Runtime/EngineBase.h>
#include <UIRenderFeature/UIRenderFeature.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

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
        if (Ctx.UserFrameData)
            Ctx.Blackboard->Emplace<FUIDrawSnapshot>(*static_cast<const FUIDrawSnapshot*>(Ctx.UserFrameData));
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

struct FHDRProducer final : IRenderFeature
{
    FUIDrawSnapshot Overlay;
    FRHIClearColor Light{4, 2, 1, 1};
    bool DepthOnly = false;
    ERenderAlpha Alpha = ERenderAlpha::Opaque;

    std::string_view GetName() const noexcept override { return "Test.HDR"; }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        const auto Size = Ctx.TargetExtent;
        auto& Views = Ctx.Blackboard->Emplace<FRenderViews>();
        Ctx.Blackboard->Emplace<FUIDrawSnapshot>(Overlay);
        FRDGRenderTargetBindingSlots Targets{};
        if (DepthOnly)
        {
            Views.Main.bDepthOnly = true;
            Views.Main.SceneDepth.Texture = Ctx.Builder.CreateTransientTexture({Size.Width, Size.Height, 1,
                ERHIFormat::D32_SFloat, ERHITextureUsage::DepthStencilAttachment, "Test.DepthOnly"});
            Targets.DepthStencil = {Views.Main.SceneDepth.Texture, ERHILoadOp::Clear, ERHIStoreOp::Store};
            if (!Ctx.Builder.AddPass("Test.DepthOnly", Targets,
                [](IRDGPassBuilder& Pass, const FRHIRenderTargetLayout&) -> FRDGExecuteFn
                {
                    Pass.SetFlags(ERDGPassFlags::NeverCull);
                    return [](const FRDGPassContext&) {};
                })) Ctx.RequestAbort();
            return;
        }
        const auto Target = Ctx.Builder.CreateTransientTexture({Size.Width, Size.Height, 1,
            ERHIFormat::R16G16B16A16_SFloat, ERHITextureUsage::Sampled | ERHITextureUsage::ColorAttachment, "Test.HDR"});
        Views.Main.SceneColor = {Target, Alpha};
        Views.Captures.emplace_back().SceneColor = Views.Main.SceneColor;
        Targets[0] = {Target, ERHILoadOp::Clear, ERHIStoreOp::Store, Light};
        if (!Ctx.Builder.AddPass("Test.HDR", Targets, [](IRDGPassBuilder&, const FRHIRenderTargetLayout&) -> FRDGExecuteFn
        {
            return [](const FRDGPassContext&) {};
        })) Ctx.RequestAbort();
    }
};

struct FOutputFault final : IRenderFeature
{
    enum class EKind { None, Missing, Stale, Alias, SceneAlias, AlreadyEncoded, WrongExtent, NoSampler, BadAlpha };
    EKind Kind = EKind::None;
    FRDGTextureHandle Previous{};

    std::string_view GetName() const noexcept override { return "Test.OutputFault"; }
    std::int32_t GetOrder() const noexcept override { return 950; }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        auto& View = Ctx.Blackboard->Find<FRenderViews>()->Main;
        auto& Color = View.DisplayColor;
        using U = ERHITextureUsage;
        switch (Kind)
        {
        case EKind::None: Previous = Color.Texture; break;
        case EKind::Missing: Color.Texture = {}; break;
        case EKind::Stale: Color.Texture = Previous; break;
        case EKind::Alias: Color.Texture = Ctx.Builder.ImportRenderTarget("Output.Color"); break;
        case EKind::SceneAlias: Color.Texture = View.SceneColor.Texture; break;
        case EKind::AlreadyEncoded: View.OutputColor.Texture = Color.Texture; break;
        case EKind::WrongExtent:
            Color.Texture = Ctx.Builder.CreateTransientTexture({2, 2, 1, ERHIFormat::R8G8B8A8_UNorm, U::Sampled, "Test.Small"});
            break;
        case EKind::NoSampler:
            Color.Texture = Ctx.Builder.CreateTransientTexture({Extent.Width, Extent.Height, 1,
                ERHIFormat::R8G8B8A8_UNorm, U::ColorAttachment, "Test.NoSampler"});
            break;
        case EKind::BadAlpha: Color.Alpha = static_cast<ERenderAlpha>(255); break;
        }
    }
};

bool CheckFeatureContracts(FResolvedRenderCaps Caps)
{
    using FWindow = TOutputRenderFeature<FPresentOutputTraits>;
    using FCanvas = TUIRenderFeature<FUICanvasTraits>;
    using FWindowRenderer = TRenderFramework<RenderTests::FCanvas>;
    static_assert(!TRenderFramework<FOffscreen>::SupportsPipeline<FCanvas, FWindow>());
    static_assert(!FWindowRenderer::SupportsPipeline<FWindow>());
    static_assert(FWindowRenderer::SupportsFeature<FWindow>());
    static_assert(FWindowRenderer::SupportsPipeline<FCanvas, FWindow>());
    const auto Present = FPresentOutputTraits::Requirements;
    const auto Bloom = FDesktopPostProcessTraits::ForConfig({.BloomStrength = 1.f});
    if (!CheckRenderRequirements(FOutputTraits::Requirements, Caps) || CheckRenderRequirements(Present, Caps))
        return false;
    Caps.Raw.bSupportsDirectSwapchainRender = Caps.bDirectSwapchainActive = true;
    if (CheckRenderRequirements(Present, Caps)) return false; // no live surface
    Caps.bUseWindowSurface = true;
    if (!CheckRenderRequirements(Present, Caps)) return false;
    Caps.bDirectSwapchainActive = false;
    if (CheckRenderRequirements(Present, Caps)) return false;
    Caps.Raw.MaxPushConstantBytes = 3;
    if (CheckRenderRequirements(FOutputTraits::Requirements, Caps)) return false;
    Caps.Raw.MaxPushConstantBytes = 4;
    if (!CheckRenderRequirements(FOutputTraits::Requirements, Caps)
        || CheckRenderRequirements(FMobilePostProcessTraits::Requirements, Caps)
        || !CheckRenderRequirements(FLightweightPostProcessTraits::Requirements, Caps)) return false;
    Caps.Raw.MaxPushConstantBytes = 8;
    if (!CheckRenderRequirements(FMobilePostProcessTraits::Requirements, Caps)) return false;
    Caps.bUseWindowSurface = Caps.bDirectSwapchainActive = true;
    Caps.Raw.MaxPushConstantBytes = 12;
    if (!CheckRenderRequirements(FDesktopPostProcessTraits::Requirements, Caps)
        || !CheckRenderRequirements(FUIRenderTraits::Requirements, Caps)
        || CheckRenderRequirements(Bloom, Caps) || CheckRenderRequirements(Present, Caps))
        return false;
    Caps.Raw.MaxPushConstantBytes = 16;
    if (!CheckRenderRequirements(Bloom, Caps)) return false;
    Caps.Raw.MaxPushConstantBytes = 20;
    if (!CheckRenderRequirements(Present, Caps) || !CheckRenderRequirements(FOutputTraits::Requirements, Caps)) return false;
    Caps.Raw.ShaderFormat = ERHIShaderFormat::Dxil;
    if (CheckRenderRequirements(FUIRenderTraits::Requirements, Caps)
        || CheckRenderRequirements(Bloom, Caps) || CheckRenderRequirements(FOutputTraits::Requirements, Caps))
        return false;
    Caps.Raw.ShaderFormat = ERHIShaderFormat::SpirV;
    Caps.bUseShaderCompiler = false;
    return !CheckRenderRequirements(FUIRenderTraits::Requirements, Caps)
        && !CheckRenderRequirements(Bloom, Caps) && !CheckRenderRequirements(FOutputTraits::Requirements, Caps);
}

class FDrawOnlyApp final : public FEngineBase
{
    int OnRun() override
    {
        TPostProcessRenderFeature<FDesktopPostProcessTraits> Transform({.ToneMapping = EToneMapping::Reinhard, .ExposureEV = -1.f});
        TUIRenderFeature<FUICanvasTraits> Canvas({.CanvasClear = FRHIClearColor{}});
        TRenderFramework<FOffscreen> Renderer;
        if (!Renderer.AttachExternalFeature(&Canvas)
            || !Renderer.AddFeature<TOutputRenderFeature<FOutputTraits>>(FOutputConfig{.Encoding = EOutputEncoding::SRGB})
            || !Renderer.Initialize(WorkerPool(), {.InitialExtent = Extent})) return 1;
        if (!CheckFeatureContracts(Renderer.GetResolvedCaps())) return 31;
        auto& RDG = *Renderer.GetRDG();
        TaskSystem().Advance(1);
        const auto Slots = RDG.GetSlotCount();
        const auto First = Triangle(std::byte{255});
        const auto Second = Triangle(std::byte{128});
        if (!Slots) return 3;
        // 60 + 12 bytes uploaded into 64 + 16 bytes of geometry capacity.
        // A visible 1x1 atlas occupies four bytes on both a hit and a miss.
        constexpr std::uint64_t CanvasBytes = 8 * Extent.Width * Extent.Height;
        FRenderAllocation Grant{.Feature = &Canvas, .WorkItems = 72, .Bytes = CanvasBytes + 83};
        FRenderBudgetPlan Plan;
        Plan.Allocations = {&Grant, 1};
        const auto Before = Renderer.GetRHI()->GetCounters();
        if (Renderer.RenderFrame(TaskSystem(), {.UserFrameData = &First, .Budget = Plan})
            || !Grant.Usage.Rejected || Grant.Usage.Charged || Canvas.GetLastFrameStats().DrawCalls
            || Renderer.GetRHI()->GetCounters().BlockingUploads != Before.BlockingUploads) return 32;
        ++Grant.Bytes;
        for (const auto* Source : {&First, &Second, &First})
        {
            // Each page has the same revision. Every slot must upload once
            // on a producer change, then reuse the new page on its second graph.
            for (std::size_t I = 0; I < 2 * Slots; ++I)
            {
                if (!Renderer.RenderFrame(TaskSystem(), {.UserFrameData = Source, .Budget = Plan})) return 4;
                if (Grant.Usage.Bytes != Grant.Bytes || Grant.Usage.Charged != (I < Slots ? 76u : 72u)
                    || Grant.Usage.OverTarget != (I < Slots) || Grant.Usage.Rejected) return 33;
                const auto Stats = Canvas.GetLastFrameStats();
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
        Grant.Bytes = CanvasBytes + 88;
        bool Warmed = false;
        for (const auto* Source : {&AB, &BA, &AB, &Second, &Second})
        {
            for (std::size_t I = 0; I < Slots; ++I)
            {
                if (!Renderer.RenderFrame(TaskSystem(), {.UserFrameData = Source, .Budget = Plan})) return 7;
                const auto Stats = Canvas.GetLastFrameStats();
                if (Grant.Usage.Bytes != CanvasBytes + 80 + 4 * (*Source)->Atlases.size()
                    || Grant.Usage.Charged != 72 + 4 * Stats.AtlasUploads) return 34;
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
        // A 50% white triangle over a black UI-only canvas must reach sRGB 188.
        // Encoding first and blending in the target would produce 128.
        auto Half = std::make_shared<FUIDrawPacket>(*First);
        auto White = std::make_shared<FUIDrawAtlas>(*First->Atlases.front());
        White->RGBA.assign(4, std::byte{255});
        Half->Atlases.front() = std::move(White);
        for (auto& V : Half->Vertices) V.Color = 0x80FFFFFFu;
        const FUIDrawSnapshot HalfWhite = std::move(Half);
        for (const auto* Snapshot : {&HalfWhite, static_cast<const FUIDrawSnapshot*>(nullptr)})
        {
            Grant.Bytes = CanvasBytes + (Snapshot ? 84 : 0);
            auto Graph = Renderer.RenderFrame(TaskSystem(), {.UserFrameData = Snapshot, .Budget = Plan});
            if (Grant.Usage.Bytes != Grant.Bytes || (!Snapshot && Grant.Usage.Charged)) return 35;
            if (!Graph || !Renderer.WaitForSubmissions() || Renderer.GetLastCompileStats().ExecutedPassCount != 2) return 19;
            std::uint32_t W = 0, H = 0;
            std::vector<std::byte> Bytes;
            if (!RDG.ReadbackRenderTarget("Output.Color", Graph.Slot, W, H, Bytes)
                || W != Extent.Width || H != Extent.Height || Bytes.size() != W*H*4) return 20;
            for (std::size_t I = 0; I < 3; ++I)
                if (std::abs(std::to_integer<int>(Bytes[I]) - (Snapshot ? 188 : 0)) > 2
                    || Bytes[Bytes.size()-4+I] != std::byte{}) return 21;
            if (Bytes[3] != std::byte{255} || Bytes.back() != std::byte{255}) return 22;
        }

        // Full scene -> exposure -> screen UI -> one sRGB conversion. Keep
        // the same terminal output. A malformed input may never be submitted.
        if (!Renderer.DetachExternalFeature(&Canvas)) return 2;
        auto* Input = Renderer.AddFeature<FHDRProducer>();
        auto* Fault = Renderer.AddFeature<FOutputFault>();
        auto* Draw = Renderer.AddFeature<TUIRenderFeature<FUIRenderTraits>>();
        if (!Input || !Fault || !Draw || !Renderer.AttachExternalFeature(&Transform)) return 9;
        if (Renderer.AddFeature<TOutputRenderFeature<FOutputTraits>>()
            || Renderer.AddFeature<TOutputRenderFeature<FPresentOutputTraits>>()
            || Renderer.GetLastError().find("WindowSurface") == std::string_view::npos) return 10;

        Grant = {.Feature = Draw, .WorkItems = 0, .Bytes = 0};
        using FPixel = std::array<int, 4>;
        const auto Check = [&](FRHIExtent2D Size, FPixel Background, FPixel UI, unsigned Passes)
        {
            // One main view plus one capture. UI belongs to the main view
            // only and must not account for either upstream display target.
            Grant.Bytes = Input->Overlay ? 84 : 0;
            const auto Graph = Renderer.RenderFrame(TaskSystem(), {.TargetExtent = Size, .Budget = Plan});
            if (Grant.Usage.Bytes != Grant.Bytes || Grant.Usage.OverTarget != bool(Input->Overlay)) return false;
            if (!Graph || !Renderer.WaitForSubmissions() || Renderer.GetLastCompileStats().ExecutedPassCount != Passes)
                return false;
            const auto* V = Renderer.GetBlackboard().Find<FRenderViews>();
            if (!V || V->Captures.size() != 1 || V->Captures[0].DisplayColor.Texture.IsValid()
                || V->Captures[0].OutputColor.Texture.IsValid() || V->Main.OutputColor.Encoding != EOutputEncoding::SRGB
                || V->Main.OutputColor.Alpha != Input->Alpha
                || V->Main.DisplayColor.Texture == V->Main.OutputColor.Texture
                || V->Main.SceneColor.Texture == V->Main.DisplayColor.Texture
                || V->Main.OutputColor.Texture != Renderer.GetBlackboard().FindTexture("Output.Color")) return false;
            std::uint32_t W = 0, H = 0;
            std::vector<std::byte> Bytes;
            if (!RDG.ReadbackRenderTarget("Output.Color", Graph.Slot, W, H, Bytes)
                || W != Size.Width || H != Size.Height || Bytes.size() != W * H * 4) return false;
            const auto Pixel = [&](std::size_t Offset, FPixel Expected)
            {
                for (std::size_t I = 0; I < 4; ++I)
                {
                    const int Value = std::to_integer<int>(Bytes[Offset+I]);
                    if (std::abs(Value-Expected[I]) <= 2) continue;
                    std::fprintf(stderr, "Output byte %zu: %d, expected %d\n", Offset+I, Value, Expected[I]);
                    return false;
                }
                return true;
            };
            return Pixel(Bytes.size()-4, Background) && Pixel(0, UI);
        };

        // Reinhard((4,2,1)*.5) = (2/3,1/2,1/3). Overlay red=128/255 is
        // unaffected by EV=-1, and reaches 188 in the terminal target.
        constexpr FPixel Scene{213,188,156,255}, Tint{188,0,0,255};
        Input->Overlay = Second;
        Input->DepthOnly = true;
        if (!Renderer.RenderFrame(TaskSystem(), {.Budget = Plan}) || !Renderer.WaitForSubmissions()
            || Grant.Usage.Bytes || Grant.Usage.Charged || Grant.Usage.Rejected
            || Renderer.GetLastCompileStats().ExecutedPassCount != 1 || Draw->GetLastFrameStats().DrawCalls
            || Renderer.GetBlackboard().HasTexture("Output.Color")) return 23;
        Input->DepthOnly = false;
        if (!Check(Extent, Scene, Tint, 4)) return 11;
        using E = FOutputFault::EKind;
        for (auto Kind : {E::Missing, E::Stale, E::Alias, E::SceneAlias, E::AlreadyEncoded, E::WrongExtent, E::NoSampler, E::BadAlpha})
        {
            const auto Epoch = Renderer.GetRHI()->GetCurrentFrameEpoch();
            Fault->Kind = Kind;
            if (Renderer.RenderFrame(TaskSystem()) || Renderer.GetRHI()->GetCurrentFrameEpoch() != Epoch) return 12;
            Fault->Kind = E::None;
            if (!Check(Extent, Scene, Tint, 4)) return 13;
        }

        // Reassociate in linear light before encoding. Do not encode alpha.
        Input->Alpha = ERenderAlpha::Premultiplied;
        Input->Light = {2, 1, .5f, .5f};
        Input->Overlay.reset();
        constexpr FPixel Partial{156,137,113,128};
        if (!Check({17,11}, Partial, Partial, 3)) return 14;
        Input->Light = {1, 1, 1, 0};
        if (!Check({1,1}, {}, {}, 3)) return 15;

        Input->Light = {4,2,1,1};
        Input->Alpha = ERenderAlpha::Opaque;
        if (!Renderer.DetachExternalFeature(&Transform)
            || !Renderer.AddFeature<TPostProcessRenderFeature<FDesktopPostProcessTraits>>(FPostProcessConfig{
                .ToneMapping = EToneMapping::Reinhard, .ExposureEV = -1.f, .BloomStrength = 1.f})) return 16;
        // Uniform bloom adds (3,1.5,.75), including the odd/one-pixel edges.
        constexpr FPixel Glow{228,209,182,255};
        if (!Check({1,1}, Glow, Glow, 6) || !Check({17,11}, Glow, Glow, 6)) return 17;
        // Finite upstream energy can overflow the FP16 scene. Avoid inf / inf
        // in both the bright pass and the final Reinhard transform.
        Input->Light = {131072.f, 0, 0, 1};
        constexpr FPixel Red{255, 0, 0, 255};
        if (!Check({17,11}, Red, Red, 6)) return 24;
        const auto Counters = Renderer.GetRHI()->GetCounters();
        if (Counters.ValidationErrors || Counters.ValidationWarnings) return 18;
        std::puts("HDR + UI + output: encoding, alpha, bloom, resize and cancellation passed");
        return 0;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FDrawOnlyApp)
