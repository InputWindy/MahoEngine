// Adapted from Maho2 SurfaceCache (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include "CaptureInternal.h"
#include "CardUpdates.h"
#include <optional>
#include "SurfaceCacheShaders.h"
#include <cstring>

#include <algorithm>
#include <bit>
#include <cmath>
#include <tuple>

namespace Maho::SurfaceCache
{
using F = ERHIFormat;
using U = ERHITextureUsage;
constexpr unsigned Index(ELayer L) { return static_cast<unsigned>(L); }

namespace
{
using namespace Detail;
using T = ERHITextureState;
using B = ERHIBufferState;
using BU = ERHIBufferUsage;
using FWords = std::array<std::uint32_t,4>;
constexpr auto Depth=Index(ELayer::Depth), Radiance=Index(ELayer::Radiance), Sky=Index(ELayer::Sky);
constexpr auto Frames=Index(ELayer::Frames), Moments=Index(ELayer::Moments);
struct FUniform
{
    FShaderFloat4 ToSun{}, Sun{}, Params{};
    FWords Window{};
    std::array<FShaderFloat4,9> SH{};
    FShaderMatrix4 Shadow{};
};
static_assert(sizeof(FUniform)==17*16 && sizeof(FLight)==48);
FShaderFloat4 Extend(FShaderFloat3 V,float W) { return {V[0],V[1],V[2],W}; }
bool Finite(const auto& V) { return std::ranges::all_of(V,[](float X){ return std::isfinite(X); }); }
bool Rgb(FShaderFloat3 V) { return std::ranges::all_of(V,[](float X){ return X>=0 && X<=65504; }); }
bool Unit(FShaderFloat3 V)
{
    return std::abs(V[0]*V[0]+V[1]*V[1]+V[2]*V[2]-1)<.001f;
}

// Validate layout before any pass is registered. Overlapping tiles would race
// in a compute dispatch, even if the two objects are never visible together.
bool Validate(const FRDGGraphView& Graph,const FRequest& R,const FCardHistory* Previous)
{
    if (!R.Capture || !R.Capture.use_count() || !R.Sky || !R.Sky.use_count() || R.MaxDeferredUpdates==UINT32_MAX
        || !Unit(R.ToSun) || !Rgb(R.SunRadiance)
        || !Finite(R.Eye) || !(R.SkyScale>=0 && R.SkyScale<=65504)
        || !Finite(R.WorldToShadowUv) || !std::isfinite(R.ShadowBias)
        || !(R.Blend>=0 && R.Blend<=1) || !(R.Bounce>=0 && R.Bounce<=1)
        || !(R.BounceDistance>0 && R.BounceDistance<=1e5f)
        || !(R.DepthTolerance>0 && R.DepthTolerance<=1) || R.Lights.size()>1024) return false;
    if (R.SunDepth.IsValid() && R.SunRadiance!=FShaderFloat3{})
    {
        // A matching content version cannot make a handle from another
        // graph valid, even on a read-only or completely deferred update.
        const auto D=Graph.GetTextureDesc(R.SunDepth);
        if (!D || D->Dimension!=ERHITextureDimension::Texture2D || D->ArrayLayers!=1
            || D->Depth!=1 || D->SampleCount!=ERHISampleCount::Count1 || D->Format==F::Unknown
            || IsIntegerColorFormat(D->Format) || !HasFlag(D->Usage,U::Sampled)) return false;
    }
    for (const auto& Light : R.Lights)
        if (!Finite(Light.Position) || !Rgb(Light.Radiance) || !(Light.Radius>0 && Light.Radius<=1e8f)
            || !Unit(Light.Direction) || !(Light.CosOuter>=-1 && Light.CosInner<=1
                && Light.CosInner>Light.CosOuter)) return false;
    const auto& A=*R.Capture;
    if (!A.Edge || A.Edge%128 || A.Edge>8192 || A.Objects.empty() || A.Cards.empty()
        || A.Objects.size()>A.Cards.size() || A.Cards.size()>std::uint64_t(A.Edge/16)*(A.Edge/16)
        || !std::has_single_bit(R.Sky->Edge) || R.Sky->Edge>1024) return false;
    std::size_t CubeWords=0;
    for (auto N=R.Sky->Edge; N; N/=2) CubeWords+=24*N*N;
    if (R.Sky->Cube.size()!=CubeWords) return false;
    for (const auto& C : R.Sky->SH) if (!Finite(C)) return false;
    if (Previous && SameSnapshot(Previous->Capture,R.Capture)) return true;
    std::vector<bool> Used((A.Edge/16)*(A.Edge/16));
    std::size_t Bytes=0;
    for (const auto& C : A.Cards)
    {
        const auto& Rect=C.AtlasRect;
        const auto Aligned=[&](float V) { return V>=0 && V<=float(A.Edge) && float(unsigned(V)&~15u)==V; };
        if (!std::ranges::all_of(Rect,Aligned) || Rect[2]<16 || Rect[3]<16
            || Rect[2]>128 || Rect[3]>128 || Rect[0]+Rect[2]>float(A.Edge) || Rect[1]+Rect[3]>float(A.Edge)
            || !Finite(C.CenterExtentZ) || !Finite(C.WorldOrigin) || !Finite(C.WorldAxisXExtentX)
            || !Finite(C.WorldAxisYExtentY) || !Finite(C.WorldAxisZ) || C.CenterExtentZ[3]<=0
            || C.WorldAxisXExtentX[3]<=0 || C.WorldAxisYExtentY[3]<=0 || (C.Meta[3]&3u)!=3u) return false;
        const auto X=unsigned(Rect[0])/16,Y=unsigned(Rect[1])/16,W=unsigned(Rect[2])/16,H=unsigned(Rect[3])/16;
        for (auto J=Y;J<Y+H;++J)
        for (auto I=X;I<X+W;++I)
        {
            const auto K=J*(A.Edge/16)+I;
            if (Used[K]) return false;
            Used[K]=true;
        }
        Bytes+=14u*256u*W*H;
    }
    if (Bytes!=A.Texels.size()) return false;
    std::uint32_t Next=0;
    for (const auto& O : A.Objects)
    {
        if (!(O.Meta[3]&1u) || !O.Meta[1] || O.Meta[2]!=Next || O.Meta[1]>A.Cards.size()-Next
            || !Finite(O.WorldBoundsCenter) || !Finite(O.WorldBoundsExtent)) return false;
        std::uint32_t First=0;
        for (std::uint32_t D=0;D<6;++D)
        {
            auto N=O.Lookup[D]>>16;
            if (!N) continue;
            if (N>255 || (O.Lookup[D]&65535u)!=First || First+N>O.Meta[1]) return false;
            for (std::uint32_t J=0;J<N;++J)
            {
                const auto& C=A.Cards[Next+First+J];
                if (C.Meta[1]!=D || C.Meta[2]!=O.Meta[0]) return false;
            }
            First+=N;
        }
        if (First!=O.Meta[1]) return false;
        Next+=First;
    }
    return Next==A.Cards.size() && (!A.Lookup.Nodes() || A.Lookup.Matches(A.Objects));
}

FRDGBufferHandle Upload(FRDGGraphView& Graph, const auto& V, BU Usage, std::string_view Name)
{
    const auto Bytes=std::as_bytes(std::span(V));
    return Graph.CreateTransientBuffer({Bytes.size(),Usage,ERHIMemoryUsage::CpuToGpu,Name},Bytes);
}

bool Transfer(FRDGGraphView& Graph, const FRequest& R, FOutput& Out)
{
    const auto Images=Out.Images;
    const auto Source=Upload(Graph,R.Capture->Texels,BU::TransferSrc,"SurfaceCache.Pages");
    const auto Faces=Upload(Graph,R.Sky->Cube,BU::TransferSrc,"SurfaceCache.Mips");
    Out.TextureUploadBytes=R.Capture->Texels.size()+R.Sky->Cube.size()*sizeof(std::uint16_t);
    const auto Edge=R.Sky->Edge;
    std::vector<FRHITextureCopyRegion> Regions;
    Regions.reserve(R.Capture->Cards.size());
    for (const auto& Card : R.Capture->Cards)
    {
        const auto& T0=Card.AtlasRect;
        Regions.push_back({0,0,1,{int(T0[0]),int(T0[1]),0},{unsigned(T0[2]),unsigned(T0[3]),1}});
    }
    return Graph.AddPass("SurfaceCache.Upload",[&](IRDGPassBuilder& Pass) -> FRDGExecuteFn
    {
        if (!Pass.ReadBuffer(Source,B::TransferSrc) || !Pass.ReadBuffer(Faces,B::TransferSrc)
            || !Pass.WriteTexture(Images[Sky],T::TransferDst)) return {};
        for (unsigned I=0;I<=Depth;++I)
            if (!Pass.WriteTexture(Images[I],T::TransferDst)) return {};
        return [Source,Faces,Images,Regions=std::move(Regions),Edge](const FRDGPassContext& C)
        {
            std::uint64_t Offset=0;
            const auto Staging=C.GetRHIBuffer(Source);
            for (const auto& Region : Regions)
            for (unsigned I=0;I<=Depth;++I)
            {
                C.CommandList.CopyBufferToTexture(Staging,C.GetRHITexture(Images[I]),Region,Offset);
                Offset+=Region.Extent.Width*Region.Extent.Height*(I==Depth ? 2u : 4u);
            }
            Offset=0;
            const auto SkyBuffer=C.GetRHIBuffer(Faces);
            const auto Cube=C.GetRHITexture(Images[Sky]);
            unsigned Mip=0;
            for (unsigned N=Edge;N;N/=2,++Mip)
            {
                C.CommandList.CopyBufferToTexture(SkyBuffer,Cube,{Mip,0,6,{}, {N,N,1}},Offset);
                Offset+=6u*N*N*8u;
            }
        };
    }, R.Resident ? ERDGPassFlags::NeverCull : ERDGPassFlags::None);
}

bool CopyHistory(FRDGGraphView& Graph, FRDGTextureHandle Source, FRDGTextureHandle Dst)
{
    return Graph.AddPass("SurfaceCache.HistoryCopy",[=](IRDGPassBuilder& P) -> FRDGExecuteFn
    {
        if (!P.ReadTexture(Source,T::TransferSrc) || !P.WriteTexture(Dst,T::TransferDst)) return {};
        return [=](const FRDGPassContext& C) {
            C.CommandList.BlitTexture(C.GetRHITexture(Source),C.GetRHITexture(Dst),false);
        };
    });
}

void PrepareWork(const FRequest& R,std::span<const unsigned> Order,std::vector<FWords>& Work,const FOutput& Out)
{
    const auto& A=*R.Capture;
    // Owners are only needed for the optional bounce path. Locate selected
    // cards in the ordered object ranges without an atlas-sized owner table.
    Work.reserve(Out.RelitTiles+R.Lights.size()*3);
    Work.resize(R.Lights.size()*3);
    if (!R.Lights.empty()) std::memcpy(Work.data(),R.Lights.data(),R.Lights.size_bytes());
    for (const auto Id : Order)
    {
        const auto& C=A.Cards[Id];
        unsigned Begin=0,Count=0;
        if (R.Bounce>0 && !Out.HistoryReset)
        {
            const auto It=std::upper_bound(A.Objects.begin(),A.Objects.end(),Id,
                [](unsigned Key,const FSurfaceCardSet& Object) {return Key<Object.Meta[2];});
            const auto& O=(It-1)->Meta;
            Begin=O[2];
            Count=O[1];
        }
        for (unsigned Y=0;Y<unsigned(C.AtlasRect[3]);Y+=8)
        for (unsigned X=0;X<unsigned(C.AtlasRect[2]);X+=8)
            Work.push_back({Id,X|(Y<<16),Begin,Count});
    }
}

class FProvider final : public ISurfaceCache
{
    using FVariants=std::tuple<TCompiledShader<TRelight<false,false>>,TCompiledShader<TRelight<false,true>>,
                              TCompiledShader<TRelight<true,false>>,TCompiledShader<TRelight<true,true>>>;
    FVariants Variants;
    bool Ready=false;
    std::optional<FCardHistory> Last, Proposed;
    std::uint64_t Awaiting=0;
    FRDGExecution Submitted{};

    // No wait for a pending graph. Until submission is confirmed the old
    // textures may already have changed. A subsequent writer initializes all
    // cards instead of claiming a hit on either unconfirmed version.
    void Confirm() noexcept
    {
        if (Submitted.GetStatus()==ERDGSubmitStatus::Accepted) Last=std::move(Proposed);
        else Last.reset();
        Proposed.reset();
        Submitted={};
    }

    template<bool Bounce,bool Shadow>
    bool Dispatch(const FRenderFrameContext& Ctx,const FRequest& R,const FOutput& Out,
                  FRDGBufferHandle Params,FRDGBufferHandle Jobs,FRDGTextureHandle Previous,
                  FRHIExtent2D Extent) const
    {
        using S=TRelight<Bounce,Shadow>;
        const auto Program=Ctx.Pipelines.GetOrCreateComputePipeline(std::get<TCompiledShader<S>>(Variants));
        const auto& I=Out.Images;
        typename S::FParameters P{};
        P.Lighting=Params;
        P.Cards=Out.Binding.Cards;
        P.Work=Jobs;
        P.Albedo=I[Index(ELayer::Albedo)];
        P.Normal=I[Index(ELayer::Normal)];
        P.Emissive=I[Index(ELayer::Emissive)];
        P.Depth=I[Depth];
        P.Temporal.Radiance=I[Radiance];
        P.Temporal.Frames=I[Frames];
        P.Temporal.Moments=I[Moments];
        if constexpr (Bounce) P.Temporal.Previous=Previous;
        if constexpr (Shadow) P.Projected.SunDepth=R.SunDepth;
        auto Flags=R.Resident ? ERDGPassFlags::NeverCull : ERDGPassFlags::None;
        if (Ctx.Caps->bAsyncComputeActive) Flags=Flags|ERDGPassFlags::AsyncCompute;
        return Ctx.Builder.AddPass("SurfaceCache.Relight",Program,P,Dispatch2D(Extent),Flags);
    }
public:
    bool Build(std::span<const FMesh> Meshes, std::uint32_t Edge, FCapture& Out, std::string& Error) const override
    {
        return Detail::Build(Meshes,Edge,Out,Error);
    }
    bool BakeSky(const FSkyDome& Dome,std::uint32_t Edge,FSky& Out) const override
    {
        return Detail::Bake(Dome,Edge,Out);
    }
    bool Initialize(const FRenderContext& Ctx,std::string& Error) override
    {
        if (Ready || !Ctx.ShaderCompiler) return false;
        auto Compile=[&]<class S>(TCompiledShader<S>& Program)
        {
            Program=Ctx.ShaderCompiler->Compile<S>(Error);
            return static_cast<bool>(Program);
        };
        Ready=std::apply([&](auto&... Program){ return (Compile(Program) && ...); },Variants);
        return Ready;
    }

    void Reset() noexcept override
    {
        Last.reset();
        Proposed.reset();
        Awaiting=0;
        Submitted={};
    }

    bool Observe(const FRDGExecution& Execution) noexcept override
    {
        const auto Status=Execution.GetStatus();
        if (!Awaiting || Awaiting!=Execution.GraphId || !Execution
            || (Status!=ERDGSubmitStatus::Accepted && Status!=ERDGSubmitStatus::Pending))
        {
            // A read-only declaration could not have changed the atlas.
            // Losing its submission must not discard the last accepted bake.
            if (Proposed) Reset();
            else Awaiting=0;
            return false;
        }
        Awaiting=0;
        if (Proposed)
        {
            Submitted=Execution;
            if (Status==ERDGSubmitStatus::Accepted) Confirm();
        }
        return true;
    }

    bool Record(const FRenderFrameContext& Ctx,const FRequest& R,FOutput& Out) override
    {
        if (!Ready || !Ctx.Caps || (R.Resident && Awaiting)) return false;
        if (R.Resident && Proposed) Confirm();
        const auto* Prior=R.Resident && Last ? &*Last : nullptr;
        if (!Validate(Ctx.Builder,R,Prior)) return false;
        const auto& A=*R.Capture;
        const auto& Caps=Ctx.Caps->Raw;
        if (A.Edge>Caps.MaxTextureDimension2D || sizeof(FUniform)>Caps.MaxUniformBufferRange
            || A.Cards.size()*sizeof(FSurfaceCard)>Caps.MaxStorageBufferRange
            || FCardLookup::TableBytes(static_cast<unsigned>(A.Objects.size()),A.Lookup.Nodes()!=0)
                >Caps.MaxStorageBufferRange) return false;
        auto& Graph=Ctx.Builder;
        const auto Descs=Describe(A.Edge,R.Sky->Edge);
        FOutput Result;
        FCardHistory Next(R);
        std::vector<unsigned> Order;
        const auto Limit=std::uint32_t((std::min<std::uint64_t>)(R.CardBudget,Ctx.Budget.Remaining()));
        if (!SelectCards(R,Prior,Next,Limit,Order,Result)) return false;
        std::vector<FWords> Work;
        const auto ObjectsBytes=FCardLookup::TableBytes(unsigned(A.Objects.size()),A.Lookup.Nodes()!=0);
        std::uint64_t Required=ObjectsBytes+A.Cards.size()*sizeof(FSurfaceCard);
        if (!Order.empty())
        {
            // Check the hard limit before expanding a card into up to 256
            // work items. The validated rectangles cannot overlap.
            for (const auto Id : Order)
            {
                const auto& Rect=A.Cards[Id].AtlasRect;
                Result.RelitTiles+=(unsigned(Rect[2])/8)*(unsigned(Rect[3])/8);
            }
            const auto JobBytes=R.Lights.size_bytes()+Result.RelitTiles*sizeof(FWords);
            if (!Result.RelitTiles || JobBytes>Caps.MaxStorageBufferRange) return false;
            Required+=sizeof(FUniform)+JobBytes;
        }
        if (Result.Update==EUpdate::Upload)
            Required+=A.Texels.size()+R.Sky->Cube.size()*sizeof(std::uint16_t);
        // The resident atlas belongs to its owner. Account for transient
        // logical storage, CPU upload buffers and any bounce history copy.
        if (!R.Resident)
            Required+=std::uint64_t(A.Edge)*A.Edge*(14+8+1+4)+R.Sky->Cube.size()*sizeof(std::uint16_t);
        if (!Order.empty() && R.Bounce>0 && !Result.HistoryReset)
            Required+=std::uint64_t(A.Edge)*A.Edge*8;
        if (!Ctx.Budget.ReserveBytes(Required)) return false;
        if (!Order.empty()) PrepareWork(R,Order,Work,Result);
        auto& I=Result.Images;
        for (std::size_t K=0;K<I.size();++K)
        {
            const auto& D=Descs[K];
            if (R.Resident)
            {
                const auto& Declared=R.Resident->Descs[K];
                if (!R.Resident->Textures[K].IsValid() || Declared.Width!=D.Width
                    || Declared.Height!=D.Height || Declared.Format!=D.Format
                    || Declared.ArrayLayers!=D.ArrayLayers || Declared.Depth!=D.Depth
                    || Declared.Dimension!=D.Dimension || Declared.MipLevels!=D.MipLevels
                    || Declared.SampleCount!=D.SampleCount || !HasFlag(Declared.Usage,D.Usage)) return false;
                I[K]=Graph.ImportExternalTexture(D.DebugName,R.Resident->Textures[K],Declared,T::Undefined);
            }
            else I[K]=Graph.CreateTransientTexture(D);
            const auto Assigned=Graph.GetTextureDesc(I[K]);
            if (!Assigned || Assigned->Width!=D.Width || Assigned->Height!=D.Height || Assigned->Format!=D.Format
                || Assigned->Dimension!=D.Dimension || Assigned->MipLevels!=D.MipLevels
                || Assigned->SampleCount!=ERHISampleCount::Count1) return false;
            for (std::size_t J=0;J<K;++J) if (I[J]==I[K]) return false;
        }
        auto& Bound=Result.Binding;
        Bound.Radiance=I[Radiance];
        Bound.Depth=I[Depth];
        Bound.SkyCube=I[Sky];
        Bound.SkySH=R.Sky->SH;
        Bound.Cards=Upload(Graph,A.Cards,BU::Storage,"SurfaceCache.Cards");
        Bound.IndexedObjects=A.Lookup.Nodes()!=0;
        Bound.Objects=Bound.IndexedObjects ? Upload(Graph,A.Lookup.Packet(),BU::Storage,"SurfaceCache.ObjectIndex")
                                           : Upload(Graph,A.Objects,BU::Storage,"SurfaceCache.Objects");
        Bound.CardCount=static_cast<unsigned>(A.Cards.size());
        Bound.ObjectCount=static_cast<unsigned>(A.Objects.size());
        if (!Bound.Cards.IsValid() || !Bound.Objects.IsValid()) return false;
        const auto Publish=[&]
        {
            if (R.Resident)
            {
                Awaiting=Graph.GetGraphId();
                if (!Order.empty() || Result.Binding.DeferredCards || !Prior
                    || Prior->Lights!=Next.Lights || Prior->Global!=Next.Global)
                    Proposed=std::move(Next);
            }
            Ctx.Budget.Charge(Result.RelitCards);
            Out=Result;
            return true;
        };
        if (Order.empty()) return Publish();
        const auto Width=(std::min)(Result.RelitTiles,Caps.MaxComputeWorkGroupCount[0]);
        if (!Width) return false;
        const auto Height=(Result.RelitTiles+Width-1)/Width;
        if (Height>Caps.MaxComputeWorkGroupCount[1]) return false;
        const FRHIExtent2D Extent{Width*8,Height*8};
        FUniform Ubo;
        Ubo.ToSun=Extend(R.ToSun,R.SkyScale);
        Ubo.Sun=Extend(R.SunRadiance,R.ShadowBias);
        Ubo.Params={R.Blend,R.Bounce,R.BounceDistance,R.DepthTolerance};
        Ubo.Window={unsigned(R.Lights.size()),Result.RelitTiles,Width,unsigned(Ctx.FrameNumber)};
        for (unsigned K=0;K<Ubo.SH.size();++K) Ubo.SH[K]=Extend(Bound.SkySH[K],0);
        Ubo.Shadow=R.WorldToShadowUv;
        const auto Params=Upload(Graph,std::span(&Ubo,1),BU::Uniform,"SurfaceCache.Lighting");
        const auto Jobs=Upload(Graph,Work,BU::Storage,"SurfaceCache.Work");
        const bool Project=Next.Global.Projected;
        if (Result.HistoryReset)
        {
            if (Result.Update==EUpdate::Upload && !Transfer(Graph,R,Result)) return false;
            if (!(Project ? Dispatch<false,true>(Ctx,R,Result,Params,Jobs,{},Extent)
                          : Dispatch<false,false>(Ctx,R,Result,Params,Jobs,{},Extent))) return false;
        }
        else
        {
            Result.HistoryCopyBytes=std::uint64_t(A.Edge)*A.Edge*8;
            const auto Prev=Graph.CreateTransientTexture({A.Edge,A.Edge,1,F::R16G16B16A16_SFloat,
                U::TransferDst|U::Sampled,"SurfaceCache.Previous"});
            if (!CopyHistory(Graph,I[Radiance],Prev)) return false;
            if (!(Project ? Dispatch<true,true>(Ctx,R,Result,Params,Jobs,Prev,Extent)
                          : Dispatch<true,false>(Ctx,R,Result,Params,Jobs,Prev,Extent))) return false;
        }
        return Publish();
    }
};
} // namespace

std::unique_ptr<ISurfaceCache> CreateSurfaceCache() { return std::make_unique<FProvider>(); }
} // namespace Maho::SurfaceCache
