// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderFramework/IRenderFeature.h>
#include <RenderFramework/RenderResources.h>

#include <cstdint>
#include <memory>
#include <tuple>
#include <typeindex>

namespace Maho::GPUDriven { struct FResolvedViews; }

namespace Maho::Translucency
{
// Static registration selected when the geometry producer builds its master.
// Shader and pass must survive material shutdown, including a device fault.
struct FPass
{
    const IMaterialPassTemplate* Shader;
    std::type_index Layout;
    bool Sorted;
    ERHIBlendModeType Blend;
    std::uint32_t ColorTargets;

    template<class TTraits>
    static FPass Bind(const IMaterialPassTemplate& Shader) noexcept
    {
        return {&Shader,typeid(TTraits),TTraits::Sorted,TTraits::Blend,TTraits::ColorTargets};
    }

    template<class TTraits>
    bool Matches() const noexcept
    {
        return Shader && Layout == typeid(TTraits) && Sorted == TTraits::Sorted
            && Blend == TTraits::Blend && ColorTargets == TTraits::ColorTargets;
    }
};

// The geometry provider supplies the read-only depth attachment and draws
// once into these colour attachments. The compositor never owns a scene or
// records commands from another feature's mutable state.
class IComposite
{
public:
    virtual ~IComposite() = default;
    virtual bool Begin(const FRenderFrameContext&, FSceneColor, FRDGRenderTargetBindingSlots&) = 0;
    virtual bool Finish(const FRenderFrameContext&, FSceneColor, const FRDGRenderTargetBindingSlots&) = 0;
};

// CPU declaration statistics across colour views. No visibility readback.
// Every successful draw updates the corresponding FRenderViews.SceneColor
// in place using attachment blending.
struct FOutput
{
    std::uint64_t Candidates = 0;
    std::uint64_t Sorted = 0;
    std::uint64_t DrawRuns = 0;
    std::uint64_t Composites = 0;
};

// One per graph. Record borrows IComposite only until it returns. Any
// private draw data remains with the publishing geometry implementation.
struct FRequest
{
    static constexpr bool bDeclarationOnly = true;
    std::uint64_t GraphId{};
    const FPass* Pass = nullptr;
    bool (*Record)(const FRenderFrameContext&, IComposite&, FOutput&) = nullptr;
};

struct FAlpha final : IComposite
{
    bool Attach(const FRenderContext&) noexcept { return true; }
    bool Begin(const FRenderFrameContext&, FSceneColor Color, FRDGRenderTargetBindingSlots& Targets) override
    {
        Targets[0] = {Color.Texture, ERHILoadOp::Load, ERHIStoreOp::Store};
        return true;
    }
    bool Finish(const FRenderFrameContext&, FSceneColor, const FRDGRenderTargetBindingSlots&) override
    {
        return true;
    }
};

class FWeightedOIT final : public IComposite
{
public:
    FWeightedOIT();
    ~FWeightedOIT() override;
    bool Attach(const FRenderContext&);
    bool Begin(const FRenderFrameContext&, FSceneColor, FRDGRenderTargetBindingSlots&) override;
    bool Finish(const FRenderFrameContext&, FSceneColor, const FRDGRenderTargetBindingSlots&) override;
private:
    struct FResolve;
    std::unique_ptr<FResolve> Resolve;
};

// GPU-driven indirect streams use the same culling ABI in both variants.
// The producer provides the compute shaders and the material registration.
constexpr FRenderRequirements MeshRequirements()
{
    FRenderRequirements R{};
    R.Material = true;
    R.Bindless = true;
    R.MultiDrawIndirect = true;
    R.DrawIndirectFirstInstance = true;
    R.ReverseZ = true;
    R.ReadOnlyDepthAttachment = true;
    R.DepthFormat = ERHIFormat::D32_SFloat;
    R.SampleCount = ERHISampleCount::Count1;
    R.ShaderFormat = ERHIShaderFormat::SpirV;
    R.MinIndirectDrawCount = 1;
    R.MinColorAttachments = 1;
    R.MinPushConstantBytes = sizeof(FShaderMatrix4) + 3 * sizeof(FShaderFloat4);
    R.MinBindlessTextures = 1;
    R.MinComputeWorkGroupInvocations = 64;
    R.MinComputeWorkGroupSize = {64, 1, 1};
    R.MinComputeWorkGroupCount = {1, 1, 1};
    R.MinUniformBufferRange = sizeof(FMaterialGlobalConstants);
    R.MinStorageBufferRange = 16 * sizeof(std::uint32_t);
    return R;
}

template<class TTraits, class TComposite>
class TBackend
{
    TComposite Composite;
public:
    bool Initialize(const FRenderContext& Context)
    {
        return Context.Caps && Context.RHI && Context.Material && Composite.Attach(Context);
    }
    bool Record(const FRenderFrameContext& Context, const FRequest& Request, FOutput& Result)
    {
        return Context.Builder && Request.GraphId == Context.Builder.GetGraphId() && Request.Pass
            && Request.Pass->Matches<TTraits>() && Request.Record && Request.Record(Context, Composite, Result);
    }
};

template<class TTraits, class TComposite>
struct TMeshTraits
{
    using FBackend = TBackend<TTraits, TComposite>;
    using FInput = FRequest;
    using FOutput = Translucency::FOutput;
    using FConsumes = std::tuple<TTraits, GPUDriven::FResolvedViews>;
    using FProduces = std::tuple<FOutput>;
    static constexpr std::int32_t Order = 400;
    static constexpr bool Required = true;
};

struct FAlphaTraits : TMeshTraits<FAlphaTraits, FAlpha>
{
    static constexpr std::string_view Name = "Translucency.Alpha";
    static constexpr auto Requirements = MeshRequirements();
    static constexpr bool Sorted = true;
    static constexpr auto Blend = ERHIBlendModeType::AlphaBlend;
    static constexpr std::uint32_t ColorTargets = 1;
    // Supplied by the mesh geometry integration. The consumer and compositor
    // can be linked with a different material pass of the same layout.
    static const FPass* MaterialPass() noexcept;

    static constexpr std::string_view Writer = R"glsl(
void writeTranslucent(vec3 rgb, float opacity) {
    Color = vec4(rgb, clamp(opacity, 0.0, 1.0));
}
)glsl";
};

struct FWeightedOITTraits : TMeshTraits<FWeightedOITTraits, FWeightedOIT>
{
    static constexpr std::string_view Name = "Translucency.WeightedOIT";
    static constexpr bool Sorted = false;
    static constexpr auto Blend = ERHIBlendModeType::Additive;
    static constexpr std::uint32_t ColorTargets = 2;
    static constexpr auto Requirements = [] {
        auto R = MeshRequirements();
        R.ShaderCompiler = true;
        R.MinColorAttachments = ColorTargets;
        return R;
    }();
    static const FPass* MaterialPass() noexcept;

    // Weighted, blended OIT. Sum optical depth in log2 space so both MRTs
    // use additive blending. Reverse-Z favours near fragments. Scaling only
    // RGB reserves FP16 headroom for more than 1000 full-radiance layers.
    static constexpr std::string_view Writer = R"glsl(
layout(location=1) out float OpticalDepth;
void writeTranslucent(vec3 rgb, float opacity) {
    float a = clamp(opacity, 0.0, 1.0);
    float z = gl_FragCoord.z;
    float w = a * (0.25 + 0.75*z*z);
    Color = vec4(clamp(rgb, vec3(-65504.0), vec3(65504.0)) * (w / 1024.0), w);
    OpticalDepth = -log2(max(1.0 - a, exp2(-24.0)));
}
)glsl";
};

template<class TTraits>
using TRenderFeature = TGraphRenderFeature<TTraits>;
} // namespace Maho::Translucency
