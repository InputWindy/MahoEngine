// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include "VirtualGeometry.h"
#include "VirtualGeometryData.h"
#include "VirtualGeometryShaders.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace Maho::GPUDriven
{
namespace
{
// The tangent formula uses an orthographic view or a centered perspective
// projection with unit w axis. Off-center and oblique projections keep
// the homogeneous eight-corner test. Check this once per view.
bool SupportsSphereProjection(const FShaderMatrix4& M)
{
    const auto Dot = [&](unsigned A, unsigned B)
    {
        return double(M[A])*M[B] + double(M[4+A])*M[4+B] + double(M[8+A])*M[8+B];
    };
    const auto W = Dot(3, 3);
    if (W == 0) return M[15] == 1;
    if (std::abs(W - 1.) > 1.e-6) return false;
    for (unsigned Axis : {0u, 1u})
    {
        const auto Norm = std::sqrt(Dot(Axis, Axis));
        if (Norm < 1.e-6 || std::abs(Dot(Axis, 3)) > 1.e-6 * Norm) return false;
    }
    return true;
}
} // namespace

struct FVirtualPrograms
{
    TCompiledShader<VirtualDetail::FReset> Reset;
    TCompiledShader<VirtualDetail::FInstances> Instances;
    TCompiledShader<VirtualDetail::FArguments> Arguments;
    TCompiledShader<VirtualDetail::FNodes> Nodes;
    TCompiledShader<VirtualDetail::FClusters> Clusters;
    TCompiledShader<VirtualDetail::FFeedback> Feedback;
};

bool FVirtualGeometryPasses::Initialize(const FRenderContext& Context)
{
    if (!Context.ShaderCompiler || Programs) return false;
    auto Next = std::make_shared<FVirtualPrograms>();
    auto& Compiler = *Context.ShaderCompiler;
    std::string Error;
    if (!(Next->Reset = Compiler.Compile<VirtualDetail::FReset>(Error))
        || !(Next->Instances = Compiler.Compile<VirtualDetail::FInstances>(Error))
        || !(Next->Arguments = Compiler.Compile<VirtualDetail::FArguments>(Error))
        || !(Next->Nodes = Compiler.Compile<VirtualDetail::FNodes>(Error))
        || !(Next->Clusters = Compiler.Compile<VirtualDetail::FClusters>(Error))
        || !(Next->Feedback = Compiler.Compile<VirtualDetail::FFeedback>(Error))) return false;
    Programs = std::move(Next);
    return true;
}

bool FVirtualGeometryPasses::Record(const FRenderFrameContext& Context, const FView& View,
                                    FVirtualBuffers Buffers, FVirtualGeometryOutput& Output) const
{
    using namespace VirtualDetail;
    using U = ERHIBufferUsage;
    using B = ERHIBufferState;
    Output = {};
    if (!View.VirtualGeometry) return true;
    const auto& Input = *View.VirtualGeometry;
    if (!Programs || !Context.Caps || !Input.Packet || !Input.Packet->Records || Input.Packet->Records->Scene != View.Scene
        || Input.Scene != View.Scene || !View.Scene || Input.FeedbackBytes != Input.Packet->Records->FeedbackBytes()
        || !std::ranges::all_of(Input.Eye, [](float V) { return std::isfinite(V); })) return false;
    const auto& Data = *Input.Packet->Records;
    float Displacement = 0;
    if (View.Visibility)
    {
        for (const auto& Program : View.Visibility->Programs)
        {
            const auto Limit = Data.WindLimit.find(Program.Material);
            if (Limit == Data.WindLimit.end()) continue;
            const float Radius = 1.5f * std::abs(Program.Wind[0]);
            if (!std::isfinite(Radius) || Radius > Limit->second) return false;
            Displacement = std::max(Displacement, Radius);
        }
    }
    const auto& Caps = Context.Caps->Raw;
    auto& Graph = Context.Builder;
    const auto Flags = Context.Caps->bAsyncComputeActive ? ERDGPassFlags::AsyncCompute : ERDGPassFlags::None;
    const auto NodeCount = static_cast<std::uint32_t>(Data.Nodes.size());
    const auto NumInstances = static_cast<std::uint32_t>(Data.Instances.size());
    const auto NumCandidates = static_cast<std::uint32_t>(Data.InitialMask.size());
    const auto NumPages = static_cast<std::uint32_t>(Data.Parents.size());
    const auto Width = std::max({NodeCount, NumInstances, NumPages, NumCandidates,
                                 static_cast<std::uint32_t>(Data.Clusters.size()), 4u});
    const auto QueueWords = 4ull + 2ull * NodeCount + Data.Clusters.size() + NumInstances;
    if ((Width + 63ull) / 64u > Caps.MaxComputeWorkGroupCount[0] || QueueWords > UINT32_MAX
        || Caps.MaxPushConstantBytes < 96u || !NodeCount || !NumCandidates || !NumInstances) return false;

    const auto Allocate = [&](std::string_view Name, std::uint64_t Words, U Usage = U::None) -> FRDGBufferHandle
    {
        const auto Bytes = Words * sizeof(std::uint32_t);
        if (!Bytes || Bytes > Caps.MaxStorageBufferRange) return {};
        return Graph.CreateTransientBuffer({Bytes, Usage | U::Storage, ERHIMemoryUsage::GpuOnly, Name});
    };
    const auto [Instances, Nodes, Clusters, Ownership] = Buffers;
    const auto Work = Allocate("Nano.Queue", QueueWords);
    const auto Args = Allocate("Nano.Dispatch", 3, U::Indirect);
    const auto Hits = Allocate("Nano.PageHits", std::max(NumPages, 1u));
    // Animated displacement is covered by the anchor AABB. A supported
    // static cut can instead write one sphere per resident cluster behind
    // its existing mask. No extra bindings for either shader.
    const auto WithSpheres = NumCandidates + 4ull * Data.SphereCount;
    const bool Spheres = Data.SphereCount && Displacement == 0 && !View.DepthOnly && View.Occlusion
        && View.Occlusion->Previous.IsValid() && SupportsSphereProjection(View.ViewProjection)
        && WithSpheres <= Caps.MaxStorageBufferRange / sizeof(std::uint32_t);
    const auto Mask = Allocate("Nano.Mask", Spheres ? WithSpheres : NumCandidates, U::TransferSrc);
    const auto Feedback = Allocate("Nano.Feedback", std::uint64_t{NumPages} + KVirtualFeedbackHeader, U::TransferSrc);
    if (!Instances.IsValid() || !Nodes.IsValid() || !Clusters.IsValid() || !Ownership.IsValid()
        || !Work.IsValid() || !Args.IsValid() || !Hits.IsValid() || !Mask.IsValid() || !Feedback.IsValid())
        return false;

    auto& Pipelines = Context.Pipelines;
    if (!Graph.AddPass("GPUDriven.NanoReset", Pipelines.GetOrCreateComputePipeline(Programs->Reset),
        FReset::FParameters{Work, Hits, Ownership, Mask, NumPages, NumCandidates},
        Dispatch2D({std::max({4u, NumPages, NumCandidates}), 1}), Flags)) return false;
    if (!Graph.AddPass("GPUDriven.NanoInstanceCull", Pipelines.GetOrCreateComputePipeline(Programs->Instances),
        FInstances::FParameters{Instances, Nodes, Work, View.ViewProjection, NumInstances, View.VisibilityMask, Displacement, View.LodScale},
        Dispatch2D({NumInstances, 1}), Flags)) return false;

    const auto Arguments = Pipelines.GetOrCreateComputePipeline(Programs->Arguments);
    const auto Traversal = Pipelines.GetOrCreateComputePipeline(Programs->Nodes);
    const auto DispatchQueue = [&](std::uint32_t Selector)
    {
        return Graph.AddPass("GPUDriven.NanoArgs", Arguments, FArguments::FParameters{Work, Args, Selector},
            Dispatch2D({1, 1}), Flags);
    };
    const auto Indirect = [](FComputePassContext& Cmd, const auto& P) { Cmd.DispatchIndirect(P.Args); };
    for (std::uint32_t Depth = 0; Depth < Data.Levels; ++Depth)
    {
        const auto From = Depth & 1u;
        if (!DispatchQueue(From)
            || !Graph.AddPass("GPUDriven.NanoNodeBfs", Traversal,
                FNodes::FParameters{Nodes, Work, Hits, View.ViewProjection, NodeCount, From, Displacement, View.LodScale, Args},
                Indirect, Flags)) return false;
    }
    // Eye.w selects forward depth (-1), reverse depth (0), or a reverse
    // depth color view publishing precise HZB spheres (+1).
    const float Mode = View.DepthOnly && !View.DepthOnly->ReverseZ ? -1.f : Spheres ? 1.f : 0.f;
    const FShaderFloat4 Eye{Input.Eye[0], Input.Eye[1], Input.Eye[2], Mode};
    if (!DispatchQueue(2u)
        || !Graph.AddPass("GPUDriven.NanoClusterCull", Pipelines.GetOrCreateComputePipeline(Programs->Clusters),
            FClusters::FParameters{Clusters, Work, Mask, Hits, View.ViewProjection, Eye, View.VisibilityMask, NodeCount,
                Displacement, Args},
            Indirect, Flags)) return false;
    if (!Graph.AddPass("GPUDriven.StreamingFeedback", Pipelines.GetOrCreateComputePipeline(Programs->Feedback),
        FFeedback::FParameters{Hits, Work, Feedback, static_cast<std::uint32_t>(Input.Packet->Revision),
            static_cast<std::uint32_t>(Input.Packet->Revision >> 32), NumPages},
        Dispatch2D({std::max(NumPages, 1u), 1}), Flags)) return false;

    if (Input.FeedbackDestination.IsValid())
    {
        const auto Size = Input.FeedbackBytes;
        const FRHIBufferDesc Desc{Size, U::TransferDst, ERHIMemoryUsage::GpuToCpu, "Nano.Readback"};
        const auto Target = Graph.ImportExternalBuffer(Desc.DebugName, Input.FeedbackDestination, Desc, B::TransferDst);
        if (!Graph.AddPass("GPUDriven.PublishFeedback", [=](IRDGPassBuilder& Pass) -> FRDGExecuteFn
        {
            if (!Pass.ReadBuffer(Feedback, B::TransferSrc) || !Pass.WriteBuffer(Target, B::TransferDst)) return {};
            return [=](const FRDGPassContext& Ctx)
            {
                Ctx.CommandList.CopyBuffer(Ctx.GetRHIBuffer(Feedback), Ctx.GetRHIBuffer(Target), Size);
            };
        }, ERDGPassFlags::NeverCull)) return false;
    }
    Output = {Mask, Feedback, Input.FeedbackBytes, Spheres};
    return true;
}
} // namespace Maho::GPUDriven
