// Copyright (c) 2026 Maho Engine contributors.
#include "Example.h"
#include <EntryPoint.h>
#include <OutputRenderFeature/OutputRenderFeature.h>
#include <RenderFramework/RenderFramework.h>
#include <Runtime/EngineBase.h>
#include <SpriteRenderFeature/SpriteRenderFeature.h>
#include "../RenderTestPolicies.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>

namespace
{
using namespace Maho;
using Example::Check;
using FCanvas=Sprite::TSpriteRenderFeature<Sprite::TCanvasTraits<FDisplayColor>>;
using FOutput=TOutputRenderFeature<FOutputTraits>;
struct FPolicy : RenderTests::FOfflineCanvas
{
    static constexpr bool bHasInlineFrameHooks=true;
    static void OnBeforeRecordInline(const FRenderFrameContext& Context)
    {
        if (Context.UserFrameData)
            Context.Blackboard->Emplace<FCanvas::FInput>(*static_cast<const FCanvas::FInput*>(Context.UserFrameData));
    }
};
using FRenderer=TRenderFramework<FPolicy>;
constexpr FRHIExtent2D Extent{32,24};

FMaterialInstanceHandle Color(FRenderer& Renderer,Sprite::FBatchBackend& Batch,bool Splash)
{
    const auto Handle=Batch.CreateInstance({Splash?0.f:1.f,Splash?1.f:0.f,0,1});
    Check(Handle.IsValid(),"sprite color");
    auto& Materials=*Renderer.GetMaterial();
    const auto Timeout=std::chrono::steady_clock::now()+std::chrono::seconds(20);
    for (;;)
    {
        FMaterialCompileDiagnostic Error;
        const auto Status=Materials.GetPermutationState(Handle,Sprite::FactoryName,Sprite::PassName,&Error);
        if (Status==EMaterialPermutationState::Ready) return Handle;
        if (Status==EMaterialPermutationState::Failed) throw std::runtime_error(Error.Message);
        Check(Status==EMaterialPermutationState::Pending && std::chrono::steady_clock::now()<Timeout,
              "sprite program timeout");
        Materials.PumpAsyncCompilations();
        std::this_thread::yield();
    }
}

// Independent screen oracle. At tick 3 both splash children are born. On
// tick 4 the first jet expires and the children move one cell diagonally.
void Verify(std::span<const std::byte> Pixels,std::uint64_t Step,int CameraX)
{
    Check(Pixels.size()==Extent.Width*Extent.Height*4,"pixel count");
    for (int Y=0; Y<24; ++Y)
    for (int X=0; X<32; ++X)
    {
        const auto Spot=[&](int SX,int SY)
        {
            const int DX=SX-CameraX;
            return DX>=0 && X>=DX && X<DX+2 && Y>=SY && Y<SY+2;
        };
        const bool Red=(Step==3 && (Spot(6,10) || Spot(5,12) || Spot(9,12))) ||
                       (Step==4 && (Spot(6,12) || Spot(10,12)));
        const bool Green=(Step==3 && (Spot(13,2) || Spot(17,2))) ||
                         (Step==4 && (Spot(14,3) || Spot(18,3)));
        const std::array<int,4> Expected{Red?255:0,Green?255:0,0,255};
        for (std::size_t C=0; C<4; ++C)
        {
            const int Value=std::to_integer<int>(Pixels[(std::size_t(Y)*32+X)*4+C]);
            if (std::abs(Value-Expected[C])<=1) continue;
            std::fprintf(stderr,"step=%u view=%d pixel=%d,%d channel=%zu got=%d wanted=%d\n",
                         unsigned(Step),CameraX,X,Y,C,Value,Expected[C]);
            throw std::runtime_error("projected emitter pixel");
        }
    }
}

class FEmitterDevice final : public FEngineBase
{
    int OnRun() override try
    {
        FCanvas Canvas;
        FOutput Output;
        FRenderer Renderer;
        Check(Renderer.AssemblePipeline(Canvas,Output),"canvas assembly");
        Check(Renderer.Initialize(WorkerPool(),{.InitialExtent=Extent}),"canvas initialization");
        auto& Batch=Canvas.GetBackend();
        constexpr std::array<std::uint8_t,4> White{255,255,255,255};
        Check(Batch.AddAtlas({1,1},std::as_bytes(std::span(White)))==0u,"atlas upload");
        const auto Jet=Color(Renderer,Batch,false), Splash=Color(Renderer,Batch,true);
        Example::FState State;
        auto& Tasks=TaskSystem();
        for (const auto& Tick:Example::Script)
        {
            Check(Example::Advance(State,State.Ticket(Tick.Step),Tick,State),"advance");
            if (Tick.Step!=3 && Tick.Step!=4 && Tick.Step!=6) continue;
            for (int CameraX:{0,8})
            {
                Example::FDraws Draws(Example::Schedule.Capacity);
                Check(Example::Project(State,CameraX,Draws),"projection");
                std::vector<Sprite::FSprite> Sprites;
                for (std::size_t I=0; I<Draws.Size(); ++I)
                {
                    const auto [X,Y,Kind]=Draws.Read(I);
                    Sprites.push_back({Kind==Example::EKind::Splash ? Splash:Jet,{float(X),float(Y),2,2}});
                }
                Tasks.Advance(Tasks.Frame()+1);
                const FCanvas::FInput Request{Sprites,{0,0,0,1}};
                const auto Frame=Renderer.RenderFrame(Tasks,{.UserFrameData=&Request});
                Check(bool(Frame),"record draw");
                Tasks.Wait(Frame.Task);
                Check(Frame.GetStatus()==ERDGSubmitStatus::Accepted,"canvas submission");
                std::uint32_t W{},H{};
                std::vector<std::byte> Pixels;
                Check(Renderer.GetRDG()->ReadbackRenderTarget("Output.Color",Frame.Slot,W,H,Pixels) &&
                      W==Extent.Width && H==Extent.Height && Batch.GetStats().Visible==Sprites.size(),"readback");
                Verify(Pixels,Tick.Step,CameraX);
            }
        }
        Check(!Renderer.GetRHI()->GetCounters().ValidationErrors,"validation");
        Renderer.Shutdown();
        Check(Batch.WasCleanupSuccessful(),"canvas cleanup");
        std::puts("Graphics.ComputeEmitter views=2 frames=6 rgba_pixels=4608 validation=0");
        return 0;
    }
    catch (const std::exception& Error)
    {
        std::fprintf(stderr,"Graphics.ComputeEmitter failed: %s\n",Error.what());
        return 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FEmitterDevice)
