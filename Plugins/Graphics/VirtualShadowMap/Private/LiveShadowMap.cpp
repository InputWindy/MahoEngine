// Copyright (c) 2026 Maho Engine contributors.
#include <RenderFramework/Detail/AtlasHistory.h>
#include "LiveShaders.h"
#include "LiveResolution.h"
#include "PageRaster.h"
#include "Projection.h"
#include "Shaders.h"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <numbers>

namespace Maho::VirtualShadow
{
namespace
{
using namespace Detail;
using U = ERHIBufferUsage;
using T = ERHITextureUsage;
using FRect = std::array<unsigned,4>;

// The inverse projection maps a unit NDC offset to a world vector on
// the near plane. Divide by its perpendicular distance to the camera to
// recover tan(FovX/2), even for an off-centre frustum or projection jitter.
bool SetupClipmap(const FLiveRequest& R, unsigned Width, FDirectional& Light, float& MinLod)
{
    const auto& Settings=R.Resolution;
    const auto& M=R.ClipToWorld;
    if (!Finite(M) || !Finite(R.Camera) || !Positive(Settings.NearRadius)
        || !Positive(Settings.MinDepthRange) || !(std::abs(Settings.QualityBias)<=16)
        || !(Settings.Border>=0 && Settings.Border<=.5f)
        || Settings.MaxPressureLevels>4
        || !(Settings.MaxGeometryErrorTexels>=0 && std::isfinite(Settings.MaxGeometryErrorTexels))
        || !(Settings.TargetLoad>0 && Settings.TargetLoad<=1)
        || !R.Filter.IsValid()) return false;
    // Perspective and parallel projections, without an oblique near plane.
    // Matrix inversion leaves small residuals in the homogeneous row.
    const double W=double(M[11])+M[15];
    if (!(W>0) || std::max(std::abs(M[3]),std::abs(M[7]))>16*std::numeric_limits<float>::epsilon()*W)
        return false;
    const FAxis X{M[0],M[1],M[2]}, Y{M[4],M[5],M[6]};
    auto Normal=Cross(X,Y);
    const double Length=std::hypot(Normal[0],Normal[1],Normal[2]);
    if (!(Length>0)) return false;
    for (auto& Value:Normal) Value/=Length;
    // Check that varying clip depth actually moves the receiver off
    // the near plane, including for callers outside the scene feature.
    // The homogeneous derivative has a constant numerator.
    double Separation=0, Magnitude=0;
    for (unsigned K=0;K<3;++K)
    {
        const double A=double(M[8+K])*M[15], B=double(M[12+K])*M[11];
        Separation+=Normal[K]*(A-B);
        Magnitude+=std::abs(Normal[K])*(std::abs(A)+std::abs(B));
    }
    if (std::abs(Separation)<=16*std::numeric_limits<double>::epsilon()*Magnitude) return false;
    double Pixel=2.*std::hypot(X[0],X[1],X[2])/(Width*W);
    const bool Perspective=M[11]!=0;
    if (Perspective)
    {
        double Depth=0;
        for (unsigned K=0;K<3;++K)
            Depth+=Normal[K]*((double(M[K+8])+M[K+12])/W-R.Camera[K]);
        if (!(std::abs(Depth)>1.e-12)) return false;
        Pixel/=std::abs(Depth);
    }
    const auto Bias=std::log2(Pixel*Resolution/4.)+Settings.QualityBias;
    if (!std::isfinite(Bias)) return false;
    // The first transition occurs at one radius. At any larger distance
    // the chosen projection covers the receiver plus the grid snap.
    Light={R.Camera,R.Direction,Settings.Levels,Settings.NearRadius,8.f,
        Perspective ? static_cast<float>(1.+std::max(0.,Bias)) : 1.f};
    MinLod=Perspective?0.f:static_cast<float>(std::max(0.,Bias-std::log2(double(Settings.NearRadius))));
    return true;
}

struct FHistory
{
    std::vector<FShadowProjection> Projections;
    std::uint64_t Revision = 0;
    float GeometryError = 0;
    float MaterialTime = 0;
    bool Animated = false;
};

// An exact integral scroll preserves a page in light space. Never reuse
// depth across a change of basis, scale or light-space depth interval.
std::array<unsigned,3> ScrollDelta(const FShaderMatrix4& A, const FShaderMatrix4& B)
{
    for (unsigned I=0; I<16; ++I)
        if (I!=12 && I!=13 && A[I]!=B[I]) return {};
    std::array<unsigned,3> Shift{1,0,0};
    for (unsigned I=0; I<2; ++I)
    {
        const auto D = (B[12+I]-A[12+I])*RootPages;
        if (std::abs(D)>=RootPages || D!=std::trunc(D)) return {};
        Shift[1+I] = static_cast<unsigned>(static_cast<int>(D));
    }
    return Shift;
}

// Only edit bounds come from the host. The receiver set and the mapping
// from virtual pages to physical storage never leave the device.
FRect ProjectEdit(const FBounds& Box, const FShaderMatrix4& M)
{
    FRect R{};
    for (unsigned K=0; K<2; ++K)
    {
        double Low=M[12+K], High=Low, Magnitude=1. + std::abs(Low);
        for (unsigned J=0; J<3; ++J)
        {
            const auto A=double(M[4*J+K])*Box.Min[J], B=double(M[4*J+K])*Box.Max[J];
            Magnitude+=std::max(std::abs(A),std::abs(B));
            Low+=std::min(A,B);
            High+=std::max(A,B);
        }
        // Match the conservative error bound in the GPU cluster projection,
        // including cancellation when a floating origin is far from zero.
        Low-=2.e-6*Magnitude;
        High+=2.e-6*Magnitude;
        if (Low>1 || High<0) return {RootPages,RootPages,0,0};
        R[K]=static_cast<unsigned>(std::clamp(Low*RootPages,0.,127.));
        R[K+2]=static_cast<unsigned>(std::clamp(High*RootPages,0.,127.));
    }
    return R;
}

// Match FKeepPages' mip-zero address after scrolling. ProjectEdit returns
// inclusive bounds, with an inverted interval for an off-map box.
static_assert(RootPages==128);
constexpr unsigned RowWords=RootPages/32u;
constexpr unsigned EditWords=RootPages*RowWords;
void MarkEdit(std::span<std::uint32_t> Mask, const FRect& R)
{
    if (R[0]>R[2] || R[1]>R[3]) return;
    const auto First=R[0]/32u, Last=R[2]/32u;
    for (unsigned X=First; X<=Last; ++X)
    {
        const auto Left=X==First ? UINT32_MAX<<(R[0]&31u) : UINT32_MAX;
        const auto Right=X==Last ? UINT32_MAX>>(31u-(R[2]&31u)) : UINT32_MAX;
        for (unsigned Y=R[1]; Y<=R[3]; ++Y) Mask[Y*RowWords+X]|=Left&Right;
    }
}

template<class C>
FRDGBufferHandle UploadWords(FRDGGraphView& Graph, const C& Values, const char* Name)
{
    const auto Bytes = std::as_bytes(std::span(Values));
    return Graph.CreateTransientBuffer({Bytes.size(),U::Storage,ERHIMemoryUsage::CpuToGpu,Name},Bytes);
}

class FLiveProvider final : public ILiveShadowMap
{
    IRHIResources* Device = nullptr;
    FLiveConfig Config{};
    FRHIBufferDesc CacheDesc{};
    FRHITextureDesc AtlasDesc{};
    FRHIBufferHandle Cache{};
    FRHITextureHandle Atlas{};
    TCompiledShader<FReset> Reset;
    TCompiledShader<FMarkLive> Mark;
    TCompiledShader<FPressure> Pressure;
    TCompiledShader<FCoarsen> Coarsen;
    TCompiledShader<FKeepPages> Keep;
    TCompiledShader<FPageMasks> Masks;
    TCompiledShader<FPageRanks> Ranks;
    TCompiledShader<FAssignPages> Assign;
    TCompiledShader<TBinCasters<false>> Bin;
    TCompiledShader<TBinCasters<true>> BinGroups;
    TCompiledShader<FRevokePages> Revoke;
    FPageRaster Raster;
    Maho::Detail::TAtlasHistory<std::shared_ptr<const FHistory>> History;

public:
    ~FLiveProvider() override { Shutdown(); }
    bool Initialize(const FRenderContext& Ctx, const FLiveConfig& Options, std::string& Error)
    {
        if (!Ctx.RHI || !Ctx.ShaderCompiler || !Ctx.Caps) return false;
        const auto& Caps=Ctx.Caps->Raw;
        const auto Side=Options.PoolPagesXY;
        const auto Limit=Options.MaxCommands;
        if (!Side || Side>1024 || Side*PageSize>Caps.MaxTextureDimension2D
            || Caps.MaxPushConstantBytes<LivePushConstantBytes
            || !Limit || Limit>Caps.MaxIndirectDrawCount || Limit*20ull>Caps.MaxStorageBufferRange
            || !Caps.bDrawIndirectFirstInstance || !Caps.bDrawIndirectCount || (Limit>1 && !Caps.bMultiDrawIndirect)
            || Caps.MaxComputeWorkGroupSize[0]<64 || Caps.MaxComputeWorkGroupSize[1]<8
            || Caps.MaxComputeWorkGroupInvocations<64 || 68ull*Side*Side>Caps.MaxStorageBufferRange
            || (Side*Side+63)/64>Caps.MaxComputeWorkGroupCount[0])
        {
            Error="VSM live atlas, command budget or device capabilities out of range";
            return false;
        }
        auto& Compiler=*Ctx.ShaderCompiler;
        if (!Raster.Initialize(Ctx,Options.Silhouettes,Error)) return false;
        if (!(Reset=Compiler.Compile<FReset>(Error)) || !(Mark=Compiler.Compile<FMarkLive>(Error))
            || !(Pressure=Compiler.Compile<FPressure>(Error)) || !(Coarsen=Compiler.Compile<FCoarsen>(Error))
            || !(Keep=Compiler.Compile<FKeepPages>(Error)) || !(Masks=Compiler.Compile<FPageMasks>(Error))
            || !(Ranks=Compiler.Compile<FPageRanks>(Error)) || !(Assign=Compiler.Compile<FAssignPages>(Error))
            || !(Bin=Compiler.Compile<TBinCasters<false>>(Error))
            || !(BinGroups=Compiler.Compile<TBinCasters<true>>(Error)) || !(Revoke=Compiler.Compile<FRevokePages>(Error))) return false;
        Config=Options;
        Device=Ctx.RHI;
        const auto Pixels=PageSize*Side;
        AtlasDesc={Pixels,Pixels,1,ERHIFormat::R32_UInt,T::ColorAttachment|T::Sampled|T::TransferSrc,"VSM.LivePool"};
        CacheDesc={4ull*(3u*Side*Side+2u),U::Storage,ERHIMemoryUsage::GpuOnly,"VSM.SlotAddresses"};
        Atlas=Device->CreateTexture(AtlasDesc);
        Cache=Device->CreateBuffer(CacheDesc);
        if (Atlas.IsValid() && Cache.IsValid()) return true;
        Error="VSM live atlas allocation failed";
        return false;
    }

    bool Record(const FRenderFrameContext& Ctx, const FLiveRequest& R, FLiveResult& Out) override
    {
        Out={};
        auto& G=Ctx.Builder;
        const std::shared_ptr<const FHistory>* Prior = nullptr;
        if (!Device || !Ctx.Caps || !G || !History.Resolve(Prior)
            || !R.Resolution.Levels || R.Resolution.Levels>17) return false;
        const auto* Programs=R.Geometry.Silhouettes;
        const auto& Transition=R.Geometry.Transition;
        if (!std::isfinite(R.MaterialTime)
            || (Programs && (Programs->Programs.empty() || *Programs != Config.Silhouettes))
            || ((!Programs || R.Geometry.TimeInvariant) && !R.Geometry.AnimatedBounds.empty())
            || ((Transition.From || Transition.To || !Transition.Bounds.empty()) &&
                (!Transition.From || !Transition.To || Transition.From==Transition.To || Transition.Bounds.empty()))) return false;
        const auto& Settings=R.Resolution;
        const unsigned Levels=Settings.Levels, Entries=Levels*TableStride, N=R.Geometry.ClusterCount;
        const auto Groups=R.Geometry.ClusterGroupCount;
        const auto Rows=std::uint64_t{N}+Groups;
        const auto& Caps=Ctx.Caps->Raw;
        const auto Limit=Caps.MaxStorageBufferRange;
        const auto Depth=G.GetTextureDesc(R.Depth);
        const unsigned Side=Config.PoolPagesXY, Slots=Side*Side, Capacity=Config.MaxCommands;
        if (!Depth || Depth->Dimension!=ERHITextureDimension::Texture2D || Depth->Depth!=1
            || Depth->ArrayLayers!=1 || Depth->SampleCount!=ERHISampleCount::Count1 || !HasFlag(Depth->Usage,T::Sampled)
            || (Depth->Format!=ERHIFormat::D32_SFloat && Depth->Format!=ERHIFormat::R32_SFloat)
            || !Depth->Width || !Depth->Height || (Depth->Width+7ull)/8>Caps.MaxComputeWorkGroupCount[0]
            || (Depth->Height+7ull)/8>Caps.MaxComputeWorkGroupCount[1]
            || Levels*256u>Caps.MaxComputeWorkGroupCount[0] || Entries*20ull>Limit
            || R.Invalidate.size()>Limit/(Levels*16ull)
            || (Groups && Groups!=(std::uint64_t{N}+63)/64) || Rows>UINT32_MAX/12u
            || (N && (Rows*48ull>Limit || G.GetBufferSize(R.Geometry.Clusters)<Rows*48ull
                       || N>UINT32_MAX/Slots))) return false;

        FDirectional Sun{};
        float MinLod=0;
        if (!SetupClipmap(R,Depth->Width,Sun,MinLod)) return false;
        auto H=std::make_shared<FHistory>();
        H->Revision=R.Revision;
        H->GeometryError=Settings.MaxGeometryErrorTexels;
        H->MaterialTime=R.MaterialTime;
        H->Animated=Programs && !R.Geometry.TimeInvariant;
        const double Budget0=4.*Settings.NearRadius*H->GeometryError/(PageSize*RootPages);
        if (std::ldexp(Budget0,int(Levels)-1)>std::numeric_limits<float>::max()) return false;
        const bool Accepted=Prior!=nullptr;
        const FHistory Empty;
        const auto& Last=Accepted ? **Prior : Empty;
        const bool KeepLayout=Accepted && Last.Projections.size()==Levels;
        // A material may distinguish -0 from +0 through floatBitsToUint.
        const bool TimeChanged=H->Animated &&
            std::bit_cast<std::uint32_t>(Last.MaterialTime)!=std::bit_cast<std::uint32_t>(H->MaterialTime);
        // Only this view's accepted predecessor can use a delta. Another
        // view may still hold an older revision, or already use the new one.
        const bool Advance=Transition.From && Last.Revision==Transition.From && R.Revision==Transition.To;
        const bool Unchanged=Last.Revision==R.Revision && Last.Animated==H->Animated
            && (!Transition.To || Transition.To==R.Revision);
        const bool Reuse=KeepLayout && R.Revision && (Unchanged || Advance)
            && Last.GeometryError==H->GeometryError
            && (!TimeChanged || !R.Geometry.AnimatedBounds.empty());
        const auto Animated=Reuse && TimeChanged ? R.Geometry.AnimatedBounds : std::span<const FBounds>{};
        const auto Changes=Reuse && Advance ? Transition.Bounds : std::span<const FBounds>{};
        const auto Room=Limit/(Levels*16ull)-R.Invalidate.size();
        if (R.Geometry.AnimatedBounds.size()>Room || Changes.size()>Room-Animated.size()) return false;
        const auto EditCount=Animated.size()+R.Invalidate.size()+Changes.size();
        if (EditCount>UINT32_MAX/(4u*Levels)) return false;
        std::vector<std::array<unsigned,3>> Scroll(Levels);
        // Keep the allocation stable for this clipmap. An in-flight view
        // may consume the same animated time twice or skip a revision.
        // Switching the buffer size on those frames makes a warm slot
        // retire the idle size class, then allocate it on the next edit.
        // The existing table range check covers this smaller bitmap.
        const bool HasEdits=Reuse && EditCount!=0;
        std::vector<std::uint32_t> Invalid(Levels*EditWords);
        for (const auto Boxes:{R.Invalidate,R.Geometry.AnimatedBounds,Changes})
        for (const auto& Box:Boxes)
        {
            if (!Finite(Box.Min)||!Finite(Box.Max)) return false;
            for (unsigned J=0;J<3;++J) if (Box.Max[J]<Box.Min[J]) return false;
        }
        for (unsigned I=0;I<Levels;++I)
        {
            auto& P=H->Projections.emplace_back();
            const double Radius=std::ldexp(double(Sun.NearRadius),int(I));
            // Snapping the Z centre consumes at most one eighth of the
            // half-range. Keep the advertised minimum on both sides.
            Sun.DepthScale=static_cast<float>(std::max(8.,(8./7.)*Settings.MinDepthRange/Radius));
            if (!Directional(Sun,I,P)) return false;
            P.Meta[3]|=16u; // directional pressure metadata at TableStride-1
            P.Params[3]=MinLod;
            auto& M=P.WorldToShadowUv;
            // Avoid invalidating every page for sub-texel motion along the
            // light direction. Leave at least twice the receiver radius.
            M[14]=static_cast<float>(std::round(double(M[14])*8.)*.125);
            if (KeepLayout) Scroll[I]=ScrollDelta(Last.Projections[I].WorldToShadowUv,M);
            if (HasEdits && Scroll[I][0])
            {
                auto Mask=std::span(Invalid).subspan(I*EditWords,EditWords);
                for (const auto Boxes:{R.Invalidate,Animated,Changes})
                for (const auto& Box:Boxes) MarkEdit(Mask,ProjectEdit(Box,M));
            }
        }
        if (!G.AllocObject<std::shared_ptr<const FHistory>>(H)) return false;
        const auto Projections=UploadWords(G,H->Projections,"VSM.LiveProjections");
        const auto Delta=UploadWords(G,Scroll,"VSM.Scroll");
        const auto Edits=UploadWords(G,Invalid,"VSM.Changes");
        const auto State=G.ImportExternalBuffer(CacheDesc.DebugName,Cache,CacheDesc,
            Accepted ? ERHIBufferState::StorageReadWrite : ERHIBufferState::Undefined);
        const auto Pool=G.ImportExternalTexture(AtlasDesc.DebugName,Atlas,AtlasDesc,
            Accepted ? ERHITextureState::ShaderRead : ERHITextureState::Undefined);
        const auto Temp=[&](std::uint64_t Bytes, const char* Name, U Extra=U::Storage)
        {
            return G.CreateTransientBuffer({Bytes,U::Storage|Extra,ERHIMemoryUsage::GpuOnly,Name});
        };
        const unsigned Pages=Levels*16384u, PageBlocks=Pages/64u, SlotBlocks=(Slots+63u)/64u;
        const auto MaxShift=std::min(Settings.MaxPressureLevels,Levels-1u);
        const auto Budget=std::min(R.PageTarget,std::max(1u,static_cast<unsigned>(Slots*Settings.TargetLoad)));
        const auto MarkWords=Pages*(1u+MaxShift)+MaxShift;
        // Logical atlas + persistent page state. Charge every view once,
        // even on a hit. Transient graph storage belongs to RDG.
        if (!Ctx.Budget.ReserveBytes(std::uint64_t(Slots)*PageSize*PageSize*4u + CacheDesc.SizeBytes))
            return false;
        const auto Marks=Temp(MarkWords*4ull,"VSM.Feedback");
        const auto Table=Temp(Entries*4ull,"VSM.LiveTable",U::TransferSrc);
        const auto Counts=Temp(80ull,"VSM.Stats",U::Indirect|U::TransferSrc);
        const unsigned Blocks=std::max(PageBlocks,SlotBlocks);
        const auto Bits=Temp(Blocks*48ull,"VSM.Masks");
        const auto Starts=Temp((Blocks+1)*24ull,"VSM.Ranks");
        const auto Jobs=Temp(Slots*68ull,"VSM.Jobs");
        const unsigned DirtyWords=Slots+Pages/32u;
        const auto Rejected=Temp(DirtyWords*4ull,"VSM.IncompleteAndDirtyRows");
        if (!State.IsValid() || !Pool.IsValid()) return false;
        auto& Pipes=Ctx.Pipelines;
        const auto MaxThreads=std::min(Caps.MaxComputeWorkGroupCount[0],65535u)*64u;
        const auto Zero=[&](FRDGBufferHandle Buffer,unsigned Words)
        {
            return G.AddPass("VSM.Reset",Pipes.GetOrCreateComputePipeline(Reset),
                FReset::FParameters{Buffer,Words},Dispatch2D({std::min(Words,MaxThreads),1}));
        };
        const float Cone=R.Filter.Rays ? std::tan(R.Filter.SourceAngle*(std::numbers::pi_v<float>/360.f)) : 0.f;
        if (!Zero(Rejected,DirtyWords) || !Zero(Marks,MarkWords) || !Zero(Table,Entries) || !Zero(Counts,20)
            || (!Accepted && !Zero(State,3u*Slots+2u))
            || !G.AddPass("VSM.MarkDepth",Pipes.GetOrCreateComputePipeline(Mark),
                FMarkLive::FParameters{R.Depth,Projections,Marks,Counts,R.ClipToWorld,
                    Levels,Settings.Border,Cone,R.Filter.RayNear,R.Filter.RayLengthScale},Dispatch2D({Depth->Width,Depth->Height}))
            || (MaxShift && !G.AddPass("VSM.Coarsen",Pipes.GetOrCreateComputePipeline(Coarsen),
                FCoarsen::FParameters{Projections,Marks,Counts,State,Levels,Slots,Budget,MaxShift,unsigned(R.CameraCut)},
                Dispatch2D({Pages,1})))
            || !G.AddPass("VSM.Pressure",Pipes.GetOrCreateComputePipeline(Pressure),
                FPressure::FParameters{State,Counts,Marks,Table,Slots,Pages,Budget,MaxShift,unsigned(R.CameraCut)},Dispatch2D({1,1}))
            || !G.AddPass("VSM.Retain",Pipes.GetOrCreateComputePipeline(Keep),
                FKeepPages::FParameters{Marks,Delta,Edits,State,Table,Counts,Jobs,
                    Side,unsigned(KeepLayout),unsigned(Reuse),unsigned(HasEdits),Config.RetainGraphs,Pages},Dispatch2D({Slots,1}))
            || !G.AddPass("VSM.Masks",Pipes.GetOrCreateComputePipeline(Masks),
                FPageMasks::FParameters{Marks,Table,State,Counts,Bits,Pages,Slots},Dispatch2D({Blocks*64u,1}))
            || !G.AddPass("VSM.Ranks",Pipes.GetOrCreateComputePipeline(Ranks),
                FPageRanks::FParameters{Bits,Starts,PageBlocks,SlotBlocks},Dispatch2D({384,1}))
            || !G.AddPass("VSM.Allocate",Pipes.GetOrCreateComputePipeline(Assign),
                FAssignPages::FParameters{Projections,Bits,Starts,State,Table,Counts,Jobs,Rejected,Side},
                Dispatch2D({Pages,1}))) return false;
        FRDGBufferHandle Commands{},Draws{};
        if (N)
        {
            Commands=Temp(Capacity*20ull,"VSM.PageCommands",U::Indirect);
            Draws=Temp(Capacity*8ull,"VSM.PageDraws");
            if (Groups)
            {
                if (!G.AddPass("VSM.BinCasters",Pipes.GetOrCreateComputePipeline(BinGroups),
                    TBinCasters<true>::FParameters{Projections,R.Geometry.Clusters,Table,Commands,Draws,Counts,
                        Rejected,Marks,Side,Capacity,N,Pages,static_cast<float>(Budget0)},
                    Dispatch2D({std::min(Groups*32u,MaxThreads),1}))) return false;
            }
            else if (!G.AddPass("VSM.BinCasters",Pipes.GetOrCreateComputePipeline(Bin),
                TBinCasters<false>::FParameters{Projections,R.Geometry.Clusters,Table,Commands,Draws,Counts,
                    Rejected,Marks,Side,Capacity,N,Pages,static_cast<float>(Budget0)},
                    Dispatch2D({std::min(N,MaxThreads),1}))) return false;
            if (!G.AddPass("VSM.Revoke",Pipes.GetOrCreateComputePipeline(Revoke),
                    FRevokePages::FParameters{Rejected,Marks,State,Table,Counts,Jobs,Slots,Pages},Dispatch2D({Slots,1}))) return false;
        }
        if (!Raster.Record(Ctx,R.Geometry,Pool,Accepted,Side,Jobs,Draws,Commands,Counts,Capacity,R.MaterialTime)) return false;

        if (!History.Stage(G,H)) return false;
        Out.Shadows.Projections=H->Projections;
        Out.Shadows.GraphPageTable=Table;
        Out.Shadows.PhysicalPool={{},AtlasDesc,Pool};
        Out.Shadows.SunLevels=Levels;
        Out.Shadows.NearRadius=Settings.NearRadius;
        Out.Shadows.Filter=R.Filter;
        Out.Counters=Counts;
        return true;
    }

    void Shutdown() noexcept override
    {
        if (Device && Atlas.IsValid()) Device->DestroyTexture(Atlas);
        if (Device && Cache.IsValid()) Device->DestroyBuffer(Cache);
        OnDeviceFault();
    }

    void OnDeviceFault() noexcept override
    {
        Atlas={};
        Cache={};
        Device=nullptr;
        History={};
    }
};
} // namespace

std::unique_ptr<ILiveShadowMap> CreateLive(const FRenderContext& Ctx,const FLiveConfig& Options,std::string& Error)
{
    auto Provider=std::make_unique<FLiveProvider>();
    if (!Provider->Initialize(Ctx,Options,Error))
    {
        if (Error.empty()) Error="VSM live provider initialization failed";
        return {};
    }
    return Provider;
}
} // namespace Maho::VirtualShadow
