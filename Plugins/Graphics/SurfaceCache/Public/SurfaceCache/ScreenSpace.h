// Adapted from Maho2 SurfaceCache (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <RenderFramework/IRenderFeature.h>
#include <array>
#include <memory>
#include <string>

namespace Maho::SurfaceCache
{
// Perspective reverse-Z with image Y pointing down. Camera basis vectors
// must be orthonormal. PreviousViewProjection maps into previous image NDC.
struct FScreenView
{
    FRDGTextureHandle Depth{}, Color{}, NormalRoughness{};
    FShaderFloat3 Eye{}, Forward{0,0,-1}, Right{1,0,0}, Up{0,1,0};
    float Near=.1f, Far=1000, TanHalfFovY=1;
    std::uint32_t Steps=24;
    float MaxTrace=200, StrideScale=1.35f, Thickness=2;
    std::array<FShaderFloat3,9> SkySH{};
    FShaderFloat3 ToSun{0,1,0}, SunColor{};
    FShaderMatrix4 PreviousViewProjection{};
};
struct FProbeImages
{
    FRDGTextureHandle Radiance{}, Geometry{}; // packed 8x8 octahedra and per-probe depth/normal
};
struct FProbeGather
{
    std::uint32_t Downsample=16;
    std::uint32_t Radius=1;
    float DepthThreshold=.15f;
    float NormalThresholdDegrees=25;
    FProbeImages History{};
    FProbeImages Target{};
};
struct FScreenProbes
{
    FProbeImages Images{};
    FRDGTextureHandle Trace{};
    std::uint32_t Downsample{};
};
struct FHybridReflections
{
    const FScreenProbes* Probes=nullptr;
    FRDGTextureHandle History{}, Target{};
    float SmoothThreshold=.2f, RoughThreshold=.5f, TraceRoughness=.6f, Fade=.1f;
    float GgxBias=.1f;
    std::uint32_t SpatialSamples=8;
};
struct FReflectionOutput
{
    FRDGTextureHandle Radiance{}, Hits{};
    FRDGBufferHandle Tiles{}; // row-major 8x8 tile classes 0=smooth, 1=hybrid, 2=rough
};

// Optional after lighting. Empty history explicitly disables reprojection.
// Omit targets to receive graph-local outputs. For temporal accumulation,
// alternate two application-owned RGBA16F sampled/storage sets. History and
// destination must never alias. Render-driver calls may throw on allocation
// failure. Abort declaration on any Record failure.
class IScreenSpace
{
public:
    virtual ~IScreenSpace()=default;
    [[nodiscard]] virtual bool Initialize(const FRenderContext& Ctx,std::string& Error)=0;
    [[nodiscard]] virtual bool RecordGather(const FRenderFrameContext& Ctx,const FScreenView& View,
                                            const FProbeGather& Options,FScreenProbes& Out) const=0;
    [[nodiscard]] virtual bool RecordReflections(const FRenderFrameContext& Ctx,const FScreenView& View,
                                                const FHybridReflections& Options,FReflectionOutput& Out) const=0;
};
[[nodiscard]] std::unique_ptr<IScreenSpace> CreateScreenSpace();
} // namespace Maho::SurfaceCache
