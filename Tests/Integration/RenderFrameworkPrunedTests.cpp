// Copyright (c) 2026 Maho Engine contributors.
// Build-time pruning verification test for `TRenderFramework<ERenderProfile::HeadlessCompute>`:
//   - Links ONLY `Log + Config + RHI + RDG` (ZERO `Material`, ZERO `ShaderCompiler`, ZERO `Window`!).
//   - Proves `TRenderFramework` is a pure, stage-free, shader-free mechanism scaffold:
//       * `GetMaterial() == nullptr`, `GetShaderCompiler() == nullptr`, `GetRHI()->IsHeadless() == true`
//       * Two `IRenderFeature`s collaborate via `FRenderBlackboard` (named RDG handles + typed struct)
//         while `FRDGBuilder` compiles the GPU DAG, derives exact image barriers, and executes real
//         Vulkan clear + copy/blit + GPU pixel readback with 0 validation errors
//       * Deterministic `GetOrder()` attach/record ordering & exact reverse-order `OnDetach()` teardown
//       * Clean R0-3 / R1-10 `Shutdown()` and module unload.
#include <EntryPoint.h>
#include <RenderFramework/RenderFramework.h>
#include <Runtime/EngineBase.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace
{

using namespace Maho;

#define CHECK(Expr)                                                                                     \
    do                                                                                                  \
    {                                                                                                   \
        if (!(Expr))                                                                                    \
        {                                                                                               \
            std::fprintf(stderr, "RenderFrameworkPrunedTests FAILED at line %d: %s\n", __LINE__, #Expr);\
            return false;                                                                               \
        }                                                                                               \
    } while (false)

struct FFrameTintPayload
{
    FRHIClearColor ClearColor{ 0.25f, 0.50f, 0.75f, 1.0f };
};

struct FBlackboardTag
{
    std::uint64_t FrameSeen = 0;
};

// Upstream Feature (Order 10): creates an RDG transient color target, clears it using UserFrameData,
// and publishes both the RDG handle and a typed tag into `FRenderBlackboard`.
class FClearColorFeature final : public IRenderFeature
{
public:
    explicit FClearColorFeature(std::vector<std::string>& InLog) : Log(InLog) {}

    std::string_view GetName() const noexcept override { return "HeadlessClear"; }
    std::int32_t     GetOrder() const noexcept override { return 10; }

    bool OnAttach(const FRenderContext& Ctx) override
    {
        if (Ctx.RHI == nullptr || Ctx.RDG == nullptr || Ctx.Material != nullptr || Ctx.ShaderCompiler != nullptr)
        {
            return false;
        }
        Log.push_back("Attach:HeadlessClear");
        return true;
    }

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        Log.push_back("Record:HeadlessClear");
        const FFrameTintPayload* Payload = static_cast<const FFrameTintPayload*>(Ctx.UserFrameData);
        const FRHIClearColor Color = (Payload != nullptr)
            ? Payload->ClearColor
            : FRHIClearColor{ 1.0f, 0.0f, 0.0f, 1.0f };

        FRHITextureDesc Desc{};
        Desc.Width     = Ctx.TargetExtent.Width;
        Desc.Height    = Ctx.TargetExtent.Height;
        Desc.Format    = Ctx.Caps->ColorFormat;
        Desc.Usage     = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc;
        Desc.DebugName = "HeadlessTransientColor";

        const FRDGTextureHandle TransientTex = Ctx.Builder.CreateTransientTexture(Desc);
        Ctx.Blackboard->SetTexture("PrimaryColor", TransientTex);
        Ctx.Blackboard->Emplace<FBlackboardTag>(FBlackboardTag{ Ctx.FrameNumber });

        const FRHIExtent2D RenderArea = Ctx.TargetExtent;
        (void)Ctx.Builder.AddPass("ClearPrimaryColor",
            [TransientTex, Color, RenderArea](IRDGPassBuilder& PB) -> FRDGExecuteFn
            {
                (void)PB.WriteTexture(TransientTex, ERHITextureState::ColorAttachment);
                return [TransientTex, Color, RenderArea](const FRDGPassContext& Exec)
                {
                    FRHIRenderingColorAttachment Att{};
                    Att.Texture    = Exec.GetRHITexture(TransientTex);
                    Att.LoadOp     = ERHILoadOp::Clear;
                    Att.StoreOp    = ERHIStoreOp::Store;
                    Att.ClearValue = Color;

                    FRHIRenderingInfo Info{};
                    Info.RenderArea       = RenderArea;
                    Info.ColorAttachments = { &Att, 1 };
                    Exec.CommandList.BeginRendering(Info);
                    Exec.CommandList.EndRendering();
                };
            });
    }

    void OnDetach(const FRenderContext&) noexcept override
    {
        Log.push_back("Detach:HeadlessClear");
    }

private:
    std::vector<std::string>& Log;
};

// Downstream Feature (Order 20): owns a named persistent output RT, reads `PrimaryColor` from
// `FRenderBlackboard`, blits it into the persistent RT, and validates automatic RDG barrier derivation.
class FBlitToOutputFeature final : public IRenderFeature
{
public:
    explicit FBlitToOutputFeature(std::vector<std::string>& InLog) : Log(InLog) {}

    std::string_view GetName() const noexcept override { return "HeadlessBlitOutput"; }
    std::int32_t     GetOrder() const noexcept override { return 20; }

    bool OnAttach(const FRenderContext& Ctx) override
    {
        Log.push_back("Attach:HeadlessBlitOutput");
        return CreateOrResizeOutput(*Ctx.RDG, Ctx.CurrentExtent, Ctx.Caps->ColorFormat);
    }

    void OnResize(const FRenderContext& Ctx, FRHIExtent2D NewExtent) override
    {
        ++ResizeCount;
        LastResizeExtent = NewExtent;
        (void)CreateOrResizeOutput(*Ctx.RDG, NewExtent, Ctx.Caps->ColorFormat);
    }

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        Log.push_back("Record:HeadlessBlitOutput");
        LastFrame = Ctx.FrameNumber;
        LastGraphId = Ctx.Builder.GetGraphId();
        LastSlot = Ctx.Builder.GetSlot();
        const FRDGTextureHandle Src = Ctx.Blackboard->FindTexture("PrimaryColor");
        const FBlackboardTag*   Tag = Ctx.Blackboard->Find<FBlackboardTag>();
        if (!Src.IsValid() || Tag == nullptr || Tag->FrameSeen != Ctx.FrameNumber)
        {
            Ctx.RequestAbort();
            return;
        }

        const FRDGTextureHandle Dst = Ctx.Builder.ImportRenderTarget(
            "HeadlessOutputRT", ERHITextureState::Undefined);

        (void)Ctx.Builder.AddPass("BlitToOutputRT",
            [Src, Dst](IRDGPassBuilder& PB) -> FRDGExecuteFn
            {
                (void)PB.ReadTexture(Src, ERHITextureState::TransferSrc);
                (void)PB.WriteTexture(Dst, ERHITextureState::TransferDst);
                return [Src, Dst](const FRDGPassContext& Exec)
                {
                    Exec.CommandList.BlitTexture(
                        Exec.GetRHITexture(Src),
                        Exec.GetRHITexture(Dst),
                        false);
                };
            },
            ERDGPassFlags::NeverCull);
    }

    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        if (Ctx.RDG != nullptr)
        {
            (void)Ctx.RDG->DestroyRenderTarget("HeadlessOutputRT");
        }
        Log.push_back("Detach:HeadlessBlitOutput");
    }

    std::uint64_t LastFrame = 0;
    std::uint64_t LastGraphId = 0;
    std::size_t   LastSlot = 0;
    std::uint32_t ResizeCount = 0;
    FRHIExtent2D  LastResizeExtent{};

private:
    bool CreateOrResizeOutput(IRDGService& Rdg, FRHIExtent2D Extent, ERHIFormat Format)
    {
        FRHITextureDesc Desc{};
        Desc.Width     = Extent.Width;
        Desc.Height    = Extent.Height;
        Desc.Format    = Format;
        Desc.Usage     = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferDst | ERHITextureUsage::TransferSrc;
        Desc.DebugName = "HeadlessOutputRT";
        return Rdg.CreateOrResizeRenderTarget("HeadlessOutputRT", Desc);
    }

    std::vector<std::string>& Log;
};

bool RunPrunedHeadlessTests(FTaskSystem& Tasks, const FWorkerPool& Pool)
{
    // Confirm Material, ShaderCompiler, and Window plugins are NOT installed in this binary at all!
    CHECK(!GetMaterialService());
    CHECK(!GetShaderCompiler());

    std::vector<std::string> EventLog;
    TRenderFramework<ERenderProfile::HeadlessCompute> Renderer;

    // Register out of order (Order 20 before Order 10) to prove deterministic GetOrder() sorting.
    auto* BlitFeat  = Renderer.AddFeature<FBlitToOutputFeature>(EventLog);
    auto* ClearFeat = Renderer.AddFeature<FClearColorFeature>(EventLog);
    CHECK(BlitFeat != nullptr && ClearFeat != nullptr);
    CHECK(Renderer.GetFeatureCount() == 2u);

    FRenderFrameworkDesc Desc{};
    Desc.DebugName     = "PrunedHeadlessRenderer";
    Desc.InitialExtent = { 64u, 64u };
    Desc.FramesInFlight = 2;
    CHECK(Renderer.Initialize(Pool, std::move(Desc)));
    CHECK(Renderer.IsInitialized());
    CHECK(Renderer.GetRHI() != nullptr && Renderer.GetRHI()->IsHeadless());
    CHECK(Renderer.GetRDG() && Renderer.GetRDG()->GetSlotCount() == 2);
    CHECK(Renderer.GetMaterial() == nullptr);
    CHECK(Renderer.GetShaderCompiler() == nullptr);
    CHECK(Renderer.GetActiveFeatureCount() == 2u);
    CHECK(Tasks.Frame() == 0 && !Renderer.RenderFrame(Tasks));
    CHECK(!Renderer.GetLastError().empty());

    // Ascending order attach: HeadlessClear (10) -> HeadlessBlitOutput (20)
    CHECK(EventLog.size() == 2u);
    CHECK(EventLog[0] == "Attach:HeadlessClear");
    CHECK(EventLog[1] == "Attach:HeadlessBlitOutput");

    const auto CheckOutput = [&](std::size_t Slot, std::uint32_t Width, std::uint32_t Height, int R, int G, int B)
    {
        const auto OutTex = Renderer.GetRDG()->GetRenderTargetTexture("HeadlessOutputRT", Slot);
        CHECK(OutTex.IsValid());
        std::uint32_t W = 0, H = 0;
        std::vector<std::byte> Pixels;
        CHECK(Renderer.GetRHI()->ReadbackTexture(OutTex, W, H, Pixels, ERHITextureState::TransferDst));
        CHECK(W == Width && H == Height && Pixels.size() == W * H * 4u);
        CHECK(std::abs(std::to_integer<int>(Pixels[0]) - R) <= 2);
        CHECK(std::abs(std::to_integer<int>(Pixels[1]) - G) <= 2);
        CHECK(std::abs(std::to_integer<int>(Pixels[2]) - B) <= 2);
        CHECK(std::to_integer<int>(Pixels[3]) == 255);
        return true;
    };

    // Two graphs on the same task frame must keep separate targets without an intervening wait.
    Tasks.Advance(1);
    const FFrameTintPayload First{ { 0.25f, 0.50f, 0.75f, 1.0f } };
    const FFrameTintPayload Second{ { 0.75f, 0.25f, 0.50f, 1.0f } };
    FRenderFrameParams Render{};
    Render.UserFrameData = &First;
    CHECK(Renderer.RenderFrame(Tasks, Render));
    const auto FirstSlot = BlitFeat->LastSlot;
    const auto FirstId = BlitFeat->LastGraphId;
    CHECK(BlitFeat->LastFrame == 1 && FirstSlot < 2);
    Render.UserFrameData = &Second;
    CHECK(Renderer.RenderFrame(Tasks, Render));
    CHECK(Tasks.Frame() == 1 && BlitFeat->LastFrame == 1);
    CHECK(BlitFeat->LastGraphId > FirstId && BlitFeat->LastSlot < 2 && BlitFeat->LastSlot != FirstSlot);
    Tasks.Wait();
    CHECK(Renderer.WaitForSubmissions() && Renderer.GetRHI()->WaitIdle());
    FRDGGraphInspectSnapshot Snapshot{};
    CHECK(Renderer.GetRDG()->GetLastCompiledGraphSnapshot(Snapshot));
    CHECK(Snapshot.GraphId == BlitFeat->LastGraphId && Snapshot.Slot == BlitFeat->LastSlot);
    CHECK(Renderer.GetLastCompileStats().ExecutedPassCount == 2u);
    CHECK(EventLog.size() == 6u);
    CHECK(EventLog[2] == "Record:HeadlessClear" && EventLog[4] == EventLog[2]);
    CHECK(EventLog[3] == "Record:HeadlessBlitOutput" && EventLog[5] == EventLog[3]);
    CHECK(CheckOutput(FirstSlot, 64, 64, 64, 128, 191));
    CHECK(CheckOutput(BlitFeat->LastSlot, 64, 64, 191, 64, 128));

    // Frame 2: dynamic TargetExtent change triggers OnResize automatically!
    {
        Tasks.Advance(2);
        FFrameTintPayload Payload{};
        Payload.ClearColor = { 0.80f, 0.20f, 0.10f, 1.0f };

        FRenderFrameParams Params{};
        Params.TargetExtent  = { 128u, 96u };
        Params.UserFrameData = &Payload;
        CHECK(Renderer.RenderFrame(Tasks, Params));
        Tasks.Wait();
        CHECK(Renderer.WaitForSubmissions() && Renderer.GetRHI()->WaitIdle());

        CHECK(BlitFeat->ResizeCount == 1u);
        CHECK(BlitFeat->LastResizeExtent.Width == 128u && BlitFeat->LastResizeExtent.Height == 96u);
        CHECK(Renderer.GetCurrentExtent().Width == 128u && Renderer.GetCurrentExtent().Height == 96u);

        CHECK(BlitFeat->LastFrame == 2 && BlitFeat->LastGraphId > Snapshot.GraphId);
        CHECK(CheckOutput(BlitFeat->LastSlot, 128, 96, 204, 51, 26));
    }

    CHECK(Renderer.GetRHI()->GetValidationErrorCount() == 0u);

    Renderer.Shutdown();
    CHECK(!Renderer.IsInitialized());

    // Exact reverse-order detach: HeadlessBlitOutput (20) -> HeadlessClear (10)
    CHECK(EventLog.size() == 10u);
    CHECK(EventLog[8] == "Detach:HeadlessBlitOutput");
    CHECK(EventLog[9] == "Detach:HeadlessClear");

    std::printf("MahoRenderFrameworkPrunedTests: ALL PASSED\n");
    return true;
}

class FRenderFrameworkPrunedTestApp final : public Maho::FEngineBase
{
protected:
    int OnRun() override
    {
        return RunPrunedHeadlessTests(TaskSystem(), WorkerPool()) ? 0 : 1;
    }
};

} // namespace

MAHO_IMPLEMENT_ENGINE(FRenderFrameworkPrunedTestApp)
