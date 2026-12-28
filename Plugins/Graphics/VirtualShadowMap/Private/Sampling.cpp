// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <VirtualShadowMap/Sampling.h>
#include <VirtualShadowMap/Clipmap.h>
#include <RDG/IRDG.h>
#include "SamplingShaders.h"

#include <algorithm>
#include <numbers>
#include <string>

namespace Maho::VirtualShadow
{
namespace
{
struct FSampleProjection
{
    FShaderMatrix4 WorldToShadowUv{};
    FShaderFloat4 Info{}, Light{};
};

struct FSamplingData
{
    FShaderFloat4 Settings{}, Trace{}, Tuning{}, Lod{}, Jitter{};
    std::array<FSampleProjection, MaxSamplingProjections> Lights{};
};
static_assert(sizeof(FSamplingData) == SamplingRows * 16);

bool IsFinite(const auto& Values)
{
    return std::ranges::all_of(Values, [](float V) { return std::isfinite(V); });
}

// Reject singular or differently oriented levels. A ray crossing an atlas
// boundary changes UV scale, origin and depth scale, never its light basis.
bool PackOrthographic(const FShaderMatrix4& M, const FSampleProjection* First, FShaderFloat4& Info)
{
    if (M[3]!=0 || M[7]!=0 || M[11]!=0 || M[15]!=1) return false;
    for (unsigned K=0; K<3; ++K)
    {
        const auto Scale = std::hypot(M[K],M[4+K],M[8+K]);
        if (!(Scale>0) || !std::isfinite(Scale) || !std::isfinite(1.f/Scale)) return false;
        Info[K]=Scale;
        for (unsigned J=0; J<K; ++J)
        {
            double Dot=0;
            for (unsigned I=0; I<12; I+=4)
                Dot+=double(M[I+J])*M[I+K];
            if (std::abs(Dot) > .0001*Scale*Info[J]) return false;
        }
        if (First)
        {
            for (unsigned I=0; I<12; I+=4)
                if (std::abs(M[I+K]/Scale-First->WorldToShadowUv[I+K]/First->Info[K]) > .0001f) return false;
        }
    }
    Info[3] = 1.f/(std::min(Info[0],Info[1])*float(RootPages*PageSize));
    return Info[3]>0 && std::isfinite(Info[3]);
}

bool Pack(const FVirtualShadows& S, FSamplingData& Data)
{
    const auto& F=S.Filter;
    const float Radius=std::tan(F.SourceAngle * (std::numbers::pi_v<float>/360.f));
    Data.Settings={float(S.Projections.size()),float(S.SunLevels),S.NearRadius,Radius};
    Data.Trace={F.RayNear,float(F.Rays),float(F.Steps),F.DepthBias};
    Data.Tuning={F.SlopeClamp,S.PixelScale,F.RayLengthScale,F.LocalSourceRadius};
    Data.Lod=S.Projections[0].Params;
    if (!(std::abs(S.JitterPixels[0]) <= .5f && std::abs(S.JitterPixels[1]) <= .5f)) return false;
    Data.Jitter={S.JitterPixels[0], S.JitterPixels[1], 0, 0};
    const bool Live=(S.Projections[0].Meta[3]&16u)!=0;
    unsigned CubeFace=0;
    for (std::size_t I=0; I<S.Projections.size(); ++I)
    {
        const auto& P=S.Projections[I];
        if (!IsFinite(P.WorldToShadowUv) || !IsFinite(P.ShadowViewToClip) || !IsFinite(P.Params)
            || !IsFinite(P.LightParams) || P.Meta[0]!=I*TableStride || P.Meta[1]!=0
            || P.Meta[2]!=RootPages*PageSize || !(std::abs(P.Params[0]+P.Params[1])<=64)) return false;
        const auto Kind=P.Meta[3]&~17u;
        if ((I<S.SunLevels)!=(Kind==2u) || ((P.Meta[3]&16u)!=0)!=(Live && Kind==2u)) return false;
        auto& GPU=Data.Lights[I];
        GPU.WorldToShadowUv=P.WorldToShadowUv;
        GPU.Light=P.LightParams;
        if (Kind==2u)
        {
            if (!PackOrthographic(P.WorldToShadowUv,I ? &Data.Lights[0] : nullptr,GPU.Info)) return false;
            GPU.Light[3]=Live ? 1.f : 0.f; // radius is already packed in Settings.z
            continue;
        }
        if (!(P.LightParams[3]>0)) return false;
        if (Kind==4u)
        {
            if (CubeFace && P.LightParams!=S.Projections[I-CubeFace].LightParams) return false;
            CubeFace=(CubeFace+1u)%6u;
        }
        else if (CubeFace || Kind!=8u) return false;
        GPU.Info={P.ShadowViewToClip[0],P.Params[0]+P.Params[1],float(P.Meta[3]&1u),float(Kind==4u)};
    }
    return CubeFace==0;
}
} // namespace

const char* SamplingSource()
{
    static const auto Source=std::string(ClipmapSource) + SamplingShaders;
    return Source.c_str();
}

bool MatchesLocalLight(const FVirtualShadows& S, std::uint32_t Id, ELocal Kind,
                       const FShaderFloat3& Position, float Radius) noexcept
{
    if (Id<=S.SunLevels || Id>S.Projections.size() || S.Projections.size()>MaxSamplingProjections) return false;
    const auto& P=S.Projections[Id-1u];
    if (P.LightParams!=FShaderFloat4{Position[0],Position[1],Position[2],Radius}) return false;
    if (Kind==ELocal::Spot) return (P.Meta[3]&~1u)==8u;
    if (Kind!=ELocal::Point || (P.Meta[3]&~1u)!=4u || Id+5u>S.Projections.size()) return false;
    // Multiple adjacent point lights have no intervening marker.
    auto Start=Id-1u;
    while (Start>S.SunLevels && (S.Projections[Start-1].Meta[3]&4u)) --Start;
    return (Id-1u-Start)%6u==0;
}

bool BindSampling(FRDGGraphView& G, const FRHICapabilities& Caps, const FVirtualShadows& S, FSamplingInputs& Out)
{
    Out={};
    const auto& Pool=S.PhysicalPool;
    if (!G || S.Projections.empty() || S.Projections.size()>MaxSamplingProjections || S.SunLevels>17
        || S.SunLevels>S.Projections.size() || !(S.NearRadius>0) || !std::isfinite(S.NearRadius)
        || !(S.PixelScale>0) || !std::isfinite(S.PixelScale) || !S.Filter.IsValid()
        || S.GraphPageTable.IsValid()!=S.PageTable.empty() || Pool.Texture.IsValid()==Pool.GraphTexture.IsValid()
        || sizeof(FSamplingData)>Caps.MaxUniformBufferRange) return false;
    const auto Bytes=S.GraphPageTable.IsValid() ? G.GetBufferSize(S.GraphPageTable) : S.PageTable.size_bytes();
    if (Bytes!=S.Projections.size()*TableStride*sizeof(std::uint32_t) || Bytes>Caps.MaxStorageBufferRange) return false;

    FSamplingData Data{};
    if (!Pack(S,Data)) return false;
    FSamplingInputs Inputs{};
    Inputs.VsmPhysicalDepth = Pool.GraphTexture.IsValid() ? Pool.GraphTexture
        : G.ImportExternalTexture("VSM.SampleDepth",Pool.Texture,Pool.Desc);
    const auto D=G.GetTextureDesc(Inputs.VsmPhysicalDepth);
    if (!D || D->Format!=ERHIFormat::R32_UInt || D->Dimension!=ERHITextureDimension::Texture2D
        || D->SampleCount!=ERHISampleCount::Count1 || !D->Width || D->Width%PageSize || !D->Height || D->Height%PageSize
        || D->Depth!=1 || D->ArrayLayers!=1 || !HasFlag(D->Usage,ERHITextureUsage::Sampled)) return false;
    Inputs.VsmData=G.CreateTransientBuffer(
        {sizeof(Data),ERHIBufferUsage::Uniform,ERHIMemoryUsage::CpuToGpu,"VSM.SampleData"},
        std::as_bytes(std::span(&Data,1)));
    Inputs.VsmPageTable=S.GraphPageTable.IsValid() ? S.GraphPageTable : G.CreateTransientBuffer(
        {Bytes,ERHIBufferUsage::Storage,ERHIMemoryUsage::CpuToGpu,"VSM.SamplePages"},std::as_bytes(S.PageTable));
    if (!Inputs.VsmData.IsValid() || !Inputs.VsmPageTable.IsValid()) return false;
    Out=Inputs;
    return true;
}
} // namespace Maho::VirtualShadow
