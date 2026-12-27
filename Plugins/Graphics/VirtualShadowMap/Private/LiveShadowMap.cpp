// Copyright (c) 2026 Maho Engine contributors.
#include "LiveShaders.h"
#include "PageRaster.h"
#include "Projection.h"
#include "Shaders.h"

#include <algorithm>
#include <array>
#include <limits>

namespace Maho::VirtualShadow
{
namespace
{
using namespace Detail;
using U = ERHIBufferUsage;
using T = ERHITextureUsage;
using FRect = std::array<unsigned,4>;

struct FHistory
{
    std::vector<FShadowProjection> Projections;
    std::uint64_t Revision = 0;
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
    TCompiledShader<TMarkDepth<false>> Mark;
    TCompiledShader<FKeepPages> Keep;
    TCompiledShader<FPageMasks> Masks;
    TCompiledShader<FPageRanks> Ranks;
    TCompiledShader<FAssignPages> Assign;
    TCompiledShader<FBinCasters> Bin;
    TCompiledShader<FRevokePages> Revoke;
    FPageRaster Raster;
    FHistory Last;
    std::weak_ptr<const FHistory> Declaration;
    std::uint64_t Pending = 0;
    bool Accepted = false;

public:
    ~FLiveProvider() override { Shutdown(); }
    bool Initialize(const FRenderContext& Ctx, const FLiveConfig& Options, std::string& Error)
    {
        if (!Ctx.RHI || !Ctx.ShaderCompiler || !Ctx.Caps) return false;
        const auto& Caps=Ctx.Caps->Raw;
        const auto Side=Options.PoolPagesXY;
        const auto Limit=Options.MaxCommands;
        if (!Side || Side>1024 || Side*PageSize>Caps.MaxTextureDimension2D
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
        if (!(Reset=Compiler.Compile<FReset>(Error)) || !(Mark=Compiler.Compile<TMarkDepth<false>>(Error))
            || !(Keep=Compiler.Compile<FKeepPages>(Error)) || !(Masks=Compiler.Compile<FPageMasks>(Error))
            || !(Ranks=Compiler.Compile<FPageRanks>(Error)) || !(Assign=Compiler.Compile<FAssignPages>(Error))
            || !(Bin=Compiler.Compile<FBinCasters>(Error)) || !(Revoke=Compiler.Compile<FRevokePages>(Error))
            || !Raster.Initialize(Ctx,Error)) return false;
        Config=Options;
        Device=Ctx.RHI;
        const auto Pixels=PageSize*Side;
        AtlasDesc={Pixels,Pixels,1,ERHIFormat::R32_UInt,T::ColorAttachment|T::Sampled|T::TransferSrc,"VSM.LivePool"};
        CacheDesc={4ull*Side*Side,U::Storage,ERHIMemoryUsage::GpuOnly,"VSM.SlotAddresses"};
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
        if (!Device || !Ctx.Caps || !G || !Declaration.expired() || G.GetGraphId()==Pending
            || !R.Sun.Levels || R.Sun.Levels>17 || R.Depth.Dilation>1 || !Finite(R.Depth.ClipToWorld)) return false;
        const unsigned Levels=R.Sun.Levels, Entries=Levels*TableStride, N=R.Geometry.ClusterCount;
        const auto& Caps=Ctx.Caps->Raw;
        const auto Limit=Caps.MaxStorageBufferRange;
        const auto Depth=G.GetTextureDesc(R.Depth.Depth);
        const unsigned Side=Config.PoolPagesXY, Slots=Side*Side, Capacity=Config.MaxCommands;
        if (!Depth || Depth->SampleCount!=ERHISampleCount::Count1 || !HasFlag(Depth->Usage,T::Sampled)
            || (Depth->Format!=ERHIFormat::D32_SFloat && Depth->Format!=ERHIFormat::R32_SFloat)
            || !Depth->Width || !Depth->Height || (Depth->Width+7ull)/8>Caps.MaxComputeWorkGroupCount[0]
            || (Depth->Height+7ull)/8>Caps.MaxComputeWorkGroupCount[1]
            || Levels*256u>Caps.MaxComputeWorkGroupCount[0] || Entries*20ull>Limit
            || R.Invalidate.size()>Limit/(Levels*16ull)
            || (N && (N*48ull>Limit || G.GetBufferSize(R.Geometry.Clusters)<N*48ull
                       || N>UINT32_MAX/Slots))) return false;

        auto H=std::make_shared<FHistory>();
        H->Revision=R.Revision;
        const bool KeepLayout=Accepted && Last.Projections.size()==Levels;
        const bool Reuse=KeepLayout && R.Revision && Last.Revision==R.Revision;
        std::vector<std::array<unsigned,3>> Scroll(Levels);
        std::vector<FRect> Invalid;
        for (const auto& Box:R.Invalidate)
        {
            if (!Finite(Box.Min)||!Finite(Box.Max)) return false;
            for (unsigned J=0;J<3;++J) if (Box.Max[J]<Box.Min[J]) return false;
        }
        for (unsigned I=0;I<Levels;++I)
        {
            auto& P=H->Projections.emplace_back();
            if (!Directional(R.Sun,I,P)) return false;
            auto& M=P.WorldToShadowUv;
            // Avoid invalidating every page for sub-texel motion along the
            // light direction. Leave at least twice the receiver radius.
            if (R.Sun.DepthScale>=4.f) M[14]=static_cast<float>(std::round(double(M[14])*8.)*.125);
            if (KeepLayout) Scroll[I]=ScrollDelta(Last.Projections[I].WorldToShadowUv,M);
            for (const auto& Box:R.Invalidate) Invalid.push_back(ProjectEdit(Box,M));
        }
        if (Invalid.empty()) Invalid.push_back({});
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
        const auto Marks=Temp(Entries*20ull,"VSM.Feedback");
        const auto Table=Temp(Entries*4ull,"VSM.LiveTable",U::TransferSrc);
        const auto Counts=Temp(64,"VSM.Stats",U::Indirect|U::TransferSrc);
        const unsigned Pages=Levels*16384u, PageBlocks=Pages/64u, SlotBlocks=(Slots+63u)/64u;
        const unsigned Blocks=std::max(PageBlocks,SlotBlocks);
        const auto Bits=Temp(Blocks*16ull,"VSM.Masks");
        const auto Starts=Temp((Blocks+1)*8ull,"VSM.Ranks");
        const auto Jobs=Temp(Slots*68ull,"VSM.Jobs");
        const auto Rejected=Temp(Slots*4ull,"VSM.Incomplete");
        if (!State.IsValid() || !Pool.IsValid()) return false;
        auto& Pipes=Ctx.Pipelines;
        const auto MaxThreads=std::min(Caps.MaxComputeWorkGroupCount[0],65535u)*64u;
        const auto Zero=[&](FRDGBufferHandle Buffer,unsigned Words)
        {
            return G.AddPass("VSM.Reset",Pipes.GetOrCreateComputePipeline(Reset),
                FReset::FParameters{Buffer,Words},Dispatch2D({std::min(Words,MaxThreads),1}));
        };
        if (!Zero(Rejected,Slots) || !Zero(Marks,Entries*5u) || !Zero(Table,Entries) || !Zero(Counts,16) || (!Accepted && !Zero(State,Slots))
            || !G.AddPass("VSM.MarkDepth",Pipes.GetOrCreateComputePipeline(Mark),
                TMarkDepth<false>::FParameters{{R.Depth.Depth},Projections,Marks,R.Depth.ClipToWorld,
                    Levels,Levels,R.Depth.Dilation,.001f},Dispatch2D({Depth->Width,Depth->Height}))
            || !G.AddPass("VSM.Retain",Pipes.GetOrCreateComputePipeline(Keep),
                FKeepPages::FParameters{Marks,Delta,Edits,State,Table,Counts,Jobs,
                    Side,unsigned(KeepLayout),unsigned(Reuse),static_cast<unsigned>(R.Invalidate.size())},Dispatch2D({Slots,1}))
            || !G.AddPass("VSM.Masks",Pipes.GetOrCreateComputePipeline(Masks),
                FPageMasks::FParameters{Marks,Table,State,Bits,Pages,Slots},Dispatch2D({Blocks*64u,1}))
            || !G.AddPass("VSM.Ranks",Pipes.GetOrCreateComputePipeline(Ranks),
                FPageRanks::FParameters{Bits,Starts,PageBlocks,SlotBlocks},Dispatch2D({128,1}))
            || !G.AddPass("VSM.Allocate",Pipes.GetOrCreateComputePipeline(Assign),
                FAssignPages::FParameters{Projections,Bits,Starts,State,Table,Counts,Jobs,Side},
                Dispatch2D({Pages,1}))) return false;
        FRDGBufferHandle Commands{},Draws{};
        if (N)
        {
            Commands=Temp(Capacity*20ull,"VSM.PageCommands",U::Indirect);
            Draws=Temp(Capacity*8ull,"VSM.PageDraws");
            if (!G.AddPass("VSM.BinCasters",Pipes.GetOrCreateComputePipeline(Bin),
                FBinCasters::FParameters{Projections,R.Geometry.Clusters,Table,Commands,Draws,Counts,
                    Rejected,Side,Capacity,Levels,N},Dispatch2D({std::min(N,MaxThreads),1}))
                || !G.AddPass("VSM.Revoke",Pipes.GetOrCreateComputePipeline(Revoke),
                    FRevokePages::FParameters{Rejected,State,Table,Counts,Jobs,Slots},Dispatch2D({Slots,1}))) return false;
        }
        if (!Raster.Record(Ctx,R.Geometry,Pool,Accepted,Side,Jobs,Draws,Commands,Counts,Capacity)) return false;

        Out.Shadows.Projections=H->Projections;
        Out.Shadows.GraphPageTable=Table;
        Out.Shadows.PhysicalPool={{},AtlasDesc,Pool};
        Out.Shadows.SunLevels=Levels;
        Out.Shadows.NearRadius=R.Sun.NearRadius;
        Out.Counters=Counts;
        Last=*H;
        Pending=G.GetGraphId();
        Declaration=H;
        Accepted=false;
        return true;
    }

    bool Observe(const FRDGExecution& Execution) noexcept override
    {
        if (!Execution || Execution.GraphId!=Pending || !Pending) return false;
        const auto Status=Execution.GetStatus();
        if (Status==ERDGSubmitStatus::Invalid) return false;
        Declaration.reset();
        Accepted=Status==ERDGSubmitStatus::Accepted;
        if (Status!=ERDGSubmitStatus::Pending) Pending=0;
        return Accepted;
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
        Declaration.reset();
        Pending=0;
        Accepted=false;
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
