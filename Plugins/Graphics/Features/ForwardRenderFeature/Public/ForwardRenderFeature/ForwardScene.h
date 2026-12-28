// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderFramework/IRenderFeature.h>
#include <RenderScene/RenderIntent.h>
#include <Material/SurfaceProgram.h>
#include <Material/VertexFactories/Channels.h>

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace Maho::Forward
{
// Immutable mesh bank. Vertices carry baked, diffuse irradiance in linear RGB.
// Absolute indices may be shared by sections. One instance selects one section.
struct FVertex
{
    FShaderFloat3 Position{};
    FShaderFloat3 Normal{0,0,1};
    FShaderFloat3 Baked{};
    FShaderFloat2 UV{};
};

struct FSection
{
    std::uint32_t FirstIndex = 0, IndexCount = 0;
};

struct FMeshes
{
    std::vector<FVertex> Vertices;
    std::vector<std::uint32_t> Indices;
    std::vector<FSection> Sections;
    // Required by FAtlasMaps only. Object-space unit tangent, handedness +/-1.
    // One per vertex. A mesh cannot change tangent frame without a vertex seam.
    std::vector<FShaderFloat4> Tangents;
    // Sparse numbered semantics, indexed like Vertices. The same packed
    // rows and decoding functions are used by the GPU Driven factories.
    FVertexChannelStore Channels;
};

struct FObject
{
    FShaderFloat4 PositionScale{0,0,0,1};
    FShaderFloat4 Rotation{0,0,0,1}; // unit quaternion xyzw
    FShaderFloat4 AlbedoOpacity{1,1,1,1}; // straight RGB
    FShaderFloat3 Emission{};
    float Roughness = .7f;
    float Metallic = 0;
    std::uint32_t Section = 0;
    // Zero selects the input values, otherwise a one-based profile program.
    std::uint32_t Program = 0;
    FShaderFloat4 Custom0{}, Custom1{};
    // Upper limits are 65535 for Program and 32767 for this zero-based index.
    std::uint32_t AtlasRegion = 0;
    bool AlphaBlend = false; // also blend texture coverage when tint alpha is one
    std::span<const FShaderFloat4> Values{}; // GetValue inputs, valid through declaration.
    float AlphaCutoff = -1.f; // -1 disables clipping. [0,1] selects masked depth writing.
    Gameplay::FRenderIntent Intent{};
    std::uint32_t VisibilityMask = ~0u;
    [[nodiscard]] bool UsesAlpha() const noexcept { return AlphaCutoff < 0 && (AlphaBlend || AlbedoOpacity[3] < 1); }
};

struct FPointLight
{
    FShaderFloat4 PositionRadius{};
    FShaderFloat3 Radiance{};
};

// Publish once on the blackboard before declaration. Camera, objects, point
// lights and shadows use the same relative origin. Projection is column-major,
// reverse depth in [0,1]. Forward and SunDirection are unit directions, pointing
// into the scene and towards the light respectively. Spans last through declaration.
struct FView
{
    static constexpr bool bDeclarationOnly = true;
    FShaderMatrix4 ViewProjection{};
    FShaderFloat3 Eye{};
    FShaderFloat3 Forward{0,0,-1};
    FShaderFloat3 SunDirection{0,0,1};
    FShaderFloat3 SunRadiance{};
    std::span<const FObject> Objects;
    std::span<const FPointLight> Lights;
    float Time = 0; // Frozen material time. Supply the same value to shadow casters.
    std::uint32_t VisibilityMask = ~0u;
    bool bCapture = false; // Purpose of this graph's single color view.

    [[nodiscard]] bool Includes(const FObject& Object) const noexcept
    {
        using E = Gameplay::ERenderParticipation;
        return (VisibilityMask & Object.VisibilityMask) && Object.Intent.Allows(bCapture ? E::Capture : E::MainView);
    }
};

// Immutable visibility policy shared with the corresponding lighting specialization.
// The surface table must outlive the attachment.
struct FSurfacePolicy
{
    std::span<const FMaterialSurfaceProgram> Programs{};
    bool VertexChannels{}, Masked{};
};

namespace Detail
{
struct FGeometry
{
    std::uint64_t GraphId = 0;
    FRDGBufferHandle Vertices{}, Indices{}, Objects{}, Tangents{}, Channels{}, Cutoffs{};
};

// Selection happens before allocating GPU rows. Keep the original source
// and the compacted command index distinct even for interleaved alpha draws.
struct FSelectedObject
{
    std::uint32_t Source, Command;
};

class FMeshBuffers
{
public:
    explicit FMeshBuffers(FMeshes Meshes);
    FMeshBuffers(const FMeshBuffers&) = delete;
    FMeshBuffers& operator=(const FMeshBuffers&) = delete;

    bool Initialize(const FRenderContext&, FSurfacePolicy);
    void Release(const FRenderContext&) noexcept;
    void Abandon() noexcept { Handles = {}; }

    [[nodiscard]] const FSection& GetSection(std::uint32_t Index) const { return Bank.Sections[Index]; }
    [[nodiscard]] std::size_t Count() const noexcept { return Bank.Sections.size(); }
    [[nodiscard]] float Radius(const FObject& Object) const noexcept
    {
        // WPO is bounded per world axis, after the object transform.
        const float Extra = Object.Program && Object.Intent.Allows(Gameplay::ERenderParticipation::VertexDisplacement)
            ? Policy.Programs[Object.Program-1].Silhouette.MaxDisplacement : 0;
        return Radii[Object.Section]*Object.PositionScale[3] + 1.732051f*Extra;
    }
    [[nodiscard]] bool ValidObject(const FObject& O) const;
    [[nodiscard]] double SortKey(const FObject&, const FShaderFloat3& Forward) const;
    [[nodiscard]] bool Import(const FRenderFrameContext&, const FView&, FGeometry&,
                              std::span<const FSelectedObject> Selected) const;
private:
    FMeshes Bank;
    FSurfacePolicy Policy{};
    std::vector<std::uint32_t> ValueWidths;
    std::uint32_t MaxValues{};
    std::vector<float> Radii;
    std::vector<FShaderFloat3> Centres;
    std::array<FRHIBufferHandle, 4> Handles{};
    std::array<FRHIBufferDesc, 4> Descriptors{};
};
} // namespace Detail

struct FDirectDraws : Detail::FGeometry
{
    MAHO_BEGIN_PASS_PARAMETERS(FParameters)
    MAHO_END_PASS_PARAMETERS()
    std::vector<FRHIDrawIndexedIndirectCommand> Opaque, Alpha;
    [[nodiscard]] bool HasAlpha() const noexcept { return !Alpha.empty(); }
    [[nodiscard]] FParameters Parameters() const noexcept { return {}; }
    [[nodiscard]] auto Draw(bool Transparent) const
    {
        // The object belongs to the graph arena, never to a mutable board slot.
        const auto Commands = std::span<const FRHIDrawIndexedIndirectCommand>(Transparent ? Alpha : Opaque);
        return [Commands](FGraphicsPassContext& Cmd)
        {
            for (const auto& Command : Commands)
                Cmd.DrawIndexed(Command.IndexCount, 1, Command.FirstIndex, 0, Command.FirstInstance);
        };
    }
    [[nodiscard]] static const char* VertexSource();
};

struct FInstancedDraws : Detail::FGeometry
{
    MAHO_BEGIN_PASS_PARAMETERS(FParameters)
        MAHO_INDIRECT_BUFFER(Commands)
        MAHO_READ_BUFFER(VisibleRows)
    MAHO_END_PASS_PARAMETERS()
    FParameters Inputs{};
    std::uint32_t OpaqueCount = 0, AlphaCount = 0;
    [[nodiscard]] bool HasAlpha() const noexcept { return AlphaCount != 0; }
    [[nodiscard]] FParameters Parameters() const noexcept { return Inputs; }
    [[nodiscard]] auto Draw(bool Transparent) const
    {
        const auto Offset = Transparent ? OpaqueCount * sizeof(FRHIDrawIndexedIndirectCommand) : 0;
        return [Args = Inputs.Commands, Count = Transparent ? AlphaCount : OpaqueCount, Offset](FGraphicsPassContext& Cmd)
        {
            if (Count) Cmd.DrawIndexedIndirect(Args, Offset, Count);
        };
    }
    [[nodiscard]] static const char* VertexSource();
};

// Visibility providers own resident mesh buffers and publish one immutable draw
// packet per graph. Direct indices never go through a compute or indirect path.
class FCPUVisibility final
{
    Detail::FMeshBuffers Mesh;
public:
    using FInput = FView;
    using FOutput = FDirectDraws;
    explicit FCPUVisibility(FMeshes Meshes) : Mesh(std::move(Meshes)) {}
    bool Initialize(const FRenderContext& C, std::string&, FSurfacePolicy P) { return Mesh.Initialize(C,P); }
    void Release(const FRenderContext& Context) noexcept { Mesh.Release(Context); }
    void Abandon() noexcept { Mesh.Abandon(); }
    bool Record(const FRenderFrameContext&, const FInput&, FOutput&) const;
    static constexpr FRenderRequirements Requirements{.MinStorageBufferRange = 112};
};

class FGPUVisibility final
{
    struct FPrograms;
    std::unique_ptr<FPrograms> Programs;
    Detail::FMeshBuffers Mesh;
public:
    using FInput = FView;
    using FOutput = FInstancedDraws;
    explicit FGPUVisibility(FMeshes Meshes);
    ~FGPUVisibility();
    bool Initialize(const FRenderContext&, std::string&, FSurfacePolicy);
    void Release(const FRenderContext&) noexcept;
    void Abandon() noexcept;
    bool Record(const FRenderFrameContext&, const FInput&, FOutput&) const;
    static constexpr FRenderRequirements Requirements = []
    {
        auto R = FCPUVisibility::Requirements;
        R.ShaderCompiler = R.DrawIndirectFirstInstance = R.MultiDrawIndirect = true;
        R.ShaderFormat = ERHIShaderFormat::SpirV;
        R.MinIndirectDrawCount = 1;
        R.MinPushConstantBytes = sizeof(FShaderMatrix4) + sizeof(std::uint32_t);
        R.MinComputeWorkGroupInvocations = 64;
        R.MinComputeWorkGroupSize = {64,1,1};
        R.MinComputeWorkGroupCount = {1,1,1};
        return R;
    }();
};

struct FSimpleList
{
    static constexpr std::uint32_t Capacity = 32;
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_UNIFORM_BUFFER(ForwardLights, 1 + Capacity*2)
    MAHO_END_SHADER_PARAMETERS()
    std::uint64_t GraphId = 0;
    FParameters Inputs{};
    std::uint32_t Count = 0;
    [[nodiscard]] static const char* FragmentSource();
};

struct FLightGrid
{
    static constexpr std::uint32_t Width = 16, Height = 9, Depth = 24, Masks = 4, Capacity = 32 * Masks;
    static constexpr std::uint32_t Cells = Width * Height * Depth;
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(ForwardLights)
        MAHO_READ_BUFFER(ForwardCells)
    MAHO_END_SHADER_PARAMETERS()
    std::uint64_t GraphId = 0;
    FParameters Inputs{};
    [[nodiscard]] static const char* FragmentSource();
};

struct FSimpleLights
{
    using FInput = FView;
    using FOutput = FSimpleList;
    bool Initialize(const FRenderContext&, std::string&) noexcept { return true; }
    void Release(const FRenderContext&) noexcept {}
    void Abandon() noexcept {}
    bool Record(const FRenderFrameContext&, const FInput&, FOutput&) const;
    static constexpr FRenderRequirements Requirements{
        .MinUniformBufferRange = (1 + FSimpleList::Capacity*2) * sizeof(FShaderFloat4)};
};

class FClusteredLights final
{
    struct FPrograms;
    std::unique_ptr<FPrograms> Programs;
public:
    using FInput = FView;
    using FOutput = FLightGrid;
    FClusteredLights();
    ~FClusteredLights();
    bool Initialize(const FRenderContext&, std::string&);
    void Release(const FRenderContext&) noexcept;
    void Abandon() noexcept;
    bool Record(const FRenderFrameContext&, const FInput&, FOutput&) const;
    static constexpr FRenderRequirements Requirements = []
    {
        FRenderRequirements R{};
        R.ShaderCompiler = true;
        R.ShaderFormat = ERHIShaderFormat::SpirV;
        R.MinPushConstantBytes = sizeof(FShaderMatrix4);
        R.MinComputeWorkGroupInvocations = 64;
        R.MinComputeWorkGroupSize = {64,1,1};
        R.MinComputeWorkGroupCount = {(FLightGrid::Cells+63)/64,1,1};
        R.MinStorageBufferRange = FLightGrid::Cells * FLightGrid::Masks * 4;
        return R;
    }();
};
} // namespace Maho::Forward
