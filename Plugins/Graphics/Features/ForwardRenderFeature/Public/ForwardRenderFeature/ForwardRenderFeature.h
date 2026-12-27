// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ForwardRenderFeature/ForwardScene.h>
#include <RenderFramework/RenderResources.h>
#include <ShadowRenderFeature/ShadowRenderFeature.h>

#include <concepts>
#include <utility>

namespace Maho::Forward
{
template<class T>
struct TGraphOutput
{
    static constexpr bool bDeclarationOnly = true;
    std::uint64_t GraphId = 0;
    const T* Value = nullptr;
    [[nodiscard]] static const T* Read(const FRenderFrameContext& Context)
    {
        if (!Context.Blackboard) return nullptr;
        const auto* Packet = Context.Blackboard->Find<TGraphOutput>();
        const auto Id = Context.Builder.GetGraphId();
        return Id && Packet && Packet->GraphId == Id && Packet->Value && Packet->Value->GraphId == Id
            ? Packet->Value : nullptr;
    }
};

template<class TBackend>
struct TVisibilityTraits
{
    using Backend = TBackend;
    using FInput = typename Backend::FInput;
    using FOutput = TGraphOutput<typename Backend::FOutput>;
    using FProduces = std::tuple<FOutput>;
    static constexpr std::string_view Name = "Forward.Visibility";
    static constexpr std::int32_t Order = 0;
    static constexpr bool Required = true;
    static constexpr auto Requirements = Backend::Requirements;
};

template<class TBackend>
struct TLightCullingTraits
{
    using Backend = TBackend;
    using FInput = typename Backend::FInput;
    using FOutput = TGraphOutput<typename Backend::FOutput>;
    using FProduces = std::tuple<FOutput>;
    static constexpr std::string_view Name = "Forward.LightCulling";
    static constexpr std::int32_t Order = 10;
    static constexpr bool Required = true;
    static constexpr auto Requirements = Backend::Requirements;
};

// Backend methods run on the declaration driver. On failed initialization
// Release must be safe for every completed initialization step.
template<class TTraits>
class TProducer final : public TRenderFeatureBase<TTraits>
{
    using FBackend = typename TTraits::Backend;
    using FOutput = typename TTraits::FOutput;
    FBackend Backend;
    std::string Error;
    bool Attached = false;
public:
    template<class... Args> requires std::constructible_from<FBackend, Args...>
    explicit TProducer(Args&&... Values) : Backend(std::forward<Args>(Values)...) {}

    [[nodiscard]] std::string_view GetAttachError() const noexcept { return Error; }
    bool OnAttach(const FRenderContext& Context) override
    {
        if (Attached) return false;
        Error.clear();
        try
        {
            if (Backend.Initialize(Context, Error))
            {
                Attached = true;
                return true;
            }
        }
        catch (...)
        {
            Backend.Release(Context);
            throw;
        }
        Backend.Release(Context);
        return false;
    }
    void OnDetach(const FRenderContext& Context) noexcept override
    {
        if (std::exchange(Attached, false)) Backend.Release(Context);
    }
    void OnDeviceFault() noexcept override { Backend.Abandon(); Attached = false; }

    void OnRecord(const FRenderFrameContext& Context) override
    {
        auto* Board = Context.Blackboard;
        if (!Attached || !Board || !Context.Caps || Board->Contains<FOutput>()) return Context.RequestAbort();
        const auto* Input = Board->Find<typename TTraits::FInput>();
        typename FBackend::FOutput Result;
        if (!Input || !Backend.Record(Context, *Input, Result)) return Context.RequestAbort();
        const auto* Stored = Context.Builder.AllocObject<typename FBackend::FOutput>(std::move(Result));
        if (!Stored) return Context.RequestAbort();
        Board->Emplace<FOutput>(FOutput{Context.Builder.GetGraphId(), Stored});
    }
};

// Baked indirect light is a vertex interpolant. No sampling textures or
// surface cache allocations are requested by either forward profile.
struct FBakedGI
{
    static constexpr FRenderRequirements Requirements{};
    static constexpr const char* Source() noexcept
    {
        return "vec3 indirectLight(vec3 base, float metallic) { return Baked * base * (1.0-metallic); }\n";
    }
};

template<class TVisibility = FCPUVisibility, class TLights = FSimpleLights, class TIndirect = FBakedGI>
struct TMobileTraits
{
    using Visibility = TVisibilityTraits<TVisibility>;
    using LightCulling = TLightCullingTraits<TLights>;
    using Indirect = TIndirect;
};

template<class TVisibility = FGPUVisibility, class TLights = FClusteredLights, class TIndirect = FBakedGI>
using TForwardPlusTraits = TMobileTraits<TVisibility, TLights, TIndirect>;

namespace Detail
{
[[nodiscard]] std::string VertexProgram(const char* Instance);
[[nodiscard]] std::string FragmentProgram(const char* Lights, const char* GI, const char* Shadow);
[[nodiscard]] FRHIGraphicsPipelineState RasterState(bool Transparent) noexcept;
[[nodiscard]] bool CreateTargets(const FRenderFrameContext&, FRDGRenderTargetBindingSlots&);

template<class TDraws, class TLights, class TGI, class TSampling>
struct TLightingShader
{
    using FDraws = TDraws;
    using FGeometry = typename TDraws::FParameters;
    using FLighting = typename TLights::FParameters;
    using FShadow = typename TSampling::FParameters;
    MAHO_BEGIN_PASS_PARAMETERS(FParameters)
        MAHO_RENDER_TARGET_BINDING_SLOTS()
        MAHO_VERTEX_BUFFER(0, Vertices)
        MAHO_INDEX_BUFFER(Indices)
        MAHO_READ_BUFFER(ForwardObjects)
        MAHO_INCLUDE_SHADER_PARAMETERS(FGeometry, Geometry)
        MAHO_INCLUDE_SHADER_PARAMETERS(FLighting, Lights)
        MAHO_INCLUDE_SHADER_PARAMETERS(FShadow, Shadow)
        MAHO_SHADER_VALUE(FShaderMatrix4, ViewProjection)
        MAHO_SHADER_VALUE(FShaderFloat4, EyeWidth)
        MAHO_SHADER_VALUE(FShaderFloat4, SunHeight)
        MAHO_SHADER_VALUE(FShaderFloat4, SunRadiance)
    MAHO_END_PASS_PARAMETERS()
    // Project hooks run during shader compilation, under OnAttach's failure
    // boundary. The source for each type is immutable after its first success.
    struct FVertexSource
    {
        operator std::string_view() const
        {
            const char* Text = TDraws::VertexSource();
            if (!Text || !*Text) return {};
            static const auto Source = VertexProgram(Text);
            return Source;
        }
    };
    struct FFragmentSource
    {
        operator std::string_view() const
        {
            const char* Lights = TLights::FragmentSource();
            const char* GI = TGI::Source();
            const char* Shadow = TSampling::Source();
            if (!Lights || !*Lights || !GI || !*GI || !Shadow || !*Shadow) return {};
            static const auto Source = FragmentProgram(Lights, GI, Shadow);
            return Source;
        }
    };
    static constexpr FVertexSource VertexSource{};
    static constexpr FFragmentSource FragmentSource{};
};

// Only this graph can replay the alpha batches. The program is shared with
// opaque lighting. Alpha never clears attachments or writes the depth buffer.
template<class TShader>
struct TAlphaPacket
{
    static constexpr bool bDeclarationOnly = true;
    struct FCompleted {};
    std::uint64_t GraphId = 0;
    const typename TShader::FDraws* Draws = nullptr;
    TGraphicsPipeline<TShader> Pipeline{};
    typename TShader::FParameters Bindings{};
    bool Consumed = false;
};
} // namespace Detail

template<class TProfile, class TShadowPipeline>
struct TLightingTraits
{
    using FShadowPipeline = TShadowPipeline;
    using FVisibility = typename TProfile::Visibility::FOutput;
    using FLights = typename TProfile::LightCulling::FOutput;
    using FGI = typename TProfile::Indirect;
    using FPolicies = typename FShadowPipeline::FPolicies;
    // Explicit shadowed and unshadowed builds. A selected layout is mandatory.
    static_assert(std::tuple_size_v<FPolicies> <= 2, "Select one forward shadow layout");
    using FSampling = std::tuple_element_t<std::tuple_size_v<FPolicies> - 1, FPolicies>;
    using FInput = FView;
    using Backend = Detail::TLightingShader<typename TProfile::Visibility::Backend::FOutput,
        typename TProfile::LightCulling::Backend::FOutput, FGI, FSampling>;
    using FOutput = Detail::TAlphaPacket<Backend>;
    using FConsumes = std::tuple<FVisibility, FLights>;
    using FProduces = std::tuple<FOutput, FSceneColor, FSceneDepth>;
    static constexpr std::string_view Name = "Forward.Lighting";
    static constexpr std::int32_t Order = 200;
    static constexpr bool Required = true;
private:
    static consteval FRenderRequirements RequiredCapabilities()
    {
        FRenderRequirements R{};
        R.ShaderCompiler = true;
        R.ReverseZ = true;
        R.DepthFormat = ERHIFormat::D32_SFloat;
        R.SampleCount = ERHISampleCount::Count1;
        R.ShaderFormat = ERHIShaderFormat::SpirV;
        R.MinColorAttachments = 1;
        R.MinPushConstantBytes = sizeof(FShaderMatrix4) + 3*sizeof(FShaderFloat4);
        R = CombineRenderRequirements(R, FShadowPipeline::Requirements);
        return CombineRenderRequirements(R, FGI::Requirements);
    }
public:
    static constexpr FRenderRequirements Requirements = RequiredCapabilities();
};

template<class TTraits>
class TForwardRenderFeature final : public TRenderFeatureBase<TTraits>
{
    using FShader = typename TTraits::Backend;
    using FShadowPipeline = typename TTraits::FShadowPipeline;
    using FSampling = typename TTraits::FSampling;
    using FOutput = typename TTraits::FOutput;
    std::string Error;
    TCompiledShader<FShader> Compiled{};
    TGraphicsPipeline<FShader> Opaque{}, Alpha{};
public:
    [[nodiscard]] std::string_view GetAttachError() const noexcept { return Error; }
    bool OnAttach(const FRenderContext& Context) override
    {
        if (!Context.ShaderCompiler || Compiled || Opaque.IsValid()) return false;
        Error.clear();
        Compiled = Context.ShaderCompiler->Compile<FShader>(Error);
        return static_cast<bool>(Compiled);
    }
    void OnDetach(const FRenderContext&) noexcept override { OnDeviceFault(); }
    void OnDeviceFault() noexcept override { Compiled = {}; Opaque = {}; Alpha = {}; }

    void OnRecord(const FRenderFrameContext& Context) override
    {
        auto* Board = Context.Blackboard;
        if (!Board || Board->Contains<FRenderViews>() || Board->Contains<FOutput>()) return Context.RequestAbort();
        const auto* View = Board->Find<typename TTraits::FInput>();
        const auto* Draws = TTraits::FVisibility::Read(Context);
        const auto* Lights = TTraits::FLights::Read(Context);
        const typename FShadowPipeline::FViews* Shadows = nullptr;
        if (!View || !Draws || !Lights || !FShadowPipeline::Read(*Board, Shadows)
            || (Shadows && !Shadows->Captures.empty())) return Context.RequestAbort();

        typename FShader::FParameters P{};
        if constexpr (!std::same_as<FSampling, Shadow::FNoShadow>)
        {
            const auto* Packet = Shadows ? Shadows->Main.template Get<FSampling>() : nullptr;
            if (!Packet || !Packet->IsEnabled() || !Packet->IsValidFor(Context.Builder)) return Context.RequestAbort();
            P.Shadow = Packet->GetParameters();
        }
        if (!Opaque.IsValid() || !Alpha.IsValid())
        {
            if (!Compiled) return Context.RequestAbort();
            auto A = Context.Pipelines.PrepareGraphicsPipeline(Compiled, Detail::RasterState(false));
            auto B = Context.Pipelines.PrepareGraphicsPipeline(Compiled, Detail::RasterState(true));
            if (!A.IsValid() || !B.IsValid()) return Context.RequestAbort();
            Opaque = std::move(A);
            Alpha = std::move(B);
            Compiled = {};
        }

        if (!Detail::CreateTargets(Context, P.RenderTargets)) return Context.RequestAbort();
        P.Vertices = Draws->Vertices;
        P.Indices = Draws->Indices;
        P.ForwardObjects = Draws->Objects;
        P.Geometry = Draws->Parameters();
        P.Lights = Lights->Inputs;
        P.ViewProjection = View->ViewProjection;
        const auto& Eye = View->Eye;
        const auto& Sun = View->SunDirection;
        const auto& Color = View->SunRadiance;
        P.EyeWidth = {Eye[0], Eye[1], Eye[2], float(Context.TargetExtent.Width)};
        P.SunHeight = {Sun[0], Sun[1], Sun[2], float(Context.TargetExtent.Height)};
        P.SunRadiance = {Color[0], Color[1], Color[2], 0};
        if (!Context.Builder.AddPass("Forward.Opaque", Opaque, P, Draws->Draw(false))) return Context.RequestAbort();
        auto& Main = Board->Emplace<FRenderViews>().Main;
        Main.SceneColor = {P.RenderTargets[0].Texture, ERenderAlpha::Opaque};
        Main.SceneDepth = {P.RenderTargets.DepthStencil.Texture, true};
        if (Draws->HasAlpha()) Board->RequireResult<typename FOutput::FCompleted>();
        Board->Emplace<FOutput>(FOutput{Context.Builder.GetGraphId(), Draws, Alpha, P});
    }
};

template<class TLighting>
struct TAlphaTraits
{
    using FInput = typename TLighting::FOutput;
    using FConsumes = std::tuple<FInput>;
    using FOutput = typename FInput::FCompleted;
    using FProduces = std::tuple<FOutput>;
    static constexpr std::string_view Name = "Forward.Alpha";
    static constexpr std::int32_t Order = 400;
    static constexpr bool Required = true;
    static constexpr auto Requirements = TLighting::Requirements;
};

template<class TTraits>
class TAlphaRenderFeature final : public TRenderFeatureBase<TTraits>
{
public:
    void OnRecord(const FRenderFrameContext& Context) override
    {
        auto* Board = Context.Blackboard;
        if (!Board) return Context.RequestAbort();
        auto* Packet = Board->Find<typename TTraits::FInput>();
        const auto* Views = Board->Find<FRenderViews>();
        if (!Packet || !Views || Packet->Consumed || Packet->GraphId != Context.Builder.GetGraphId() || !Packet->Draws)
            return Context.RequestAbort();
        Packet->Consumed = true;
        if (!Packet->Draws->HasAlpha())
        {
            Board->Emplace<typename TTraits::FOutput>();
            return;
        }
        const auto& Main = Views->Main;
        auto P = Packet->Bindings;
        if (Main.bDepthOnly || !Main.SceneDepth.ReverseZ || Main.SceneColor.Alpha != ERenderAlpha::Opaque
            || Main.SceneDepth.Texture != P.RenderTargets.DepthStencil.Texture
            || Main.SceneColor.Texture != P.RenderTargets[0].Texture) return Context.RequestAbort();
        P.RenderTargets[0].Load = ERHILoadOp::Load;
        P.RenderTargets.DepthStencil.Load = ERHILoadOp::Load;
        P.RenderTargets.DepthStencil.ReadOnly = true;
        if (!Context.Builder.AddPass("Forward.Alpha", Packet->Pipeline, P, Packet->Draws->Draw(true)))
            return Context.RequestAbort();
        Board->Emplace<typename TTraits::FOutput>();
    }
};

template<class TProfile, class TShadowPipeline = Shadow::TShadowPipeline<>>
struct TForwardPipeline
{
    using FVisibility = TProducer<typename TProfile::Visibility>;
    using FLightCulling = TProducer<typename TProfile::LightCulling>;
    using FLightingTraits = TLightingTraits<TProfile, TShadowPipeline>;
    using FLighting = TForwardRenderFeature<FLightingTraits>;
    using FTranslucency = TAlphaRenderFeature<TAlphaTraits<FLightingTraits>>;
};
} // namespace Maho::Forward
