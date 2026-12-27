// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderFramework/RenderFramework.h>

#include <array>
#include <tuple>
#include <utility>
#include <cstdint>
#include <string>
#include <vector>

namespace Maho::PCForward
{

struct FPolicy : TComposeRenderPolicy<RenderPolicyMixins::THeadlessSurface,
    RenderPolicyMixins::TEnableMaterial, RenderPolicyMixins::TEnableShaderCompiler>
{
    static constexpr bool bRequireBindless = true;
    static constexpr bool bUseGpuTimings = true;
};

using FRenderer = TRenderFrameworkWithPolicy<FPolicy>;

// Pass a pointer in FRenderFrameParams::UserFrameData for each recording. The projection
// uses reverse depth in [0,1]. Sun.xyz points towards the light, Lamp.xyz is its
// world position. Their w components specify intensity.
MAHO_BEGIN_SHADER_PARAMETERS(FView)
    MAHO_SHADER_VALUE(FShaderMatrix4, ViewProjection)
    MAHO_SHADER_VALUE(FShaderFloat4, EyeAmbient)
    MAHO_SHADER_VALUE(FShaderFloat4, Sun)
    MAHO_SHADER_VALUE(FShaderFloat4, Lamp)
MAHO_END_SHADER_PARAMETERS()

struct FVertex
{
    FShaderFloat3 Position;
    FShaderFloat3 Normal;
    FShaderFloat4 Tangent; // xyz unit tangent, w bitangent handedness
    FShaderFloat2 UV;
};

struct FObject
{
    FShaderFloat4 PositionScale; // xyz world translation, w positive uniform scale
    FShaderFloat4 Rotation{0, 0, 0, 1}; // unit quaternion, xyzw
    std::uint32_t Surface = 0;
};

// The host keeps immutable, uploaded 2D floating-point or normalized color
// textures in ShaderRead and their matching Bindless registrations alive
// until the feature is detached and GPU users have retired. Always rebuild
// the scene and its registrations when changing or reinitializing the device.
struct FTexture
{
    FRHITextureHandle Handle{};
    FRHITextureDesc Desc{};
    std::uint32_t BindlessIndex = KInvalidBindlessIndex;
};

struct FSurface
{
    FVec4 BaseRoughness{1, 1, 1, 0.7f};
    FVec4 EmissionMetallic{};
    std::uint32_t Albedo = 0, Normal = 0, OcclusionRoughnessMetallic = 0; // indices into Textures
    std::uint32_t Program = 0;
};

// One indexed, static mesh with an arbitrary instance stream. Multiple objects
// may share a surface. Opaque geometry is grouped by Program at attachment,
// preserving object order within a program. Equal-depth ties favor the first group.
struct FScene
{
    std::vector<FVertex> Vertices;
    std::vector<std::uint32_t> Indices;
    std::vector<FObject> Objects;
    std::vector<FSurface> Surfaces;
    std::vector<FTexture> Textures;
    // Optional GLSL Surface blocks with the standard parameter layout. Empty
    // selects one standard surface. Each used program has its own exact PSO.
    std::vector<std::string> SurfacePrograms;
    // Exact skips submission when compilation has not caught up. Projects
    // editing live may opt into the material service's fallback policy.
    EMaterialPipelinePolicy PipelinePolicy = EMaterialPipelinePolicy::Exact;
    // Transparent exports preserve zero coverage outside opaque geometry.
    // Set this for an opaque black background and full-scene effects.
    bool bOpaqueBackground = false;
};

class FBindlessPreview;
struct FPreviewTraits
{
    using Backend = FBindlessPreview;
    using FConfig = FScene;
    using FInput = FView;
    using FOutput = FRenderViewResources;
    using FProduces = std::tuple<FSceneColor, FSceneDepth>;
    [[nodiscard]] static const FInput* Read(const FRenderFrameContext& Context) noexcept
    {
        return static_cast<const FView*>(Context.UserFrameData);
    }
    static constexpr std::string_view Name = "PCForward";
    static constexpr std::int32_t Order = 0;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements = []
    {
        FRenderRequirements R{};
        R.Material = true;
        R.Bindless = true;
        R.ReverseZ = true;
        R.DepthFormat = FPolicy::DepthFormat;
        R.SampleCount = FPolicy::SampleCount;
        R.ShaderFormat = ERHIShaderFormat::SpirV;
        R.MinColorAttachments = 1;
        R.MinPushConstantBytes = sizeof(FView);
        R.MinBindlessTextures = 1;
        R.MinUniformBufferRange = sizeof(FMaterialGlobalConstants);
        return R;
    }();
};

// All calls are serialized with the framework on the driver. The feature owns
// the material instances, masters and geometry. Each graph publishes sampled
// HDR scene color and reverse depth. The output feature owns the final target.
class FBindlessPreview final
{
public:
    static constexpr std::string_view PassName = "PCForward.Opaque";
    [[nodiscard]] static const IMaterialPassTemplate& OpaqueTemplate() noexcept;

    [[nodiscard]] static std::string_view StandardSurface() noexcept;
    // Publish a replacement Surface block on the driver after prior CPU recording.
    // IsReady stays false until all required permutations have compiled.
    [[nodiscard]] bool UpdateProgram(std::size_t Program, std::string Source);
    [[nodiscard]] std::size_t GetDrawCount() const noexcept { return Batches.size(); }

    explicit FBindlessPreview(FScene Scene);
    FBindlessPreview(const FBindlessPreview&) = delete;
    FBindlessPreview& operator=(const FBindlessPreview&) = delete;

    [[nodiscard]] FRenderRequirements GetRequirements() const noexcept { return ConfigRequirements; }
    bool Initialize(const FRenderContext& Context);
    bool Record(const FRenderFrameContext&, const FView&, FRenderViewResources&);
    void Shutdown(const FRenderContext& Context) noexcept;
    void DeviceFault() noexcept;

    // Pump IMaterialService on the driver until the shader is ready. A recording
    // using the default policy requires an exact permutation and target PSO.
    [[nodiscard]] bool IsReady() const;
    [[nodiscard]] bool SetBaseRoughness(std::size_t Surface, const FVec4& Value);
    [[nodiscard]] bool SetNormalScale(std::size_t Surface, float Value);
    [[nodiscard]] bool SetAlbedo(std::size_t Surface, std::size_t Texture);
    [[nodiscard]] bool SetTint(std::size_t Surface, const FVec4& Tint);
    [[nodiscard]] bool WasReleased() const noexcept { return bReleased; }

private:
    bool CreateResources(const FRenderContext& Context);
    bool ValidScene() const;
    void Reset() noexcept;

    FScene Scene;
    FRenderRequirements ConfigRequirements = FPreviewTraits::Requirements;
    IMaterialService* Material = nullptr; // protected by the framework's lease while attached
    struct FBatch
    {
        FMaterialInstanceHandle Representative;
        std::uint32_t First, Count;
    };
    FMaterialPassBindingLayout Bindings;
    std::vector<FBatch> Batches;
    std::vector<FMaterialHandle> Masters;
    std::vector<FMaterialInstanceHandle> Instances;
    std::array<FRHIBufferDesc, 3> Descriptors{};
    std::array<FRHIBufferHandle, 3> Buffers{};
    bool bFactory = false, bModel = false, bPass = false;
    bool bReleased = true;
};

// A material editing sample. Keep the typed graph interface separate from the
// backend's live material controls and from the production Forward+ pipeline.
template<class TTraits>
class TMaterialPreview final : public TRenderFeatureBase<TTraits>
{
    typename TTraits::Backend Backend;
public:
    explicit TMaterialPreview(typename TTraits::FConfig Scene) : Backend(std::move(Scene)) {}
    [[nodiscard]] auto& Materials() noexcept { return Backend; }
    [[nodiscard]] FRenderRequirements GetRequirements() const noexcept override { return Backend.GetRequirements(); }
    bool OnAttach(const FRenderContext& Context) override { return Backend.Initialize(Context); }
    void OnDetach(const FRenderContext& Context) noexcept override { Backend.Shutdown(Context); }
    void OnDeviceFault() noexcept override { Backend.DeviceFault(); }
    void OnRecord(const FRenderFrameContext& Context) override
    {
        auto* Board = Context.Blackboard;
        const auto* View = TTraits::Read(Context);
        typename TTraits::FOutput Out{};
        if (!View || !Board || Board->Contains<FRenderViews>() || !Backend.Record(Context, *View, Out))
            return Context.RequestAbort();
        Board->Emplace<FRenderViews>().Main = Out;
    }
};
using FMaterialPreview = TMaterialPreview<FPreviewTraits>;
} // namespace Maho::PCForward
