// Copyright (c) 2026 Maho Engine contributors.
// Shared source and image oracles for the material-free and overlay paths.
#pragma once
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>
#include <RenderFramework/RenderFramework.h>
#include <ForwardRenderFeature/ForwardRenderFeature.h>
#include <ShadowRenderFeature/CSM.h>
#include <PostProcessRenderFeature/PostProcessRenderFeature.h>
#include <UIRenderFeature/UIRenderFeature.h>
#include <OutputRenderFeature/OutputRenderFeature.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace
{
using namespace Maho;
using FClock = std::chrono::steady_clock;
constexpr FRHIExtent2D Size{320,180};
using FCascades = Shadow::TCSMTraits<2,128>;
using FShadows = Shadow::TShadowPipeline<FCascades::FSamplingPolicy>;
struct FSurfaces : Forward::FDefaultSurfaces
{
    static inline const std::array<FMaterialSurfaceProgram,2> Programs{{
        {"surf.BaseColor = custom0.rgb * step(-0.9, mp.WorldPos.x); surf.Emissive = custom1.rgb;"},
        {"surf.BaseColor = vec3(0,1,0) * step(-0.1, uv.x);"}}};
};
using FMobile = Forward::TForwardPipeline<Forward::TMobileTraits<
    Forward::FCPUVisibility, Forward::FSimpleLights, Forward::FBakedGI, FSurfaces>, FShadows>;
using FPlus = Forward::TForwardPipeline<Forward::TForwardPlusTraits<
    Forward::FGPUVisibility, Forward::FClusteredLights, Forward::FBakedGI, FSurfaces>, FShadows>;

#define CHECK(Expr) do { if (!(Expr)) throw std::runtime_error( \
    std::string("ForwardPipeline line ") + std::to_string(__LINE__) + " failed " #Expr); } while (false)

constexpr FShaderMatrix4 Identity{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
struct FInput
{
    std::vector<Forward::FObject> Objects;
    std::vector<Forward::FPointLight> Lights;
    FShaderFloat3 Sun{};
    FShaderFloat3 Direction{0,0,-1};
    float Strength = 1;
    FUIDrawSnapshot UI;
    bool MissingShadow = false;
    float Time = 0;
    const FMaterialSilhouettes* AnimatedCaster = nullptr;
    std::uint32_t VisibilityMask = ~0u;
    bool bCapture = false;
};

Forward::FMeshes Quad()
{
    Forward::FMeshes Bank;
    for (const FShaderFloat3& P : std::array<FShaderFloat3,4>{{{-1,-1,0}, {1,-1,0}, {1,1,0}, {-1,1,0}}})
        Bank.Vertices.push_back({P,{0,0,1},{0,.5f,0}});
    Bank.Indices = {0,1,2, 0,2,3};
    Bank.Sections = {{0,6}, {0,3}, {3,3}};
    // Two sections share a pivot, but are separated along their local Z axis.
    for (float Z : {.6f, .8f})
    {
        const auto Offset = static_cast<std::uint32_t>(Bank.Vertices.size());
        for (std::uint32_t I = 0; I < 4; ++I)
        {
            auto V = Bank.Vertices[I];
            V.Position[2] = Z;
            Bank.Vertices.push_back(V);
        }
        Bank.Sections.push_back({static_cast<std::uint32_t>(Bank.Indices.size()),6});
        for (auto I : {0u,1u,2u,0u,2u,3u}) Bank.Indices.push_back(Offset+I);
    }
    return Bank;
}

FUIDrawSnapshot Overlay()
{
    auto Atlas = std::make_shared<FUIDrawAtlas>();
    Atlas->Revision = Atlas->Width = Atlas->Height = 1;
    Atlas->RGBA = {std::byte{255}, std::byte{}, std::byte{}, std::byte{255}};
    auto P = std::make_shared<FUIDrawPacket>();
    P->Revision = 1;
    P->Width = P->Height = 1;
    P->Vertices = {{0,0,.5f,.5f,0xFFFFFFFFu}, {.1f,0,.5f,.5f,0xFFFFFFFFu}, {0,.1f,.5f,.5f,0xFFFFFFFFu}};
    P->Indices = {0,1,2};
    P->Commands.push_back({0,3,0,0,1,1});
    P->Atlases.push_back(std::move(Atlas));
    return P;
}

struct FHostInputs
{
    static constexpr bool bHasInlineFrameHooks = true;
    static void OnBeforeRecordInline(FRenderFrameContext& Ctx)
    {
        if (!Ctx.UserFrameData) return Ctx.RequestAbort();
        const auto& In = *static_cast<const FInput*>(Ctx.UserFrameData);
        auto& View = Ctx.Blackboard->Emplace<Forward::FView>();
        View.ViewProjection = Identity;
        View.Forward = In.Direction;
        View.Eye = {0,0,2};
        View.SunRadiance = In.Sun;
        View.Objects = In.Objects;
        View.Lights = In.Lights;
        View.Time = In.Time;
        View.VisibilityMask = In.VisibilityMask;
        View.bCapture = In.bCapture;
        Ctx.Blackboard->Emplace<FUIDrawSnapshot>(In.UI);
        if (In.MissingShadow) return;
        // World-space caster covers the left half, in front of the receiver.
        static constexpr std::array<Shadow::FCascadeVertex,4> V{{
            {{-1,-1,.9f}}, {{0,-1,.9f}}, {{0,1,.9f}}, {{-1,1,.9f}}}};
        // Authored mask and WPO case. A full-screen caster has the same
        // position and UV0 as the visible quad in the first half of the test.
        static constexpr std::array<Shadow::FCascadeVertex,4> Full{{
            {{-1,-1,.9f},{0,0}}, {{1,-1,.9f},{1,0}}, {{1,1,.9f},{1,1}}, {{-1,1,.9f},{0,1}}}};
        static constexpr std::array<std::uint32_t,6> Indices{0,1,2,0,2,3};
        static constexpr std::array Draws{Shadow::FCascadeDraw{0,6}};
        static constexpr std::array Animated{Shadow::FCascadeDraw{.FirstIndex=0,.IndexCount=6,.Program=1}};
        static constexpr std::array<FShaderMatrix4,2> Matrices{{
            {2,0,0,0, 0,2,0,0, 0,0,-1,0, 0,0,1,1},
            {1,0,0,0, 0,1,0,0, 0,0,-1,0, 0,0,1,1}}};
        const auto Upload = [&](const auto& Data, ERHIBufferUsage Use, const char* Name)
        {
            const auto Bytes = std::as_bytes(std::span(Data));
            return Ctx.Builder.CreateTransientBuffer({Bytes.size(), Use, ERHIMemoryUsage::CpuToGpu, Name}, Bytes);
        };
        Shadow::FCascadeGeometry Geometry{};
        Geometry.Vertices = Upload(In.AnimatedCaster ? Full : V, ERHIBufferUsage::Vertex, "ForwardTest.Casters");
        Geometry.Indices = Upload(Indices, ERHIBufferUsage::Index, "ForwardTest.Elements");
        Geometry.Draws = In.AnimatedCaster ? Animated : Draws;
        Geometry.Silhouettes = In.AnimatedCaster;
        Shadow::FCSMRequest Request{};
        Request.MaterialTime = In.Time;
        Request.Cascades.WorldToClip = Matrices;
        Request.Cascades.NormalOffset = Request.Cascades.OffsetPerLevel = 0;
        Request.Cascades.Strength = In.Strength;
        Request.Geometry = Ctx.Builder.AllocObject<Shadow::FCascadeGeometry>(Geometry);
        if (!Request.Geometry) return Ctx.RequestAbort();
        const auto* Stored = Ctx.Builder.AllocObject<Shadow::FCSMRequest>(Request);
        if (!Stored) return Ctx.RequestAbort();
        Ctx.Blackboard->Emplace<Shadow::TShadowRequests<FCascades>>().Main = Stored;
    }
};

template<bool Desktop, bool Async = false>
struct TPolicy : TComposeRenderPolicy<RenderPolicyMixins::THeadlessSurface,
    RenderPolicyMixins::TPruneMaterial, RenderPolicyMixins::TEnableShaderCompiler>, FHostInputs
{
    static constexpr auto ColorFormat = Desktop ? ERHIFormat::R16G16B16A16_SFloat : ERHIFormat::R8G8B8A8_UNorm;
    static constexpr bool bPreferTileTransient = !Desktop;
    static constexpr bool bRequireMultiDrawIndirect = Desktop;
    static constexpr bool bPreferAsyncCompute = Async;
    static constexpr bool bUseGpuTimings = true;
    static constexpr bool bHasInlineFrameHooks = true;
};

using FBasic = TRenderFramework<TPolicy<false>>;
static_assert(FBasic::SupportsPipeline<FMobile::FVisibility, FMobile::FLightCulling,
                                       FMobile::FLighting, FMobile::FTranslucency>());
static_assert(!FBasic::SupportsPipeline<FMobile::FVisibility, FPlus::FLightCulling, FMobile::FLighting>());
static_assert(!FBasic::SupportsPipeline<FMobile::FLightCulling, FPlus::FVisibility, FMobile::FLighting>());
static_assert(!FBasic::SupportsPipeline<FMobile::FVisibility, FMobile::FVisibility>());
static_assert(!FBasic::SupportsPipeline<FPlus::FTranslucency>());
static_assert(!FMobile::FVisibility::FFeatureTraits::Requirements.MultiDrawIndirect);
static_assert(FPlus::FVisibility::FFeatureTraits::Requirements.MultiDrawIndirect);

using FImage = std::vector<std::byte>;
using FPixel = std::array<int,4>;
FPixel Pixel(const FImage& Image, std::uint32_t X, std::uint32_t Y)
{
    FPixel Value{};
    for (unsigned C = 0; C < 4; ++C)
        Value[C] = std::to_integer<int>(Image.at((Y*Size.Width+X)*4+C));
    return Value;
}

void Expect(const FImage& Image, std::uint32_t X, std::uint32_t Y, FPixel Expected)
{
    const auto Actual = Pixel(Image, X, Y);
    for (unsigned C = 0; C < 4; ++C)
    {
        if (std::abs(Actual[C]-Expected[C]) <= 2) continue;
        std::fprintf(stderr, "pixel (%u,%u) channel %u expected %d got %d\n", X,Y,C,Expected[C],Actual[C]);
        CHECK(false);
    }
}

} // namespace
