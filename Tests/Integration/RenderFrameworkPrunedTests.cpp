// Copyright (c) 2026 Maho Engine contributors.
// Build-time pruning verification test for `TRenderFramework<ERenderProfile::HeadlessCompute>`:
//   - Links ONLY `Log + Config + RHI + RDG` (ZERO `Material`, ZERO `ShaderCompiler`, ZERO `Window`!).
//   - Proves `TRenderFramework` is a pure, stage-free, shader-free mechanism scaffold:
//       * `GetMaterial() == nullptr`, `GetShaderCompiler() == nullptr`, `!GetRHI()->HasPresentationSurface()`
//       * Two `IRenderFeature`s collaborate via `FRenderBlackboard` (named RDG handles + typed struct)
//         while `FRDGBuilder` compiles the GPU DAG, derives exact image barriers, and executes real
//         Vulkan clear + copy/blit + GPU pixel readback with 0 validation errors
//       * Deterministic `GetOrder()` attach/record ordering & exact reverse-order `OnDetach()` teardown
//       * Clean R0-3 / R1-10 `Shutdown()` and module unload.
#include <EntryPoint.h>
#include <RenderFramework/RenderFramework.h>
#include <Runtime/EngineBase.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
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
    bool CreateOrResizeOutput(IRDGTargets& Rdg, FRHIExtent2D Extent, ERHIFormat Format)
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

// Exercise lazy and dynamic attachment independently of pass order. Keep the
// actual attach and record logs separate, so sorting one cannot hide a bug in the other.
struct FHistory
{
    std::string Lifetime;
    std::string Records;
    std::weak_ptr<int> BlackboardEntry;
    bool CleanAtDetach = true;
};

struct FAttachFailure {};
struct FResizeFailure {};

class FProbe final : public IRenderFeature
{
public:
    FProbe(FHistory& Events, std::string_view Id, std::int32_t Priority)
        : History(Events), Name(Id), Order(Priority) {}

    std::string_view GetName() const noexcept override { return Name; }
    std::int32_t GetOrder() const noexcept override { return Order; }
    FRenderRequirements GetRequirements() const noexcept override
    {
        return {.MinTextureDimension2D = Compatible ? 1u : UINT32_MAX};
    }

    bool OnAttach(const FRenderContext&) override
    {
        History.Lifetime += Name;
        if (Throw) throw FAttachFailure{};
        return !Reject;
    }
    void OnResize(const FRenderContext& Ctx, FRHIExtent2D Extent) override
    {
        if (Throw) throw FResizeFailure{};
        if (Ctx.CurrentExtent == Extent) { ++Resizes; LastResize = Extent; }
    }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        History.Records += Name;
        if (Name != "B") return;
        History.BlackboardEntry = Ctx.Blackboard->Emplace<std::shared_ptr<int>>(std::make_shared<int>(42));
        if (!Ctx.Builder.AddPass("Probe", [](IRDGPassBuilder&) -> FRDGExecuteFn
            { return [](const FRDGPassContext&) {}; }, ERDGPassFlags::NeverCull)) Ctx.RequestAbort();
    }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        History.CleanAtDetach &= History.BlackboardEntry.expired()
            && Ctx.RHI && Ctx.RHI->IsInitialized() && Ctx.RDG && Ctx.RDG->IsInitialized();
        History.Lifetime += static_cast<char>(Name.front() - 'A' + 'a');
    }

    bool Compatible = true;
    bool Throw = false;
    bool Reject = false;
    unsigned Resizes = 0;
    FRHIExtent2D LastResize{};

private:
    FHistory& History;
    std::string_view Name;
    std::int32_t Order;
};

struct FFullServices
{
    static constexpr std::string_view Name = "FullServices";
    static constexpr std::int32_t Order = 5;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements{.Material = true, .ShaderCompiler = true, .WindowSurface = true};
};

struct FServiceProbe final : TRenderFeatureBase<FFullServices>
{
    bool OnAttach(const FRenderContext&) override { Attached = true; return true; }
    void OnRecord(const FRenderFrameContext&) override {}
    bool Attached = false;
};

// The rejected branch must not instantiate a constructor or a linked backend.
struct FCompiledOut final : TRenderFeatureBase<FFullServices>
{
    FCompiledOut() = delete;
    void OnRecord(const FRenderFrameContext&) override {}
};

using FPrunedRenderer = TRenderFramework<ERenderProfile::HeadlessCompute>;
static_assert(std::is_same_v<FPrunedRenderer,
    TRenderFrameworkWithPolicy<TRenderTraits<ERenderProfile::HeadlessCompute>>>);
static_assert(!FPrunedRenderer::SupportsFeature<FServiceProbe>());
static_assert(TRenderFramework<ERenderProfile::Canvas2D>::SupportsFeature<FServiceProbe>());

struct FScopedPacket
{
    static constexpr bool bDeclarationOnly = true;
    std::shared_ptr<int> Value;
};
struct FReceipt { int Value = 0; };
struct FWriteTraits
{
    static constexpr std::string_view Name = "Write";
    static constexpr int Order = 1;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements{};
    using FProduces = std::tuple<FScopedPacket>;
    using FCompletion = std::tuple<FReceipt>;
};
struct FReadTraits
{
    static constexpr std::string_view Name = "Read";
    static constexpr int Order = 2;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements{};
    using FConsumes = std::tuple<FScopedPacket>;
    using FProduces = std::tuple<FReceipt>;
};
struct FWrite final : TRenderFeatureBase<FWriteTraits>
{
    std::weak_ptr<int> Pin;
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        auto& Item = Ctx.Blackboard->Emplace<FScopedPacket>();
        Item.Value = std::make_shared<int>(42);
        Pin = Item.Value;
        Ctx.Blackboard->RequireResult<FReceipt>();
    }
};
struct FRead final : TRenderFeatureBase<FReadTraits>
{
    unsigned Mode = 0;
    bool Pruned = false;
    bool RejectAttach = false;
    bool OnAttach(const FRenderContext&) override { return !RejectAttach; }
    FRenderRequirements GetRequirements() const noexcept override { return {.Material = Pruned}; }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        const auto* Data = Ctx.Blackboard->Find<FScopedPacket>();
        if (!Data || !Data->Value) return Ctx.RequestAbort();
        if (Mode == 1) return;
        Ctx.Blackboard->Emplace<FReceipt>(FReceipt{*Data->Value});
        if (Mode == 2) return Ctx.RequestAbort();
        if (Mode == 3) throw FAttachFailure{};
        if (!Ctx.Builder.AddPass("Read", [](IRDGPassBuilder&) -> FRDGExecuteFn
            { return [](const FRDGPassContext&) {}; }, ERDGPassFlags::NeverCull)) Ctx.RequestAbort();
    }
};

bool RunAssemblyTests(FTaskSystem& Tasks, const FWorkerPool& Pool)
{
    static_assert(!FPrunedRenderer::SupportsPipeline<FRead>());
    static_assert(!FPrunedRenderer::SupportsPipeline<FWrite>());
    static_assert(!FPrunedRenderer::SupportsPipeline<FWrite, FRead, FRead>());
    static_assert(!FPrunedRenderer::SupportsPipeline<FCompiledOut>());
    static_assert(FPrunedRenderer::SupportsPipeline<FRead, FWrite>());
    struct FMayThrow
    {
        explicit FMayThrow(int In) : Value(In) { if (!In) throw FAttachFailure{}; }
        int Value;
    };
    FRenderBlackboard Board;
    Board.RequireResult<FMayThrow>();
    try { Board.Emplace<FMayThrow>(0); CHECK(false); } catch (const FAttachFailure&) {}
    CHECK(!Board.HasRequiredResults() && !Board.Contains<FMayThrow>());
    Board.Emplace<FMayThrow>(42);
    try { Board.Emplace<FMayThrow>(0); CHECK(false); } catch (const FAttachFailure&) {}
    CHECK(Board.HasRequiredResults() && Board.Find<FMayThrow>()->Value == 42);
    FWrite Write, Duplicate;
    IRenderFeature* Erased = &Duplicate;
    FRead Read;
    FPrunedRenderer Renderer;
    Read.Pruned = true;
    CHECK(!Renderer.AssemblePipeline(Write, Read) && !Renderer.GetFeatureCount());
    Read.Pruned = false;
    CHECK(Renderer.AssemblePipeline(Read, Write) && Renderer.GetFeatureCount() == 2u);
    CHECK(!Renderer.AssemblePipeline(Write, Read) && !Renderer.DetachExternalFeature(&Read));
    CHECK(!Renderer.AttachExternalFeature(Erased) && !Renderer.AddFeature<FWrite>());
    CHECK(Renderer.GetFeatureCount() == 2u && Renderer.GetLastError().find("AssemblePipeline") != std::string_view::npos);
    Read.RejectAttach = true;
    FRenderFrameworkDesc Rejected{};
    Rejected.InitialExtent = {16,16};
    CHECK(!Renderer.Initialize(Pool, std::move(Rejected)));
    CHECK(Renderer.GetFeatureCount() == 2u && !Renderer.GetActiveFeatureCount());
    CHECK(!Renderer.AttachExternalFeature(Erased) && !Renderer.DetachExternalFeature(&Read));
    Read.RejectAttach = false;
    FRenderFrameworkDesc Desc{};
    Desc.InitialExtent = {16,16};
    CHECK(Renderer.Initialize(Pool, std::move(Desc)));
    CHECK(!Renderer.AttachExternalFeature(Erased) && !Renderer.AddFeature<FWrite>());
    CHECK(Renderer.GetActiveFeatureCount() == 2u && !Renderer.DetachExternalFeature(&Write));
    for (unsigned Mode : {0u, 1u, 0u, 2u, 0u, 3u, 0u})
    {
        Read.Mode = Mode;
        bool Threw = false;
        bool Submitted = false;
        try { Submitted = bool(Renderer.RenderFrame(Tasks)); }
        catch (const FAttachFailure&) { Threw = true; }
        CHECK(Submitted == (Mode == 0) && Threw == (Mode == 3));
        CHECK(Write.Pin.expired() && !Renderer.GetBlackboard().Contains<FScopedPacket>());
        const auto* Receipt = Renderer.GetBlackboard().Find<FReceipt>();
        if (Submitted) { CHECK(Receipt && Receipt->Value == 42); }
        else { CHECK(!Receipt && Renderer.GetBlackboard().GetTypedEntryCount() == 0); }
        if (Mode == 1) CHECK(Renderer.GetLastError().find("missing") != std::string_view::npos);
    }
    CHECK(Renderer.WaitForSubmissions());
    Renderer.Shutdown();
    CHECK(Renderer.AttachExternalFeature(Erased) && Renderer.DetachExternalFeature(Erased));
    CHECK(Renderer.AssemblePipeline(Write, Read));
    return true;
}

// No graphics resources are owned by these probes. Their sole purpose is to
// count work strictly attributable to capability preflight and callback dispatch.
struct FMetrics
{
    int Live = 0;
    bool Ordered = true;
    unsigned Queries = 0;
    unsigned Recordings = 0;
};

struct FReverseProbe final : IRenderFeature
{
    FReverseProbe(int Index, FMetrics& Stats) : Id(Index), Counts(Stats), Name("Reverse." + std::to_string(Id)) {}
    std::string_view GetName() const noexcept override { return Name; }
    std::int32_t GetOrder() const noexcept override { return -Id; }
    FRenderRequirements GetRequirements() const noexcept override
    {
        ++Counts.Queries;
        return {.MinTextureDimension2D = 64, .MinColorAttachments = 1};
    }
    bool OnAttach(const FRenderContext&) override { return Counts.Live++ == Id; }
    void OnRecord(const FRenderFrameContext&) override { ++Counts.Recordings; }
    void OnDetach(const FRenderContext&) noexcept override { Counts.Ordered &= --Counts.Live == Id; }
    int Id;
    FMetrics& Counts;
    std::string Name;
};

bool MeasureFeatureDispatch(FPrunedRenderer& Renderer, FTaskSystem& Tasks, FMetrics& Counts,
                            std::vector<std::string>& Events)
{
    using FClock = std::chrono::steady_clock;
    constexpr unsigned Warmup = 16, GraphCount = 128;
    constexpr int Probes = 2048;
    CHECK(Renderer.AddFeature<FClearColorFeature>(Events));
    CHECK(Renderer.AddFeature<FBlitToOutputFeature>(Events));
    const auto Batch = [&](unsigned Active)
    {
        Tasks.Advance(Tasks.Frame() + 1);
        const auto Queries = Counts.Queries;
        Events.clear();
        for (unsigned I = 0; I < Warmup; ++I) CHECK(Renderer.RenderFrame(Tasks));
        CHECK(Renderer.WaitForSubmissions());
        Counts.Recordings = 0;
        std::array<FRDGExecution, GraphCount> Results;
        const auto Start = FClock::now();
        for (auto& Result : Results)
        {
            Result = Renderer.RenderFrame(Tasks);
            CHECK(Result);
        }
        const auto Scheduled = FClock::now();
        CHECK(Renderer.WaitForSubmissions());
        const auto End = FClock::now();
        for (const auto& Result : Results) CHECK(Result.GetStatus() == ERDGSubmitStatus::Accepted);
        CHECK(Renderer.GetLastCompileStats().ExecutedPassCount == 2);
        CHECK(Counts.Queries == Queries && Counts.Recordings == GraphCount * Active);
        std::printf("FeatureDispatch active_probes=%u graphs=%u steady_queries=%u records=%u "
                    "schedule_avg_us=%.2f submission_tail_us=%.2f\n", Active, GraphCount,
                    Counts.Queries - Queries, Counts.Recordings,
                    std::chrono::duration<double, std::micro>(Scheduled - Start).count() / GraphCount,
                    std::chrono::duration<double, std::micro>(End - Scheduled).count());
        return true;
    };
    CHECK(Batch(0));

    // Dynamic reverse-order insertion reallocates both feature and lifetime
    // lists. Cold time includes registration, sorting, checking and attachment.
    const auto Start = FClock::now();
    for (int I = 0; I < Probes; ++I) CHECK(Renderer.AddFeature<FReverseProbe>(I, Counts));
    const auto Cold = std::chrono::duration<double, std::micro>(FClock::now() - Start).count();
    CHECK(Counts.Live == Probes && Counts.Queries >= static_cast<unsigned>(Probes));
    CHECK(Renderer.GetActiveFeatureCount() == static_cast<std::size_t>(Probes + 2));
    std::printf("FeaturePreflight probes=%d cold_queries=%u registration_total_us=%.2f\n", Probes, Counts.Queries, Cold);
    CHECK(Batch(Probes));
    CHECK(Renderer.SetFeatureEnabled("Reverse.0", false));
    CHECK(Batch(Probes - 1));
    CHECK(Renderer.SetFeatureEnabled("Reverse.0", true));
    CHECK(Batch(Probes));
    CHECK(!Renderer.GetRHI()->GetCounters().ValidationErrors);
    return true;
}

bool RunLifecycleTests(FTaskSystem& Tasks, const FWorkerPool& Pool)
{
    auto Device = GetRHI();
    auto RDG = GetRDGService();
    CHECK(Device && RDG && !Device->IsInitialized() && !RDG->IsInitialized());
    FRHIInitDesc DeviceDesc{};
    DeviceDesc.ParallelWorkerSlots = Pool.GetParallelSlotCount();
    CHECK(Device->Initialize(std::move(DeviceDesc)));

    FHistory Events;
    Events.Lifetime.reserve(64);
    FProbe A(Events, "A", 10), B(Events, "B", 20), C(Events, "C", 1), D(Events, "D", 20);
    FProbe E(Events, "E", 3), F(Events, "F", 30), G(Events, "G", 5);
    FProbe OtherD(Events, "D", 2);
    FMetrics Counts;
    std::vector<std::string> PerfEvents;
    PerfEvents.reserve(512);
    FPrunedRenderer Renderer;
    for (auto* Feature : {&B, &F, &D, &A, &E, &C}) CHECK(Renderer.AttachExternalFeature(Feature));
    CHECK(Renderer.SetFeatureEnabled("E", false));
    const auto Start = [&](bool DisableByProfile)
    {
        FRenderFrameworkDesc Desc{};
        Desc.bBorrowInitializedRHI = true;
        Desc.InitialExtent = {64, 64};
        if (DisableByProfile) Desc.DeviceProfile.DisabledOptionalFeatures.insert("C");
        return Renderer.Initialize(Pool, std::move(Desc));
    };
    const auto RolledBack = [&]
    {
        return Events.Lifetime == "ABFba" && Events.CleanAtDetach
            && !Renderer.IsInitialized() && !Renderer.GetRDG() && !Renderer.GetRHI()
            && Renderer.GetFeatureCount() == 6 && !Renderer.GetActiveFeatureCount()
            && !RDG->IsInitialized() && Device->IsInitialized();
    };

    D.Compatible = false;
    F.Reject = true;
    CHECK(!Start(true) && !Renderer.GetLastError().empty() && RolledBack());
    Events.Lifetime.clear();
    F.Reject = false;
    F.Throw = true;
    bool Caught = false;
    try { (void)Start(true); }
    catch (const FAttachFailure&) { Caught = true; }
    CHECK(Caught && RolledBack());

    // Profile suppression and compatibility are recomputed. Only the explicit
    // pre-initialize disable of E remains. Equal orders B and D are stable.
    Events.Lifetime.clear();
    F.Throw = false;
    D.Compatible = true;
    CHECK(Start(false) && Renderer.GetLastError().empty());
    CHECK(Events.Lifetime == "CABDF" && Renderer.GetActiveFeatureCount() == 5);
    CHECK(!Renderer.IsFeatureEnabled("E") && Renderer.IsFeatureEnabled("D") && Renderer.IsFeatureEnabled("C"));
    CHECK(Renderer.GetFeatureIncompatibility("D").empty());
    OtherD.Compatible = false;
    CHECK(Renderer.AttachExternalFeature(&OtherD));
    CHECK(!Renderer.SetFeatureEnabled("D", false));
    CHECK(Renderer.IsFeatureEnabled(D) && !Renderer.IsFeatureEnabled(OtherD));
    CHECK(Renderer.GetFeatureIncompatibility(D).empty());
    CHECK(Renderer.GetFeatureIncompatibility(OtherD).find("MaxTextureDimension2D") != std::string_view::npos);
    CHECK(!Renderer.SetFeatureEnabled(OtherD, true));
    CHECK(Renderer.SetFeatureEnabled(D, false) && Renderer.SetFeatureEnabled(D, true));
    CHECK(Renderer.DetachExternalFeature(&OtherD) && Renderer.IsFeatureEnabled("D"));
    G.Compatible = false;
    CHECK(Renderer.AttachExternalFeature(&G) && !Renderer.AttachExternalFeature(&G));
    CHECK(!Renderer.IsFeatureEnabled("G") && Renderer.GetActiveFeatureCount() == 5);
    CHECK(Renderer.GetFeatureIncompatibility("G").find("MaxTextureDimension2D") != std::string_view::npos);
    CHECK(!Renderer.SetFeatureEnabled("G", true) && Events.Lifetime == "CABDF");
    CHECK(Renderer.GetLastError().find("MaxTextureDimension2D") != std::string_view::npos);
    G.Compatible = true;
    CHECK(Renderer.SetFeatureEnabled("G", true) && Renderer.GetFeatureIncompatibility("G").empty());
    // Explicitly disabled at registration. Recheck when the first enable is requested.
    E.Compatible = false;
    CHECK(!Renderer.SetFeatureEnabled("E", true) && Events.Lifetime == "CABDFG");
    CHECK(Renderer.GetFeatureIncompatibility("E").find("MaxTextureDimension2D") != std::string_view::npos);
    E.Compatible = true;
    E.Throw = true;
    Caught = false;
    try { (void)Renderer.SetFeatureEnabled("E", true); }
    catch (const FAttachFailure&) { Caught = true; }
    CHECK(Caught && !Renderer.IsFeatureEnabled("E") && Renderer.GetActiveFeatureCount() == 6);
    E.Throw = false;
    CHECK(Renderer.SetFeatureEnabled("E", true));
    CHECK(Events.Lifetime == "CABDFGEE" && Renderer.GetActiveFeatureCount() == 7);

    const auto Previous = Renderer.GetCurrentExtent();
    constexpr FRHIExtent2D Next{82, 60};
    B.Throw = true;
    Caught = false;
    try { (void)Renderer.NotifyResize(Next); }
    catch (const FResizeFailure&) { Caught = true; }
    CHECK(Caught && Renderer.GetCurrentExtent() == Previous && !F.Resizes);
    Tasks.Advance(3);
    CHECK(A.LastResize == Next && !Renderer.RenderFrame(Tasks) && Events.Records.empty());
    CHECK(!Renderer.GetLastError().empty());
    B.Throw = false;
    // A resized and F did not. Even a request for the old size must notify everyone.
    CHECK(Renderer.NotifyResize(Previous));
    CHECK(A.LastResize == Previous && F.LastResize == Previous && A.Resizes == 2 && F.Resizes == 1);
    B.Throw = true;
    FRenderFrameParams ResizeParams{};
    ResizeParams.TargetExtent = Next;
    Caught = false;
    try { (void)Renderer.RenderFrame(Tasks, ResizeParams); }
    catch (const FResizeFailure&) { Caught = true; }
    CHECK(Caught && !Renderer.RenderFrame(Tasks) && Events.Records.empty());
    B.Throw = false;
    CHECK(Renderer.NotifyResize(Next) && F.Resizes == 2 && Renderer.GetCurrentExtent() == Next);
    CHECK(Renderer.GetLastError().empty());

    CHECK(Renderer.RenderFrame(Tasks) && Events.Records == "CEGABDF");
    CHECK(!Events.BlackboardEntry.expired());
    CHECK(Renderer.DetachExternalFeature(&B) && !Renderer.DetachExternalFeature(&B));
    CHECK(Events.CleanAtDetach && Events.BlackboardEntry.expired());
    CHECK(!Renderer.GetBlackboard().GetTypedEntryCount() && Renderer.GetFeatureCount() == 6);
    CHECK(Renderer.AttachExternalFeature(&B));
    CHECK(Events.Lifetime == "CABDFGEEbB");

    Events.Lifetime.clear();
    Events.Records.clear();
    CHECK(Renderer.RenderFrame(Tasks) && Events.Records == "CEGADBF");
    CHECK(Renderer.SetFeatureEnabled("G", false));
    Renderer.Shutdown();
    Renderer.Shutdown();
    CHECK(Events.Lifetime == "begfdac" && Events.CleanAtDetach && Events.BlackboardEntry.expired());
    CHECK(!Renderer.GetRHI() && !Renderer.GetRDG() && !Renderer.GetFeatureCount());
    CHECK(!RDG->IsInitialized() && Device->IsInitialized() && !Device->GetCounters().ValidationErrors);

    CHECK(Start(false));
    CHECK(MeasureFeatureDispatch(Renderer, Tasks, Counts, PerfEvents));
    Renderer.Shutdown();
    CHECK(Counts.Ordered && !Counts.Live);
    Device->ShutdownDevice();
    return true;
}

bool RunPrunedHeadlessTests(FTaskSystem& Tasks, const FWorkerPool& Pool)
{
    // Confirm Material, ShaderCompiler, and Window plugins are NOT installed in this binary at all!
    CHECK(!GetMaterialService());
    CHECK(!GetShaderCompiler());

    std::vector<std::string> EventLog;
    FServiceProbe Missing;
    FPrunedRenderer Renderer;
    // Type erasure cannot bypass service pruning. Reject this request even
    // before a device exists, preserving the registration list for reuse.
    CHECK(!Renderer.AddFeature<FCompiledOut>() && !Renderer.GetFeatureCount());
    IRenderFeature* Erased = &Missing;
    CHECK(!Renderer.AttachExternalFeature(Erased) && !Missing.Attached && !Renderer.GetFeatureCount());
    CHECK(Renderer.GetLastError().find("FullServices") != std::string_view::npos);
    for (const auto* Service : {"Material", "ShaderCompiler", "WindowSurface"})
        CHECK(Renderer.GetLastError().find(Service) != std::string_view::npos);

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
    CHECK(Renderer.GetRHI() != nullptr && !Renderer.GetRHI()->HasPresentationSurface());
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
        std::uint32_t W = 0, H = 0;
        std::vector<std::byte> Pixels;
        CHECK(Renderer.GetRDG()->ReadbackRenderTarget("HeadlessOutputRT", Slot, W, H, Pixels));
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
    CHECK(Renderer.WaitForSubmissions());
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
        CHECK(Renderer.WaitForSubmissions());

        CHECK(BlitFeat->ResizeCount == 1u);
        CHECK(BlitFeat->LastResizeExtent.Width == 128u && BlitFeat->LastResizeExtent.Height == 96u);
        CHECK(Renderer.GetCurrentExtent().Width == 128u && Renderer.GetCurrentExtent().Height == 96u);

        CHECK(BlitFeat->LastFrame == 2 && BlitFeat->LastGraphId > Snapshot.GraphId);
        CHECK(CheckOutput(BlitFeat->LastSlot, 128, 96, 204, 51, 26));
    }

    CHECK(Renderer.GetRHI()->GetCounters().ValidationErrors == 0u);

    Renderer.Shutdown();
    CHECK(!Renderer.IsInitialized());

    // Exact reverse-order detach: HeadlessBlitOutput (20) -> HeadlessClear (10)
    CHECK(EventLog.size() == 10u);
    CHECK(EventLog[8] == "Detach:HeadlessBlitOutput");
    CHECK(EventLog[9] == "Detach:HeadlessClear");

    CHECK(RunAssemblyTests(Tasks, Pool));
    CHECK(RunLifecycleTests(Tasks, Pool));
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
