// Copyright (c) 2026 Maho Engine contributors.
#include "Scene.h"

namespace Maho::Forward
{
namespace
{
constexpr char Header[] = R"glsl(#version 450
#include <Maho/Parameters.glsl>
)glsl";

// Project each cell plane back to world space. The conservative margin keeps
// lights and instances on clip/cell boundaries. Also works for orthographic views.
constexpr char Frustum[] = R"glsl(
bool outside(vec4 plane, vec4 sphere) {
    vec4 p = vec4(sphere.xyz, 1.0);
    float bias = 1.e-5 * (1.0 + dot(abs(plane), abs(p)));
    return dot(plane, p) < -sphere.w * length(plane.xyz) - bias;
}
bool intersects(mat4 r, vec3 lo, vec3 hi, vec4 sphere) {
    return !(outside(r[0]-lo.x*r[3], sphere) || outside(hi.x*r[3]-r[0], sphere)
          || outside(r[1]-lo.y*r[3], sphere) || outside(hi.y*r[3]-r[1], sphere)
          || outside(r[2]-lo.z*r[3], sphere) || outside(hi.z*r[3]-r[2], sphere));
}
)glsl";

struct FCull
{
    static constexpr FShaderGroupSize GroupSize{64,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(ForwardObjects)
        MAHO_READ_WRITE_BUFFER(Commands)
        MAHO_WRITE_BUFFER(VisibleRows)
        MAHO_SHADER_VALUE(FShaderMatrix4, ViewProjection)
        MAHO_SHADER_VALUE(std::uint32_t, Count)
    MAHO_END_SHADER_PARAMETERS()
    static inline const auto Source = std::string(Header) + Frustum + R"glsl(
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= Params.Count) return;
    uint base = i*28u;
    // Preserve the zero-coverage fast path only for ordinary blended rows.
    if ((ForwardObjects[base+19u]&0x8000ffffu)==0x80000000u
        && uintBitsToFloat(ForwardObjects[base+11u]) <= 0.0) return;
    vec4 bounds = uintBitsToFloat(uvec4(ForwardObjects[base], ForwardObjects[base+1u],
                                       ForwardObjects[base+2u], ForwardObjects[base+17u]));
    if (!intersects(transpose(Params.ViewProjection), vec3(-1,-1,0), vec3(1), bounds)) return;
    uint command = (ForwardObjects[base+18u]>>2u)*5u;
    uint slot = Commands[command+4u] + atomicAdd(Commands[command+1u], 1u);
    VisibleRows[slot] = i;
}
)glsl";
};

constexpr char Grid[] = R"glsl(
const uvec3 grid = uvec3(16,9,24);
const uint words = 4u;
vec4 readLight(uint row) {
    uint i = 4u*row;
    return uintBitsToFloat(uvec4(ForwardLights[i],ForwardLights[i+1u],ForwardLights[i+2u],ForwardLights[i+3u]));
}
)glsl";
static_assert(FLightGrid::Width == 16 && FLightGrid::Height == 9 && FLightGrid::Depth == 24 && FLightGrid::Masks == 4);

struct FCluster
{
    static constexpr FShaderGroupSize GroupSize{64,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(ForwardLights)
        MAHO_WRITE_BUFFER(ForwardCells)
        MAHO_SHADER_VALUE(FShaderMatrix4, ViewProjection)
    MAHO_END_SHADER_PARAMETERS()
    // One writer per cluster. Four masks provide exactly 128 slots with no
    // per-cell truncation, global counters or intermediate readbacks.
    static inline const auto Source = std::string(Header) + Grid + Frustum + R"glsl(
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= grid.x*grid.y*grid.z) return;
    uvec3 cell = uvec3(i%grid.x, (i/grid.x)%grid.y, i/(grid.x*grid.y));
    vec3 size = vec3(2,2,1)/vec3(grid);
    vec3 lo = vec3(cell)*size - vec3(1,1,0);
    mat4 r = transpose(Params.ViewProjection);
    uint count = ForwardLights[0];
    for (uint word = 0u; word < words; ++word) {
        uint mask = 0u;
        uint first = word*32u;
        for (uint j = first; j < min(count,first+32u); ++j)
            if (intersects(r, lo, lo+size, readLight(1u+2u*j))) mask |= (1u << (j-first));
        ForwardCells[i*words+word] = mask;
    }
}
)glsl";
};

template<class S>
bool Dispatch(const FRenderFrameContext& Context, std::string_view Name, const TCompiledShader<S>& Shader,
              typename S::FParameters Params, std::uint32_t Count)
{
    if (!Count || (Count - 1) / S::GroupSize.X >= Context.Caps->Raw.MaxComputeWorkGroupCount[0]) return false;
    const auto Flags = Context.Caps->bAsyncComputeActive ? ERDGPassFlags::AsyncCompute : ERDGPassFlags::None;
    return Context.Builder.AddPass(Name, Context.Pipelines.GetOrCreateComputePipeline(Shader), std::move(Params),
        [Count](FComputePassContext& Cmd) { Cmd.DispatchThreads(Count); }, Flags);
}
} // namespace

struct FGPUVisibility::FPrograms { TCompiledShader<FCull> Cull; };
FGPUVisibility::FGPUVisibility(FMeshes Meshes) : Mesh(std::move(Meshes)) {}
FGPUVisibility::~FGPUVisibility() = default;

bool FGPUVisibility::Initialize(const FRenderContext& Context, std::string& Error, FSurfacePolicy Policy)
{
    if (!Context.ShaderCompiler || Programs) return false;
    auto Next = std::make_unique<FPrograms>();
    Next->Cull = Context.ShaderCompiler->Compile<FCull>(Error);
    if (!Next->Cull || !Mesh.Initialize(Context, Policy)) return false;
    Programs = std::move(Next);
    return true;
}

void FGPUVisibility::Release(const FRenderContext& Context) noexcept { Mesh.Release(Context); Programs.reset(); }
void FGPUVisibility::Abandon() noexcept { Mesh.Abandon(); Programs.reset(); }

bool FGPUVisibility::Record(const FRenderFrameContext& Context, const FInput& View, FOutput& Out) const
{
    if (!Programs || !Context.Caps || !Detail::ValidView(View) || View.Objects.size() > UINT32_MAX) return false;

    // Each populated opaque section owns a disjoint interval of compacted
    // instance IDs. Filter by intent before sorting or allocating commands.
    // Frustum culling stays on the GPU, including for translucent rows.
    std::vector<std::uint32_t> Map(Mesh.Count(), UINT32_MAX);
    const auto Limit = Detail::MaxObjectRows(Context);
    std::vector<Detail::FSelectedObject> Selected;
    Selected.reserve(std::min<std::size_t>({View.Objects.size(),Limit,4096}));
    std::vector<Detail::FAlphaKey> Transparent;
    std::vector<FRHIDrawIndexedIndirectCommand> Commands;
    for (std::uint32_t I = 0; I < View.Objects.size(); ++I)
    {
        const auto& Object = View.Objects[I];
        if (!Mesh.ValidObject(Object)) return false;
        if (!View.Includes(Object)) continue;
        if (Selected.size() >= Limit) return false;
        const auto Row = static_cast<std::uint32_t>(Selected.size());
        Selected.push_back({I,0});
        if (Object.UsesAlpha()) { Transparent.push_back({Mesh.SortKey(Object,View.Forward), Row}); continue; }
        auto& Batch = Map[Object.Section];
        if (Batch == UINT32_MAX)
        {
            const auto& S = Mesh.GetSection(Object.Section);
            Batch = static_cast<std::uint32_t>(Commands.size());
            Commands.push_back({S.IndexCount, 0, S.FirstIndex, 0, 0});
        }
        Selected.back().Command = Batch;
        ++Commands[Batch].InstanceCount;
    }
    FOutput Result;
    Result.OpaqueCount = static_cast<std::uint32_t>(Commands.size());
    Result.AlphaCount = static_cast<std::uint32_t>(Transparent.size());
    if (std::max(Result.OpaqueCount, Result.AlphaCount) > Context.Caps->Raw.MaxIndirectDrawCount) return false;
    std::uint32_t Offset = 0;
    for (auto& Cmd : Commands)
    {
        Cmd.FirstInstance = Offset;
        Offset += std::exchange(Cmd.InstanceCount, 0u);
    }
    Detail::SortAlpha(Transparent);
    for (auto Key : Transparent)
    {
        auto& Entry = Selected[Key.Row];
        const auto& S = Mesh.GetSection(View.Objects[Entry.Source].Section);
        Entry.Command = static_cast<std::uint32_t>(Commands.size());
        Commands.push_back({S.IndexCount, 0, S.FirstIndex, 0, Offset++});
    }
    if (!Mesh.Import(Context, View, Result, Selected)) return false;
    const auto Count = Selected.size();
    using U = ERHIBufferUsage;
    auto& Graph = Context.Builder;
    auto& Inputs = Result.Inputs;
    // An empty view clears color and depth without dispatching or drawing.
    if (Commands.empty()) Commands.emplace_back();
    if (!Context.Budget.ReserveBytes(std::as_bytes(std::span(Commands)).size())
        || !Context.Budget.ReserveBytes(std::max<std::uint64_t>(Count,1)*4)) return false;
    Inputs.Commands = Detail::Upload(Graph, Commands, U::Storage | U::Indirect | U::TransferSrc, "Forward.Commands");
    Inputs.VisibleRows = Count ? Graph.CreateTransientBuffer({Count*4, U::Storage, ERHIMemoryUsage::GpuOnly, "Forward.Rows"})
        : Detail::Upload(Graph, std::array{0u}, U::Storage, "Forward.EmptyRows");
    if (!Inputs.Commands.IsValid() || !Inputs.VisibleRows.IsValid()) return false;
    if (Count && !Dispatch<FCull>(Context, "Forward.Visibility", Programs->Cull,
            {Result.Objects, Inputs.Commands, Inputs.VisibleRows, View.ViewProjection, static_cast<std::uint32_t>(Count)},
            static_cast<std::uint32_t>(Count))) return false;
    Out = Result;
    return true;
}

const char* FInstancedDraws::VertexSource()
{
    return "uint instanceRow() { return VisibleRows[gl_InstanceIndex]; }\n";
}

struct FClusteredLights::FPrograms { TCompiledShader<FCluster> Cluster; };
FClusteredLights::FClusteredLights() = default;
FClusteredLights::~FClusteredLights() = default;
bool FClusteredLights::Initialize(const FRenderContext& Context, std::string& Error)
{
    if (!Context.ShaderCompiler || Programs) return false;
    auto Next = std::make_unique<FPrograms>();
    Next->Cluster = Context.ShaderCompiler->Compile<FCluster>(Error);
    if (!Next->Cluster) return false;
    Programs = std::move(Next);
    return true;
}
void FClusteredLights::Release(const FRenderContext&) noexcept { Programs.reset(); }
void FClusteredLights::Abandon() noexcept { Programs.reset(); }

bool FClusteredLights::Record(const FRenderFrameContext& Context, const FInput& View, FOutput& Out) const
{
    if (!Programs || !Context.Caps || !Detail::ValidView(View) || View.Lights.size() > FOutput::Capacity) return false;
    struct FData
    {
        std::array<std::uint32_t,4> Count{};
        std::array<FShaderFloat4, FOutput::Capacity*2> Rows{};
    } Data;
    for (const auto& L : View.Lights)
    {
        if (!Detail::Valid(L)) return false;
        auto& N = Data.Count[0];
        Data.Rows[2*N] = L.PositionRadius;
        Data.Rows[2*N+1] = {L.Radiance[0], L.Radiance[1], L.Radiance[2], 0};
        ++N;
    }
    FOutput Result;
    Result.GraphId = Context.Builder.GetGraphId();
    auto& P = Result.Inputs;
    if (!Context.Budget.ReserveBytes(sizeof(Data) + FOutput::Cells * FOutput::Masks * 4ull)) return false;
    Context.Budget.Charge(Data.Count[0]);
    P.ForwardLights = Detail::Upload(Context.Builder, std::span(&Data, 1), ERHIBufferUsage::Storage, "Forward.Lights");
    P.ForwardCells = Context.Builder.CreateTransientBuffer({FOutput::Cells * FOutput::Masks * 4, ERHIBufferUsage::Storage | ERHIBufferUsage::TransferSrc,
                                                           ERHIMemoryUsage::GpuOnly, "Forward.ClusterMasks"});
    if (!P.ForwardLights.IsValid() || !P.ForwardCells.IsValid()
        || !Dispatch<FCluster>(Context, "Forward.Cluster", Programs->Cluster,
                               {P.ForwardLights, P.ForwardCells, View.ViewProjection}, FOutput::Cells)) return false;
    Out = Result;
    return true;
}

const char* FLightGrid::FragmentSource()
{
    static const auto Code = std::string(Grid) + R"glsl(
vec3 localLights(vec3 n, vec3 v) {
    vec3 uvz = vec3(gl_FragCoord.xy / vec2(Params.EyeWidth.w, Params.SunHeight.w), gl_FragCoord.z);
    uvec3 cell = min(uvec3(uvz * vec3(grid)), grid-1u);
    uint base = ((cell.z * grid.y + cell.y) * grid.x + cell.x) * words;
    vec3 sum = vec3(0);
    for (uint word = 0u; word < words; ++word) {
        uint mask = ForwardCells[base + word];
        while (mask != 0u) {
            uint j = 32u*word + uint(findLSB(mask));
            mask &= mask-1u;
            sum += pointLight(n, v, readLight(1u+2u*j), readLight(2u+2u*j).rgb);
        }
    }
    return sum;
}
)glsl";
    return Code.c_str();
}
} // namespace Maho::Forward
