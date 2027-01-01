// Copyright (c) 2026 Maho Engine contributors.
// A flat selection deliberately keeps total candidates variable and visible
// background, mesh, material table, viewport and number of batches fixed.
#include "../RenderTestPolicies.h"
#include <Core/Module/ServiceRegistry.h>
#include <EntryPoint.h>
#include <GPUDriven/GeometryRenderFeature.h>
#include <MaterialResolveRenderFeature/MaterialResolveRenderFeature.h>
#include <OutputRenderFeature/OutputRenderFeature.h>
#include <PostProcessRenderFeature/PostProcessRenderFeature.h>
#include <RenderFramework/RenderFramework.h>
#include <RenderScene/IRenderScene.h>
#include <Runtime/Async/TaskSystem.h>
#include <Runtime/EngineBase.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using namespace Maho::GPUDriven;
using FClock = std::chrono::steady_clock;
constexpr std::uint32_t Side = 128, Visible = 1000, Sparks = 100, Warmup = 32, Frames = 64;
constexpr std::uint64_t RowBytes = sizeof(FVertexObjectData) + sizeof(FCandidate);
constexpr FAssetGuid Mesh{1,1}, SparkStreamId{1,2}, Green{2,1}, Red{2,2};
constexpr std::array Materials{Green, Red};

double Elapsed(FClock::time_point Start)
{
    return std::chrono::duration<double, std::micro>(FClock::now() - Start).count();
}

void Require(bool Good, std::string_view What)
{
    if (!Good) throw std::runtime_error(std::string(What));
}

std::shared_ptr<const FScene> MakeScene(std::uint32_t StaticCount, std::shared_ptr<const FScene>& Edited)
{
    FMeshAssetMeta Meta;
    Meta.BoundsMin[0] = Meta.BoundsMin[1] = -1;
    Meta.BoundsMax[0] = Meta.BoundsMax[1] = 1;
    Meta.BoundingRadius = 1.415f;
    Meta.MaterialSlots = {{"Quad", Green}};
    Meta.Lods = {{0,4,6,0,1.f,{{0,6,0}}}};
    FStaticMeshLodPayload Quad;
    for (const FVec2 Point : {FVec2{-1,-1}, FVec2{1,-1}, FVec2{1,1}, FVec2{-1,1}})
    {
        auto& V = Quad.Vertices.emplace_back();
        V.Position[0] = Point.X;
        V.Position[1] = Point.Y;
        V.Normal[1] = 0;
        V.Normal[2] = 1;
    }
    Quad.Indices = {0,1,2,0,2,3};
    const FMeshSource Source{Mesh,0,&Meta,{&Quad,1},{}};
    const auto Capacity = StaticCount + Sparks;
    std::vector<FMeshInstance> Rows(Capacity);
    for (std::uint32_t I = 0; I < Capacity; ++I)
    {
        auto& Row = Rows[I];
        Row.Identity = {I+1,1};
        // Background on the left. Everything else starts outside the frustum.
        const auto X = I < Visible ? (2. * (I % 40 + 8) + 1.) / Side - 1. : 2.;
        Row.LocalTransform.Position = {X, (2. * (I / 40 % 25 + 8) + 1.) / Side - 1., .5};
        Row.LocalTransform.Scale = {.8f / Side, .8f / Side, 1};
        if (I >= StaticCount) Require(Row.OverrideMaterials.SetMaterial(0, Red), "spark material");
    }
    const FMeshInstanceStreamView View{SparkStreamId, 1, Rows};
    FInstancedStaticMeshProxy Pool{};
    Pool.Mesh = Mesh;
    Pool.Instances = {SparkStreamId, 0, Capacity, View.Revision};
    FRenderProxy Proxy{};
    Proxy.Object = 1;
    Proxy.Payload = Pool;
    Proxy.RelativeWorldAabb = {{-1,-1,.5f},{3,1,.5f}};
    auto Service = GetService<IRenderSceneService>();
    Require(bool(Service), "RenderScene service");
    const auto Release = [&](IRenderScene* Scene) { Service->DestroyScene(Scene); };
    std::unique_ptr<IRenderScene,decltype(Release)> Published(Service->CreateScene(ESpaceDimType::Space3D),Release);
    Require(Published && Published->Apply({{},{&Proxy,1},{}}), "instance publication");
    auto Backend = CreateBackend();
    Require(bool(Backend), "geometry backend");
    std::string Error;
    auto Packet = Backend->Build({Published->Snapshot(),{&Source,1},{&View,1},{},{},Materials}, Error);
    Require(bool(Packet), Error);
    Require(Packet->Batches.size() == 1 && Packet->Candidates.size() == Capacity
        && Packet->Objects.size() == Capacity, "one object and candidate per instance");
    // The kernel needs a unique writable row per candidate and a known suffix.
    for (std::uint32_t I = 0; I < Capacity; ++I)
    {
        const auto& Draw = Packet->Candidates[I].Draw;
        Require(Draw.ObjectIndex == I && Draw.MaterialIndex == (I >= StaticCount ? 1u : 0u), "unexpected candidate order");
    }
    if (StaticCount == Visible)
    {
        ++Pool.Instances.Revision;
        Proxy.Payload = Pool;
        Require(Published->Apply({{},{&Proxy,1},{}}), "instance update");
        FMeshInstanceTransformChange Move{Proxy.Key(), Rows.front().Identity, Rows.front().LocalTransform};
        Move.LocalTransform.Position.X = 121./Side - 1.;
        Edited = Backend->UpdateTransforms(*Packet, Published->Snapshot(), {&Move,1}, Error);
        Require(Edited && Edited->SharesRigidLayout(*Packet), Error);
    }
    return Packet;
}

// Every output word is written exactly once, including unchanged rows.
// Keep this as the full-stream reference if a sparse path becomes available.
static_assert(sizeof(FVertexObjectData) == 36 * sizeof(std::uint32_t)
    && offsetof(FVertexObjectData, World) == 0 && sizeof(FCandidate) == 64 && offsetof(FCandidate, Center) == 0);
struct FSparkKernel
{
    static constexpr FShaderGroupSize GroupSize{64,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Objects)
        MAHO_READ_BUFFER(Candidates)
        MAHO_WRITE_BUFFER(NewObjects)
        MAHO_WRITE_BUFFER(NewCandidates)
        MAHO_SHADER_VALUE(std::uint32_t, Limit)
        MAHO_SHADER_VALUE(std::uint32_t, First)
        MAHO_SHADER_VALUE(std::uint32_t, Tick)
        MAHO_SHADER_VALUE(std::uint32_t, Offset)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= Params.Limit) return;
    uint o = 36u * i, c = 16u * i, row = i + Params.Offset;
    uint so = 36u * row, sc = 16u * row;
    for (uint j=0u; j<12u; ++j) NewObjects[o+j] = Objects[so+j];
    for (uint j=14u; j<36u; ++j) NewObjects[o+j] = Objects[so+j];
    for (uint j=2u; j<16u; ++j) NewCandidates[c+j] = Candidates[sc+j];
    if (row >= Params.First) {
        uint k = row - Params.First;
        uvec2 xy = uvec2(72u + 2u*(k%10u) + (Params.Tick%8u), 36u + 2u*(k/10u));
        uvec2 p = floatBitsToUint((vec2(xy) + 0.5)/64.0 - 1.0);
        NewObjects[o+12u] = p.x;
        NewObjects[o+13u] = p.y;
        NewCandidates[c] = p.x;
        NewCandidates[c+1u] = p.y;
    } else {
        NewObjects[o+12u] = Objects[so+12u];
        NewObjects[o+13u] = Objects[so+13u];
        NewCandidates[c] = Candidates[sc];
        NewCandidates[c+1u] = Candidates[sc+1u];
    }
}
)glsl";
};

struct FSparkOperation final : IGeometryOperation
{
    TCompiledShader<FSparkKernel> Shader;
    std::uint32_t Tick{};
    FGeometryRowRange Rows{};
    FGeometryWriteRanges WriteRanges() const noexcept override { return {Rows,Rows}; }
    EGeometryStream Outputs() const noexcept override { return EGeometryStream::Objects | EGeometryStream::Candidates; }
    bool Record(const FRenderFrameContext& Ctx, const FGeometryStreams& In, const FGeometryStreams& Out) const override
    {
        if (In.ObjectCount != In.CandidateCount || In.ObjectCount < Sparks || Out.ObjectCount != Out.CandidateCount
            || Out.ObjectCount != (Rows.Count ? Rows.Count : In.ObjectCount)) return false;
        const FSparkKernel::FParameters Params{In.Objects, In.Candidates, Out.Objects, Out.Candidates,
            Out.ObjectCount, In.ObjectCount - Sparks, Tick, Rows.First};
        return Ctx.Builder.AddPass("Scale.Sparks", Ctx.Pipelines.GetOrCreateComputePipeline(Shader),
                                   Params, Dispatch2D({Out.ObjectCount,1}));
    }
};

struct FPolicy : RenderTests::FOfflineDriven
{
    // The RDG timing API exposes graphics-queue intervals. Keep dispatch and
    // raster on this queue so both arms cover the same measured work.
    static constexpr bool bPreferAsyncCompute = false;
    static constexpr bool bUseGpuTimings = true;
    static constexpr bool bRequireBindless = true;
    static constexpr bool bRequireMultiDrawIndirect = true;
    static constexpr bool bHasInlineFrameHooks = true;
    static void OnBeforeRecordInline(FRenderFrameContext& Ctx)
    {
        if (!Ctx.Blackboard || !Ctx.UserFrameData) return Ctx.RequestAbort();
        Ctx.Blackboard->Emplace<FView>(*static_cast<const FView*>(Ctx.UserFrameData));
        Ctx.UserFrameData = nullptr;
    }
};
using FRenderer = TRenderFramework<FPolicy>;
using FGeometry = TGeometryRenderFeature<TGeometryTraits<void, false>>;
using FSelection = TVisibilityRenderFeature<TVisibilityTraits<false,false,false>>;
using FRaster = TMaterialResolveRenderFeature<FGeometry,FSelection>;
static_assert(FRenderer::SupportsPipeline<FGeometry,FSelection,FRaster>());

class FProbe final : public IRenderFeature
{
    FRHIBufferDesc Desc{4, ERHIBufferUsage::TransferDst, ERHIMemoryUsage::GpuToCpu, "Scale.Count"};
    FRHIBufferHandle Buffer{};
public:
    FSceneUploadStats Stats{};
    enum class EFailure { None, Cancel, Admission, Record };
    EFailure Failure{};
    bool Capture{}, Rejected{};
    std::string_view GetName() const noexcept override { return "Scale.Probe"; }
    std::int32_t GetOrder() const noexcept override { return 601; }
    bool IsRequired() const noexcept override { return true; }
    bool OnAttach(const FRenderContext& Ctx) override
    {
        Buffer = Ctx.RHI->CreateBuffer(Desc);
        return Buffer.IsValid();
    }
    void OnDeviceFault() noexcept override { Buffer = {}; }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        Ctx.RHI->DestroyBuffer(Buffer);
        Buffer = {};
    }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        const auto* Out = Ctx.Blackboard->Find<FOutput>();
        if (!Out || Out->BatchCount != 1) return Ctx.RequestAbort();
        Stats = Out->Uploads;
        if (Failure == EFailure::Cancel)
        {
            Rejected = true;
            return Ctx.RequestAbort();
        }
        if (Failure == EFailure::Admission)
        {
            if (!Ctx.Builder.OnSlotReady([this] { Rejected = true; return false; })) Ctx.RequestAbort();
            return;
        }
        if (Failure == EFailure::Record)
        {
            if (!Ctx.Builder.AddPass("Scale.Fail", [](IRDGPassBuilder&) -> FRDGExecuteFn
            {
                return [](const FRDGPassContext&) { throw std::runtime_error("injected recording failure"); };
            }, ERDGPassFlags::NeverCull)) Ctx.RequestAbort();
            return;
        }
        if (!Capture) return;
        const auto Src = Out->Counts;
        const auto Dst = Ctx.Builder.ImportExternalBuffer(Desc.DebugName, Buffer, Desc, ERHIBufferState::TransferDst);
        if (!Ctx.Builder.AddPass("Scale.Verify", [=](IRDGPassBuilder& Pass) -> FRDGExecuteFn
        {
            if (!Pass.ReadBuffer(Src, ERHIBufferState::TransferSrc)
                || !Pass.WriteBuffer(Dst, ERHIBufferState::TransferDst)) return {};
            return [=](const FRDGPassContext& C)
            {
                C.CommandList.CopyBuffer(C.GetRHIBuffer(Src), C.GetRHIBuffer(Dst), sizeof(std::uint32_t));
            };
        }, ERDGPassFlags::NeverCull)) Ctx.RequestAbort();
    }
    void Verify(FRenderer& Renderer, IRHI& Device, std::size_t Slot, bool Enabled, std::uint32_t Tick,
                unsigned Camera, bool Edited) const
    {
        std::vector<std::byte> Pixels;
        std::uint32_t W{}, H{}, Count{};
        Require(Renderer.GetRDG()->ReadbackRenderTarget("Output.Color", Slot, W, H, Pixels)
            && W == Side && H == Side && Pixels.size() == Side*Side*4, "color readback");
        Require(Device.ReadbackBuffer(Buffer,std::as_writable_bytes(std::span(&Count,1))), "draw count readback");
        Require(Count == Visible + (Enabled ? Sparks : 0), "incorrect GPU survivor count");
        unsigned Greens = 0, Reds = 0, Changed = 0;
        for (std::size_t I = 0; I < Pixels.size(); I += 4)
        {
            const auto X = (I/4) % Side;
            if (Pixels[I+1] == std::byte{255})
            {
                ++Greens;
                if (X == 60 + Camera) ++Changed;
            }
            if (Pixels[I] != std::byte{255}) continue;
            const auto Left = 72 + Tick%8 + Camera;
            Require(X >= Left && X < Left + 20 && (X - Left)%2 == 0, "stale spark location");
            ++Reds;
        }
        Require(Greens == Visible && Reds == (Enabled ? Sparks : 0) && Changed == unsigned(Edited),
                "incorrect rendered pixel counts or stale prefix");
    }
};

struct FSeries
{
    std::vector<double> Values;
    void Add(double Value) { Values.push_back(Value); }
    double Rank(unsigned Percent) const
    {
        if (Values.empty()) return -1;
        auto Sorted = Values;
        std::ranges::sort(Sorted);
        return Sorted[(Sorted.size()*Percent+99)/100-1];
    }
};

struct FMeasurements
{
    FSeries Prepare, Submit, Graph, Operation, Merge;
    std::uint64_t LastGraph = 0, Generated = 0, Copied = 0, Resident = 0;
    std::uint32_t Passes = 0, Batches = 0;
    void Collect(FRenderer& Renderer, std::uint64_t First, bool Enabled)
    {
        const auto& Timings = Renderer.GetLastGpuTimings();
        if (Timings.empty() || Timings.front().GraphId < First || Timings.front().GraphId <= LastGraph) return;
        LastGraph = Timings.front().GraphId;
        // Delayed or partially available intervals cannot form a pass sum.
        if (Timings.size() != Passes) return;
        double Total = 0;
        bool Found = false;
        for (const auto& Time : Timings)
        {
            Require(Time.GraphId == LastGraph, "mixed GPU timing records");
            Total += Time.DurationMs * 1000.;
            if (Time.PassName == "GPUDriven.PatchRows") Merge.Add(Time.DurationMs * 1000.);
            if (Time.PassName == "Scale.Sparks")
            {
                Found = true;
                Operation.Add(Time.DurationMs * 1000.);
            }
        }
        Require(Found == Enabled, "spark pass timing does not match requested workload");
        Graph.Add(Total);
    }

    void Report(unsigned Background, bool Enabled) const
    {
        std::printf("ComputeScale static=%u sparks=%u mode=%s visible=%u frames=%zu warmup=%u"
            " prepare_p50_us=%.3f prepare_p95_us=%.3f advance_render_p50_us=%.3f advance_render_p95_us=%.3f"
            " gpu_samples=%zu gpu_pass_sum_p50_us=%.3f gpu_pass_sum_p95_us=%.3f"
            " spark_samples=%zu spark_p50_us=%.3f spark_p95_us=%.3f"
            " merge_p50_us=%.3f merge_p95_us=%.3f passes=%u submit_batches=%u generated_bytes_per_frame=%llu"
            " resident_upload=0 device_copy=%llu resident_bytes=%llu"
            " blocking_uploads=0 readbacks=0\n",
            Background, Enabled ? Sparks : 0, !Enabled ? "off" : Copied ? "range" : "full",
            Visible+(Enabled ? Sparks : 0), Submit.Values.size(), Warmup,
            Prepare.Rank(50), Prepare.Rank(95), Submit.Rank(50), Submit.Rank(95),
            Graph.Values.size(), Graph.Rank(50), Graph.Rank(95), Operation.Values.size(),
            Operation.Rank(50), Operation.Rank(95), Merge.Rank(50), Merge.Rank(95), Passes, Batches,
            static_cast<unsigned long long>(Generated), static_cast<unsigned long long>(Copied),
            static_cast<unsigned long long>(Resident));
    }
};

struct FWorkload
{
    FRenderer& Renderer;
    IRHI& Device;
    FTaskSystem& Tasks;
    FSparkOperation& Operation;
    FProbe& Probe;
    FView View{};

    FRDGExecution Frame(bool Enabled, std::uint32_t Tick, FMeasurements* Samples = nullptr)
    {
        const auto Begin = FClock::now();
        const IGeometryOperation* Op = &Operation;
        Operation.Tick = Tick;
        View.Operations = {&Op, Enabled ? 1u : 0u};
        const auto Number = Tasks.Frame()+1;
        Require(Tasks.Advance(Number).Frame == Number, "frame advance");
        const auto PrepareUs = Elapsed(Begin);
        auto Ticket = Renderer.RenderFrame(Tasks, {.UserFrameData = &View});
        View.Operations = {};
        if (!Ticket) throw std::runtime_error(std::string(Renderer.GetLastError()));
        if (Samples)
        {
            const auto Us = Elapsed(Begin);
            Samples->Submit.Add(Us);
            Samples->Prepare.Add(PrepareUs);
        }
        return Ticket;
    }

    void Verify(bool Enabled, std::uint32_t Tick, unsigned Camera = 0, bool Edited = false)
    {
        View.ViewProjection[12] = 2.f * Camera / Side;
        Probe.Capture = true;
        const auto Result = Frame(Enabled, Tick);
        Require(Renderer.WaitForSubmissions() && Result.GetStatus() == ERDGSubmitStatus::Accepted, "capture submit");
        Probe.Verify(Renderer, Device, Result.Slot, Enabled, Tick, Camera, Edited);
        Probe.Capture = false;
        View.ViewProjection[12] = 0;
    }

    void Reject(std::uint64_t Budget = UINT64_MAX)
    {
        const IGeometryOperation* Op = &Operation;
        View.Operations = {&Op,1};
        const auto Number = Tasks.Frame()+1;
        Require(Tasks.Advance(Number).Frame == Number, "reject advance");
        Require(!Renderer.RenderFrame(Tasks, {.UserFrameData=&View,.Budget={.Bytes=Budget}}), "expected rejection");
        View.Operations = {};
    }

    void Measure(bool Enabled, FMeasurements& Samples)
    {
        for (unsigned I = 0; I < Warmup; ++I) Frame(Enabled, I);
        Require(Renderer.WaitForSubmissions(), "warmup");
        const auto Before = Device.GetCounters();
        const auto Bytes = !Enabled ? 0 : RowBytes * (Operation.Rows.Count ? Operation.Rows.Count : View.Scene->Objects.size());
        const auto Copies = Enabled && Operation.Rows.Count ? Bytes : 0;
        std::array<FRDGExecution, Frames> Tickets;
        for (unsigned I = 0; I < Frames; ++I)
        {
            Tickets[I] = Frame(Enabled, I+Warmup, &Samples);
            Require(!Probe.Stats.ResidentUploadBytes && Probe.Stats.DeviceCopyBytes == Copies
                && Probe.Stats.GeneratedBytes == Bytes, "unexpected steady geometry traffic");
            const auto& Stats = Renderer.GetLastCompileStats();
            if (Samples.Passes) Require(Samples.Passes == Stats.ExecutedPassCount, "unstable pass count");
            Samples.Passes = Stats.ExecutedPassCount;
            Samples.Batches = Stats.SubmitBatchCount;
            Samples.Generated = Probe.Stats.GeneratedBytes;
            Samples.Copied = Probe.Stats.DeviceCopyBytes;
            Samples.Resident = Probe.Stats.DeviceResidentBytes;
            Samples.Collect(Renderer, Tickets.front().GraphId, Enabled);
        }
        Require(Renderer.WaitForSubmissions(), "measurement submit");
        for (const auto& T : Tickets)
            Require(T.GetStatus() == ERDGSubmitStatus::Accepted, "unaccepted graph");
        const auto After = Device.GetCounters();
        Require(Before.Readbacks == After.Readbacks && Before.BlockingUploads == After.BlockingUploads,
                "unexpected blocking transfer");
    }

    void Run(unsigned Background)
    {
        const auto Begin = FClock::now();
        std::shared_ptr<const FScene> Edited;
        View.Scene = MakeScene(Background, Edited);
        std::printf("ComputeScale static=%u scene_build_us=%.2f\n", Background, Elapsed(Begin));
        // Counter and image transfers are deliberately excluded from timing.
        Verify(false,0);
        Verify(true,0);
        Verify(true,7);
        const auto Base = Probe.Stats.DeviceResidentBytes;
        const auto Mirror = RowBytes * (Background+Sparks);
        Operation.Rows = {Background,Sparks};
        Verify(true,1);
        Require(Probe.Stats.DeviceCopyBytes == Mirror && Probe.Stats.DeviceResidentBytes == Base+Mirror,
                "expected cold slot seed");
        Verify(true,4);
        Verify(true,6,2);
        Require(Probe.Stats.DeviceCopyBytes == RowBytes*Sparks && !Probe.Stats.ResidentBuffersCreated, "expected slot reuse");
        if (Edited)
        {
            // The same layout and handles can refer to a new content version.
            const auto Original = View.Scene;
            View.Scene = Edited;
            using EFailure = FProbe::EFailure;
            for (auto Stage : {EFailure::Cancel,EFailure::Admission})
            {
                Probe.Rejected = false;
                Probe.Failure = Stage;
                Reject();
                Require(Probe.Rejected, "failed before injected cancellation");
            }
            Probe.Failure = EFailure::Record;
            const auto Failed = Frame(true,1);
            Require(!Renderer.GetRDG()->WaitForSubmissions() && Failed.GetStatus() == ERDGSubmitStatus::Failed
                && Failed.GetFailure().Stage == ERDGFailureStage::Recording, "expected recording failure");
            Probe.Failure = EFailure::None;
            Verify(true,2,0,true);
            Require(Probe.Stats.DeviceCopyBytes == Mirror, "failed slot retained partial seed");
            Verify(true,3,0,true);
            Require(Probe.Stats.DeviceCopyBytes == Mirror, "failed slot retained partial seed");
            Verify(true,1,2,true);
            Require(Probe.Stats.DeviceCopyBytes == RowBytes*Sparks, "recovered slot must reuse prefix");
            View.Scene = Original;
            Verify(true,0);
            Operation.Rows = {Background+1,Sparks};
            Reject();
            Operation.Rows = {Background-1,Sparks+1};
            Verify(true,2);
            Require(Probe.Stats.DeviceCopyBytes == Mirror, "range change must reseed");
            Operation.Rows = {Background,Sparks};
            View.Residency.DeviceGeometryBytes = Base+Mirror-1;
            Reject();
            View.Residency.DeviceGeometryBytes = UINT64_MAX;
            Reject(Base+Mirror+RowBytes*Sparks-1);
            Verify(true,5);
        }
        FRHIResourceInspectStats Before{}, After{};
        // BufferDestroys counts physical releases, not retire requests.
        // Color readback waits for a texture, not for every pending delete.
        // Drain outside the benchmark before comparing unaliased storage.
        Require(Device.WaitIdle(), "pre-retirement drain");
        Device.GetResourceInspectStats(Before);
        Verify(false,0);
        Verify(false,0);
        Require(Device.WaitIdle(), "retirement drain");
        Device.GetResourceInspectStats(After);
        std::printf("ComputeScale static=%u retired_buffers=%llu live_bytes_before=%llu live_bytes_after=%llu"
            " mirror_per_slot=%llu quarantine=%zu\n", Background,
            static_cast<unsigned long long>(After.BufferDestroys - Before.BufferDestroys),
            static_cast<unsigned long long>(Before.LiveBufferBytes),
            static_cast<unsigned long long>(After.LiveBufferBytes), static_cast<unsigned long long>(Mirror),
            After.DeferredDestroyQuarantine);
        Require(After.BufferDestroys >= Before.BufferDestroys + 4 && !After.DeferredDestroyQuarantine
            && Before.LiveBufferBytes >= After.LiveBufferBytes + 2*Mirror, "two mirrors per retired slot");
        Require(Probe.Stats.DeviceResidentBytes == Base && !Probe.Stats.GeneratedBytes && !Probe.Stats.DeviceCopyBytes,
                "unmodified scene must not reserve or copy private tables");
        FMeasurements Off, Full, Range;
        // Reverse the order in the second pair to reduce drift.
        Operation.Rows = {};
        Measure(false, Off);
        Measure(true, Full);
        Operation.Rows = {Background,Sparks};
        Measure(true, Range);
        Measure(true, Range);
        Operation.Rows = {};
        Measure(true, Full);
        Measure(false, Off);
        Verify(false,0);
        Off.Report(Background, false);
        Full.Report(Background, true);
        Range.Report(Background, true);
        Require(Full.Passes == Off.Passes+1 && Range.Passes == Off.Passes+2, "unexpected dispatch count");
        Require(Full.Resident == Base && Range.Resident == Base + Mirror, "mirror budget");
        for (const auto* On : {&Full,&Range})
            if (!Off.Graph.Values.empty() && !On->Graph.Values.empty())
                std::printf("ComputeScale static=%u mode=%s delta_advance_render_p50_us=%.3f delta_advance_render_p95_us=%.3f"
                    " delta_gpu_pass_sum_p50_us=%.3f delta_gpu_pass_sum_p95_us=%.3f\n", Background,
                    On == &Full ? "full" : "range", On->Submit.Rank(50) - Off.Submit.Rank(50),
                    On->Submit.Rank(95) - Off.Submit.Rank(95), On->Graph.Rank(50) - Off.Graph.Rank(50),
                    On->Graph.Rank(95) - Off.Graph.Rank(95));
    }
};

class FComputeScaleCases final : public FEngineBase
{
    int OnRun() override
    {
        auto Device = GetRHI();
        Require(bool(Device), "device");
        FGeometry Geometry({{Green,{0,1,0,1}}, {Red,{1,0,0,1}}});
        FSelection Selection;
        FRaster Raster;
        FPostProcessConfig PostConfig;
        PostConfig.ToneMapping = EToneMapping::Clamp;
        TPostProcessRenderFeature<FDesktopPostProcessTraits> Post(PostConfig);
        TOutputRenderFeature<FOutputTraits> Output;
        FProbe Probe;
        FSparkOperation Operation;
        FRenderer Renderer;
        FRenderFrameworkDesc Desc;
        Desc.DebugName = "ComputeScale";
        Desc.InitialExtent = {Side,Side};
        Desc.FramesInFlight = 2;
        if (!Renderer.Initialize(WorkerPool(), std::move(Desc)))
            throw std::runtime_error(std::string(Renderer.GetLastError()));
        Require(!Device->HasPresentationSurface() && Renderer.GetShaderCompiler() && Renderer.GetMaterial(), "capabilities");
        const auto& Caps = Renderer.GetResolvedCaps().Raw;
        Require(Caps.MaxIndirectDrawCount >= 100000 + Sparks && Caps.MaxComputeWorkGroupCount[0] >= (100000+Sparks+63)/64
            && Caps.MaxStorageBufferRange >= (100000+Sparks) * sizeof(FVertexObjectData), "capacity");
        std::string Error;
        const auto Begin = FClock::now();
        Operation.Shader = Renderer.GetShaderCompiler()->Compile<FSparkKernel>(Error);
        Require(bool(Operation.Shader), Error);
        const auto CompileUs = Elapsed(Begin);
        if (!Renderer.AttachExternalFeature(&Geometry)) throw std::runtime_error(std::string(Geometry.GetAttachError()));
        Require(Renderer.AttachExternalFeature(&Selection) && Renderer.AttachExternalFeature(&Raster)
            && Renderer.AttachExternalFeature(&Post) && Renderer.AttachExternalFeature(&Output)
            && Renderer.AttachExternalFeature(&Probe), "attach GPU Driven");
        FMaterialCompileDiagnostic Info{};
        while (Geometry.GetProgramState(&Info) == EMaterialPermutationState::Pending)
        {
            Require(FClock::now() - Begin < std::chrono::seconds(60), "material timeout");
            Renderer.GetMaterial()->PumpAsyncCompilations();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!Geometry.IsReady()) throw std::runtime_error(Info.Message + Info.RawCompilerLog);
        std::printf("ComputeScale shader_compile_us=%.2f attach_and_material_us=%.2f extent=%ux%u"
            " visible_background=%u spark_cpu_tasks=0 timing_unavailable=-1\n", CompileUs,
            Elapsed(Begin)-CompileUs, Side, Side, Visible);
        FWorkload Run{Renderer, *Device, TaskSystem(), Operation, Probe};
        for (const auto Count : {1000u,10000u,100000u}) Run.Run(Count);
        Require(!Device->GetCounters().ValidationErrors && !Device->GetCounters().ValidationWarnings, "graphics validation");
        Renderer.Shutdown();
        Require(!Device->IsInitialized() && Geometry.WasReleased(), "GPU resource shutdown");
        std::printf("ComputeScale passed counts, moving pixels, steady transfers and shutdown\n");
        return 0;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FComputeScaleCases)
