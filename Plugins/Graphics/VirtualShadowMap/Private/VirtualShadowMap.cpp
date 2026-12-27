// Adapted from Maho2 VirtualShadowMap (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include "PageCache.h"
#include "Shaders.h"

namespace Maho::VirtualShadow
{
namespace Detail
{
using U = ERHIBufferUsage;
using T = ERHITextureUsage;
static_assert(sizeof(FShaderFloat3)==12 && sizeof(FPage)==32);

template<class C>
FRDGBufferHandle Upload(FRDGGraphView& Graph, const C& Data, std::string_view Name)
{
    const auto Bytes = std::as_bytes(std::span(Data));
    return Graph.CreateTransientBuffer({Bytes.size(), U::Storage, ERHIMemoryUsage::CpuToGpu, Name}, Bytes);
}

class FProvider final : public IVirtualShadowMap
{
    FConfig Config{};
    FRHITextureDesc Desc{};
    FRHITextureHandle Pool{};
    IRHIResources* Rhi = nullptr;
    TCompiledShader<FReset> Reset;
    TCompiledShader<FMarkPages> MarkPages;
    TCompiledShader<TMarkDepth<false>> FloatDepth;
    TCompiledShader<TMarkDepth<true>> BitsDepth;
    TCompiledShader<FRaster> Raster;
    TGraphicsPipeline<FRaster> Pipeline;
    FPageCache Cache;
    // A declaration can write the shared atlas in the future. A graph-owned
    // snapshot is the lifetime token: abort, rejection and CPU retirement all
    // release it without retaining a graph reference or calling into its owner.
    std::weak_ptr<const FSnapshot> OpenDeclaration;
    std::uint64_t PendingGraph = 0;
    bool Ready = false, CanObserve = false;

    bool BuildTable(const FRenderFrameContext& Ctx, const FSnapshot& S, FResult& Out)
    {
        const auto Count = static_cast<unsigned>(S.Lights.size())*TableStride;
        auto& G = Ctx.Builder;
        auto& Table = Out.Shadows.GraphPageTable;
        Table = G.CreateTransientBuffer({Count*4ull, U::Storage | U::TransferSrc,
            ERHIMemoryUsage::GpuOnly, "VSM.PageTable"});
        if (!G.AddPass("VSM.ResetTable", Ctx.Pipelines.GetOrCreateComputePipeline(Reset),
            FReset::FParameters{Table,Count}, Dispatch2D({Count,1}))) return false;
        if (S.Pages.empty()) return true;
        Out.MarkedPages = Upload(G,S.Pages,"VSM.Marks");
        const auto N = static_cast<unsigned>(S.Pages.size());
        return G.AddPass("VSM.MarkPages", Ctx.Pipelines.GetOrCreateComputePipeline(MarkPages),
            FMarkPages::FParameters{Out.MarkedPages,Table,N}, Dispatch2D({N,1}));
    }

    bool RasterPages(const FRenderFrameContext& Ctx, const FSnapshot* S, const FRequest& R,
                     const std::vector<FShaderMatrix4>& Draws, bool Load, FResult& Out)
    {
        auto& G = Ctx.Builder;
        const auto State = Load ? ERHITextureState::ShaderRead : ERHITextureState::Undefined;
        const auto Target = G.ImportExternalTexture(Desc.DebugName,Pool,Desc,State);
        if (!Target.IsValid()) return false;
        Out.Shadows.PhysicalPool = {{},Desc,Target};
        if (Load && Draws.empty()) return true;

        FRDGRenderTargetBindingSlots Targets{};
        Targets[0] = {Target,Load ? ERHILoadOp::Load : ERHILoadOp::Clear,ERHIStoreOp::Store,{}};
        if (Draws.empty())
        {
            return G.AddPass("VSM.ClearAtlas", Targets,
                [](IRDGPassBuilder&, const FRHIRenderTargetLayout&) -> FRDGExecuteFn
                {
                    return [](const FRDGPassContext&) {};
                }, ERDGPassFlags::NeverCull);
        }
        const auto Depth = G.CreateTransientTexture({Desc.Width,Desc.Height,1,Ctx.Caps->DepthFormat,
            T::DepthStencilAttachment,"VSM.PageDepth"});
        Targets.DepthStencil = {Depth,ERHILoadOp::Clear,ERHIStoreOp::DontCare,0.f};
        if (!Pipeline.IsValid())
        {
            FRHIGraphicsPipelineState RasterState{};
            RasterState.DebugName = "VSM.PhysicalPageRaster";
            RasterState.CullMode = ERHICullMode::None;
            RasterState.bDepthTest = RasterState.bDepthWrite = true;
            RasterState.DepthCompareOp = ERHICompareOp::GreaterOrEqual;
            Pipeline = Ctx.Pipelines.PrepareGraphicsPipeline(Raster,RasterState);
        }
        const auto Matrices = Upload(G,Draws,"VSM.WorldToPage");
        const auto N = R.GraphCasters.IsValid() ? R.VertexCount : static_cast<unsigned>(R.Casters.size());
        FRDGBufferHandle Positions = R.GraphCasters;
        if (!Positions.IsValid())
        {
            constexpr std::array<FShaderFloat3,1> Empty{};
            Positions = N ? Upload(G,R.Casters,"VSM.Casters") : Upload(G,Empty,"VSM.EmptyCasters");
        }
        return G.AddPass("VSM.PhysicalPageRaster", Pipeline, FRaster::FParameters{Matrices, Positions, Targets},
            [S, N, Dim=Config.PoolPagesXY](FGraphicsPassContext& Cmd)
            {
                for (unsigned I=0; I<S->Physical.size(); ++I)
                {
                    const auto Slot = S->Physical[I];
                    const auto X = Slot % Dim * PageSize, Y = Slot / Dim * PageSize;
                    Cmd.SetViewport(float(X),float(Y),float(PageSize),float(PageSize));
                    Cmd.SetScissor(static_cast<int>(X),static_cast<int>(Y),PageSize,PageSize);
                    Cmd.Draw(3u+N,1,0,I);
                }
            }, ERDGPassFlags::NeverCull);
    }

public:
    ~FProvider() override { Shutdown(); }
    bool Initialize(const FRenderContext& Ctx, const FConfig& In, std::string& Error)
    {
        if (!Ctx.RHI || !Ctx.ShaderCompiler || !Ctx.Caps || !In.PoolPagesXY || In.PoolPagesXY>1024
            || In.PoolPagesXY*PageSize > Ctx.Caps->Raw.MaxTextureDimension2D
            || Ctx.Caps->Raw.MaxComputeWorkGroupSize[0]<64 || Ctx.Caps->Raw.MaxComputeWorkGroupInvocations<64)
        {
            Error = "VSM requires a nonempty, addressable page atlas and 64-lane compute";
            return false;
        }
        Config = In;
        Reset = Ctx.ShaderCompiler->Compile<FReset>(Error);
        if (!Reset) return false;
        MarkPages = Ctx.ShaderCompiler->Compile<FMarkPages>(Error);
        if (!MarkPages) return false;
        FloatDepth = Ctx.ShaderCompiler->Compile<TMarkDepth<false>>(Error);
        if (!FloatDepth) return false;
        BitsDepth = Ctx.ShaderCompiler->Compile<TMarkDepth<true>>(Error);
        if (!BitsDepth) return false;
        Raster = Ctx.ShaderCompiler->Compile<FRaster>(Error);
        if (!Raster) return false;
        const auto Size = In.PoolPagesXY*PageSize;
        Desc = {Size,Size,1,ERHIFormat::R32_UInt,T::ColorAttachment | T::Sampled | T::TransferSrc,"VSM.PhysicalPool"};
        Rhi = Ctx.RHI;
        Pool = Rhi->CreateTexture(Desc);
        if (!Pool.IsValid()) Error = "VSM could not allocate physical pool";
        return Pool.IsValid();
    }

    bool Record(const FRenderFrameContext& Ctx, const FRequest& R, FResult& Out) override
    {
        Out = {};
        if (!Pool.IsValid() || !Ctx.Caps || !Ctx.Builder || !OpenDeclaration.expired()
            || PendingGraph == Ctx.Builder.GetGraphId()) return false;
        const auto Limit = Ctx.Caps->Raw.MaxStorageBufferRange;
        if (R.GraphCasters.IsValid())
        {
            const auto Size = Ctx.Builder.GetBufferSize(R.GraphCasters);
            if (!R.Casters.empty() || !R.VertexCount || R.VertexCount%3 || R.VertexCount>UINT32_MAX/3
                || R.VertexCount*12ull>Size || Size>Limit) return false;
        }
        else
        {
            if (R.VertexCount || R.Casters.size()%3 || R.Casters.size()>UINT32_MAX/3 || R.Casters.size_bytes()>Limit)
                return false;
        }
        FSnapshot Snapshot;
        FResult Result;
        const auto MaxPages = Config.PoolPagesXY*Config.PoolPagesXY;
        if (!BuildProjections(R,Snapshot) || !MarkReceivers(R, Snapshot, Result.Stats, MaxPages)) return false;
        const auto Entries = Snapshot.Lights.size()*TableStride;
        if (Entries*4>Limit || (Entries+63)/64>Ctx.Caps->Raw.MaxComputeWorkGroupCount[0]
            || Snapshot.Pages.size()*sizeof(FShaderMatrix4)>Limit) return false;
        // Keep committed mappings intact if any allocation is refused by
        // the eviction policy. Only switch the plan after full declaration.
        const bool Load = Ready;
        FPageCache Next;
        if (Load) Next = Cache;
        else Next.Reset(Config);
        std::vector<FShaderMatrix4> Draws;
        if (!Next.Plan(Config,R,Snapshot,Draws,Result.Stats)) return false;
        if (!Draws.empty() && !std::ranges::all_of(R.Casters,[](const auto& P){ return Finite(P); })) return false;
        const auto Frozen = std::make_shared<const FSnapshot>(std::move(Snapshot));
        if (!Ctx.Builder.AllocObject<std::shared_ptr<const FSnapshot>>(Frozen)) return false;
        const auto* S = Frozen.get();
        Result.Pages = S->Pages;
        Result.LocalProjection = S->LocalIndices;
        Result.Shadows.Projections = S->Lights;
        Result.Shadows.PixelScale = R.PixelScale;
        if (R.Sun)
        {
            Result.Shadows.SunLevels = R.Sun->Levels;
            Result.Shadows.NearRadius = R.Sun->NearRadius;
        }
        if (!BuildTable(Ctx,*S,Result) || !RasterPages(Ctx,S,R,Draws,Load,Result)) return false;
        Cache = std::move(Next);
        OpenDeclaration = Frozen;
        PendingGraph = Ctx.Builder.GetGraphId();
        Ready = false;
        CanObserve = true;
        Out = Result;
        return true;
    }

    bool MarkDepth(const FRenderFrameContext& Ctx, const FResult& Input,
                   const FDepthInput& Depth, FFeedback& Output) override
    {
        Output = {};
        auto& G = Ctx.Builder;
        const auto& Data = Input.Shadows;
        const auto Projected = OpenDeclaration.lock();
        if (!Pool.IsValid() || !G || !Ctx.Caps || G.GetGraphId()!=PendingGraph || Depth.Dilation>1
            || !Projected || Data.Projections.data()!=Projected->Lights.data()
            || Data.Projections.size()!=Projected->Lights.size()
            || !Finite(Depth.ClipToWorld) || !Positive(Data.PixelScale) || Data.Projections.empty()
            || Data.Projections.size()>41 || Data.SunLevels>Data.Projections.size()) return false;
        const auto Src = G.GetTextureDesc(Depth.Depth);
        const auto& Caps = Ctx.Caps->Raw;
        const auto N = static_cast<unsigned>(Data.Projections.size());
        const auto Entries = TableStride*N;
        const auto Words = Entries*5;
        if (!Src || !Src->Width || !Src->Height || Src->SampleCount!=ERHISampleCount::Count1
            || (Src->Format!=ERHIFormat::D32_SFloat && Src->Format!=ERHIFormat::R32_SFloat
                && Src->Format!=ERHIFormat::R32_UInt)
            || (Src->Width+7ull)/8>Caps.MaxComputeWorkGroupCount[0]
            || (Src->Height+7ull)/8>Caps.MaxComputeWorkGroupCount[1]
            || Caps.MaxComputeWorkGroupSize[1]<8 || Words*4ull>Caps.MaxStorageBufferRange
            || G.GetBufferSize(Data.GraphPageTable)!=Entries*4ull) return false;
        const auto Projections = Upload(G,Data.Projections,"VSM.Projections");
        const auto Feedback = G.CreateTransientBuffer({Words*4ull,U::Storage|U::TransferSrc,
            ERHIMemoryUsage::GpuOnly,"VSM.Feedback"});
        const auto Threads = std::min(Words,std::min(Caps.MaxComputeWorkGroupCount[0],65535u)*64u);
        if (!G.AddPass("VSM.ClearFeedback",Ctx.Pipelines.GetOrCreateComputePipeline(Reset),
            FReset::FParameters{Feedback,Words},Dispatch2D({Threads,1}))) return false;
        const auto Dispatch = [&]<class S>(const TCompiledShader<S>& Shader)
        {
            return G.AddPass("VSM.MarkDepth",Ctx.Pipelines.GetOrCreateComputePipeline(Shader),
                typename S::FParameters{{Depth.Depth},Projections,Feedback,Depth.ClipToWorld,N,
                    Data.SunLevels,Depth.Dilation,Data.PixelScale},Dispatch2D({Src->Width,Src->Height}));
        };
        if (!(Src->Format == ERHIFormat::R32_UInt ? Dispatch(BitsDepth) : Dispatch(FloatDepth))) return false;
        Output = {Feedback,Entries};
        return true;
    }

    bool Observe(const FRDGExecution& Execution) noexcept override
    {
        if (!CanObserve || !Execution || Execution.GraphId != PendingGraph) return false;
        const auto Status = Execution.GetStatus();
        if (Status == ERDGSubmitStatus::Invalid) return false;
        // Execute has consumed this declaration and ordered it against later
        // atlas users. Pending work may advance without reusing its contents.
        OpenDeclaration.reset();
        Ready = Status == ERDGSubmitStatus::Accepted;
        CanObserve = Status == ERDGSubmitStatus::Pending;
        return Ready;
    }

    void Shutdown() noexcept override
    {
        if (Rhi && Pool.IsValid()) Rhi->DestroyTexture(Pool);
        OnDeviceFault();
    }

    void OnDeviceFault() noexcept override
    {
        Rhi = nullptr;
        Pool = {};
        OpenDeclaration.reset();
        Ready = CanObserve = false;
    }
};
} // namespace Detail

std::unique_ptr<IVirtualShadowMap> Create(const FRenderContext& Ctx, const FConfig& Config, std::string& Error)
{
    auto P = std::make_unique<Detail::FProvider>();
    if (!P->Initialize(Ctx,Config,Error)) return {};
    return P;
}
} // namespace Maho::VirtualShadow
