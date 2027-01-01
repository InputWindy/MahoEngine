// Copyright (c) 2026 Maho Engine contributors.
#pragma once

namespace GeneratedInstances
{
constexpr std::uint32_t Capacity = 100000;
static_assert(offsetof(FCandidate, VisibilityMask) == 13 * sizeof(std::uint32_t)
    && offsetof(FVertexObjectData, Padding) == 33 * sizeof(std::uint32_t));

// Reserve a single mesh section once. All CPU transforms and bounds are
// outside the frustum, so neither table can be accidentally used as output.
std::shared_ptr<const FScene> CubePool()
{
    FMeshAssetMeta Meta;
    FStaticMeshLodPayload Lod;
    for (unsigned Axis = 0; Axis < 3; ++Axis)
    {
        Meta.BoundsMin[Axis] = -1;
        Meta.BoundsMax[Axis] = 1;
    }
    Meta.BoundingRadius = 2;
    Meta.MaterialSlots = {{"Cube", Right}};
    Meta.Lods = {{0, 8, 36, 0, 1.f, {{0, 36, 0}}}};
    for (unsigned I = 0; I < 8; ++I)
    {
        auto& V = Lod.Vertices.emplace_back();
        for (unsigned Axis = 0; Axis < 3; ++Axis) V.Position[Axis] = I & (1u << Axis) ? 1.f : -1.f;
        V.Normal[1] = 0;
        V.Normal[2] = 1;
    }
    Lod.Indices = {0,2,3, 0,3,1, 4,5,7, 4,7,6, 0,4,6, 0,6,2,
                   1,3,7, 1,7,5, 0,1,5, 0,5,4, 2,6,7, 2,7,3};
    const FMeshSource Source{Mesh, 0, &Meta, {&Lod, 1}, {}};
    const std::vector<FMeshInstance> Slots(Capacity);
    const FMeshInstanceStreamView Stream{InstanceStreamId, 1, Slots};
    FInstancedStaticMeshProxy Pool{};
    Pool.Mesh = Mesh;
    Pool.Instances = {InstanceStreamId, 0, Capacity, Stream.Revision};
    FRenderProxy Proxy{};
    Proxy.Object = 1;
    Proxy.Payload = Pool;
    Proxy.RelativePosition.X = 4;
    Proxy.RelativeWorldAabb = {{3,-1,-1}, {5,1,1}};
    Proxy.VisibilityMask = Instances;
    const auto Backend = CreateBackend();
    EXPECT(Backend);
    std::string Error;
    auto Packet = Backend->Build({Publish({&Proxy, 1}), {&Source, 1}, {&Stream, 1}, {}, {}, Materials}, Error);
    if (!Packet) std::fprintf(stderr, "Instance pool failed: %s\n", Error.c_str());
    EXPECT(Packet && Packet->Batches.size() == 1 && Packet->Vertices.size() == 8
        && Packet->Candidates.size() == Capacity && Packet->Objects.size() == Capacity);
    return Packet;
}

// Tick controls the resolution of a growing grid. The second dispatch
// translates the first result without knowing the grid or its active count.
struct FGridCS
{
    static constexpr FShaderGroupSize GroupSize{64,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(SrcObjects)
        MAHO_READ_BUFFER(SrcCandidates)
        MAHO_WRITE_BUFFER(DstObjects)
        MAHO_WRITE_BUFFER(DstCandidates)
        MAHO_SHADER_VALUE(std::uint32_t, Limit)
        MAHO_SHADER_VALUE(std::uint32_t, Tick)
        MAHO_SHADER_VALUE(float, Shift)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= Params.Limit) return;
    uint c = 16u*i;
    uint o = 36u*SrcCandidates[c+8u];
    for (uint j=0u;j<36u;++j) DstObjects[o+j] = SrcObjects[o+j];
    for (uint j=0u;j<16u;++j) DstCandidates[c+j] = SrcCandidates[c+j];
    if (Params.Shift != 0.0) {
        DstObjects[o+12u] = floatBitsToUint(uintBitsToFloat(SrcObjects[o+12u]) + Params.Shift);
        DstCandidates[c] = floatBitsToUint(uintBitsToFloat(SrcCandidates[c]) + Params.Shift);
        return;
    }
    uvec2 grid = uvec2(16u,10u) * min(Params.Tick,25u);
    if (i >= grid.x * grid.y) {
        DstCandidates[c+13u] = 0u;
        return;
    }
    vec2 cell = vec2(i % grid.x, i / grid.x);
    vec3 p = vec3(vec2(-0.75,-0.25) + (cell+0.5) * 0.5/vec2(grid),0.5);
    vec3 radius = vec3(0.25/vec2(grid),0.03125);
    for (uint k=0u;k<3u;++k) {
        DstObjects[o+5u*k] = floatBitsToUint(radius[k]);
        DstObjects[o+12u+k] = floatBitsToUint(p[k]);
        DstCandidates[c+k] = floatBitsToUint(p[k]);
        DstCandidates[c+4u+k] = floatBitsToUint(radius[k]);
    }
    // Anonymous slots carry no proof that a previous particle survived.
    DstObjects[o+35u] = 0xffffffffu;
}
)glsl";
};

struct FGridOperation final : IGeometryOperation
{
    explicit FGridOperation(const TCompiledShader<FGridCS>& InShader) : Shader(InShader) {}
    const TCompiledShader<FGridCS>& Shader;
    std::uint32_t Tick = 0;
    float Shift = 0;
    EGeometryStream Outputs() const noexcept override
    {
        return EGeometryStream::Objects | EGeometryStream::Candidates;
    }
    bool Record(const FRenderFrameContext& Ctx, const FGeometryStreams& In, const FGeometryStreams& Out) const override
    {
        if (In.ObjectCount != Capacity || In.CandidateCount != Capacity) return false;
        const FGridCS::FParameters P{In.Objects, In.Candidates, Out.Objects, Out.Candidates, Capacity, Tick, Shift};
        return Ctx.Builder.AddPass(Shift != 0.f ? "Test.TranslateGrid" : "Test.GenerateGrid",
            Ctx.Pipelines.GetOrCreateComputePipeline(Shader), P, Dispatch2D({Capacity,1}));
    }
};
} // namespace GeneratedInstances

void TestGeneratedInstances(FRun& Run)
{
    using namespace GeneratedInstances;
    auto& Renderer = Run.Assets.Renderer;
    const auto& Caps = Renderer.GetResolvedCaps().Raw;
    EXPECT(Caps.MaxIndirectDrawCount >= Capacity && Caps.MaxComputeWorkGroupCount[0] >= (Capacity+63)/64
        && Caps.MaxStorageBufferRange >= Capacity * sizeof(FVertexObjectData));
    const auto* Compiler = Renderer.GetShaderCompiler();
    EXPECT(Compiler);
    std::string Error;
    const auto Shader = Compiler->Compile<FGridCS>(Error);
    if (!Shader) std::fprintf(stderr, "Instance grid shader failed: %s\n", Error.c_str());
    EXPECT(Shader);
    FGridOperation Grid(Shader), Move(Shader);
    Move.Shift = 1.f;
    const std::array<const IGeometryOperation*,2> Operations{&Grid, &Move};
    const auto Saved = Run.View;
    Run.View = {};
    Run.View.Scene = CubePool();
    Run.Draw(Instances, {0});
    Run.Pixel(-.5f, Clear);
    const auto Check = [&](unsigned Count, unsigned Start, unsigned Width, float Offset = 0)
    {
        Run.Draw(Instances, {Count}, 1.f, Offset);
        EXPECT(Run.Assets.Probe->ResidentUploadBytes == 0);
        EXPECT(Run.Assets.Probe->GeneratedBytes == Run.View.Operations.size() * Capacity
            * (sizeof(FVertexObjectData) + sizeof(FCandidate)));
        for (unsigned Y = 0; Y < Side; ++Y)
        for (unsigned X = 0; X < Side; ++X)
        {
            const bool Covered = X >= Start && X < Start + Width && Y >= 48 && Y < 80;
            const auto& Expected = Covered ? Green : Clear;
            if (std::memcmp(Run.Pixels.data()+(Y*Side+X)*sizeof(FPixel), Expected.data(), sizeof(FPixel)))
            {
                std::fprintf(stderr, "Generated grid (%u,%u), draws %u, expected coverage %u\n",
                    X, Y, Count, unsigned(Covered));
                EXPECT(false);
            }
        }
    };
    // Even a nominally successful callback must declare a producer for every
    // selected stream. Also reject writes to a resident input before submit.
    struct FIncomplete final : IGeometryOperation
    {
        bool Mutate = false;
        EGeometryStream Outputs() const noexcept override { return EGeometryStream::Candidates; }
        bool Record(const FRenderFrameContext& C, const FGeometryStreams& In, const FGeometryStreams& Out) const override
        {
            if (!Mutate) return true;
            return C.Builder.AddPass("Test.IllegalWrite",[&](IRDGPassBuilder& P) -> FRDGExecuteFn
            {
                if (!P.WriteBuffer(In.Candidates) || !P.WriteBuffer(Out.Candidates)) return {};
                return [](const FRDGPassContext&) {};
            });
        }
    } Incomplete;
    const auto Reject = [&](const IGeometryOperation* Op, FRenderBudgetPlan Plan={})
    {
        Run.View.Operations={&Op,1};
        const auto Id=Run.Tasks.Frame()+1;
        EXPECT(Run.Tasks.Advance(Id).Frame==Id);
        EXPECT(!Renderer.RenderFrame(Run.Tasks,{.UserFrameData=&Run.View,.Budget=Plan}));
        Run.View.Operations={};
    };
    Reject(nullptr);
    Reject(&Incomplete);
    Incomplete.Mutate=true;
    Reject(&Incomplete);
    std::array Grants{FRenderAllocation{.Feature=Run.Assets.Attached,.Bytes=Capacity*sizeof(FVertexObjectData)}};
    Reject(&Grid,{.Allocations=Grants});
    EXPECT(Grants[0].Usage.Rejected);
    Check(0,0,0);
    Run.View.Operations = std::span(Operations).first(1);
    Check(0,0,0);
    Grid.Tick = 1;
    Check(160,16,32);
    Run.View.Operations = Operations;
    Check(160,80,32);
    Grid.Tick = 26; // Saturate at 400 x 250.
    Check(Capacity,80,32);
    const FVisibility Visibility{};
    Run.View.Visibility = &Visibility;
    Check(Capacity,80,32);
    // Shift by half a cell past the clipping boundary, excluding 200 columns.
    Check(Capacity/2,112,16,.500625f);
    Run.View.Operations = {};
    Check(0,0,0);
    Run.View = Saved;
    std::printf("GPUDriven generated cubes 0/160/100000, clipped 50000, operation chain, direct + visibility, restored, invalid producer and budget rejected\n");
}
