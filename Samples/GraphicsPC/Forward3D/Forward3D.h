// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderFramework/RenderFramework.h>

#include <array>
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

struct FForwardTraits
{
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
class FForwardFeature final : public TRenderFeatureBase<FForwardTraits>
{
public:
    static constexpr std::string_view PassName = "PCForward.Opaque";
    [[nodiscard]] static const IMaterialPassTemplate& OpaqueTemplate() noexcept;

    [[nodiscard]] static std::string_view StandardSurface() noexcept;
    // Publish a replacement Surface block on the driver after prior CPU recording.
    // IsReady stays false until all required permutations have compiled.
    [[nodiscard]] bool UpdateProgram(std::size_t Program, std::string Source);
    [[nodiscard]] std::size_t GetDrawCount() const noexcept { return Batches.size(); }

    explicit FForwardFeature(FScene Scene);
    FForwardFeature(const FForwardFeature&) = delete;
    FForwardFeature& operator=(const FForwardFeature&) = delete;

    [[nodiscard]] FRenderRequirements GetRequirements() const noexcept override { return ConfigRequirements; }
    bool OnAttach(const FRenderContext& Context) override;
    void OnRecord(const FRenderFrameContext& Context) override;
    void OnDetach(const FRenderContext& Context) noexcept override;
    void OnDeviceFault() noexcept override;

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
    FRenderRequirements ConfigRequirements = FForwardTraits::Requirements;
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

} // namespace Maho::PCForward
