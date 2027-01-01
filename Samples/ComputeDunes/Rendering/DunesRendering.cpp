// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <ComputeDunes/Load.h>
#include <Runtime/EngineBase.h>
#include <GPUDriven/GeometryRenderFeature.h>
#include <MaterialResolveRenderFeature/MaterialResolveRenderFeature.h>
#include <RenderFramework/RenderFramework.h>
#include <TranslucencyRenderFeature/TranslucencyRenderFeature.h>
#include "Checks.h"

#include <chrono>
#include <filesystem>
#include <thread>

namespace DuneView
{
using namespace RenderPolicyMixins;
struct FPolicy : TComposeRenderPolicy<TEnableMaterial,TEnableShaderCompiler,TGPUDrivenArch,THeadlessSurface>
{
    static constexpr bool bRequireBindless=true, bRequireMultiDrawIndirect=true;
};
using FRenderer=TRenderFramework<FPolicy>;
using FGeometry=TGeometryRenderFeature<TGeometryTraits<Translucency::FAlphaTraits,true,false>>;
using FSelect=TVisibilityRenderFeature<TVisibilityTraits<false,false,false>>;
using FRaster=TMaterialResolveRenderFeature<FGeometry,FSelect>;
using FBlend=Translucency::TRenderFeature<Translucency::FAlphaTraits>;
static_assert(FRenderer::SupportsPipeline<FGeometry,FSelect,FRaster,FBlend>());

struct FSample final : FEngineBase
{
    std::filesystem::path Path;
    bool OnParseCommandLine(int Count,const char* const* Args) override
    {
        if (Count==1) return true;
        if (Count!=3 || std::string_view(Args[1])!="--initial") return false;
        const std::string_view Text(Args[2]);
        Path=std::filesystem::absolute(std::u8string(Text.begin(),Text.end()));
        return Path.filename()=="Dunes.masset";
    }
    int OnRun() override try
    {
        const auto Initial=Sand::Generate();
        auto Source=Initial;
        if (!Path.empty())
        {
            const auto Loaded=Sand::LoadInitial(Path);
            Require(bool(Loaded.Value),"Dune initial state missing, corrupt or incompatible");
            Source=*Loaded.Value;
            std::printf("dune_asset=%016llx\n",static_cast<unsigned long long>(Loaded.Version));
        }
        FViews Views;
        FGeometry Geometry(Views.Rows);
        FSelect Select;
        FRaster Raster;
        FBlend Blend;
        FProbe Probe(Views);
        FRenderer Renderer;
        FRenderFrameworkDesc Desc;
        Desc.InitialExtent={Width,Height};
        Desc.FramesInFlight=2;
        Desc.DebugName="ComputeDunes";
        if (!Renderer.Initialize(WorkerPool(),std::move(Desc))) throw std::runtime_error(std::string(Renderer.GetLastError()));
        auto Device=GetRHI();
        Require(Device && !Device->HasPresentationSurface(),"headless device required");
        if (!Renderer.AttachExternalFeature(&Views)) throw std::runtime_error("cascade attach "+Views.Error);
        Require(Renderer.AttachExternalFeature(&Select) && Renderer.AttachExternalFeature(&Raster)
            && Renderer.AttachExternalFeature(&Blend),"attach GPUDriven stages");
        if (!Renderer.AttachExternalFeature(&Geometry)) throw std::runtime_error(std::string(Geometry.GetAttachError()));
        if (!Renderer.AttachExternalFeature(&Probe)) throw std::runtime_error("probe attach "+Probe.Error);
        const auto End=std::chrono::steady_clock::now()+std::chrono::seconds(40);
        FMaterialCompileDiagnostic Diag;
        while (Geometry.GetProgramState(&Diag)==EMaterialPermutationState::Pending)
        {
            Require(std::chrono::steady_clock::now()<End,"shader timeout");
            Renderer.GetMaterial()->PumpAsyncCompilations();
            std::this_thread::yield();
        }
        Require(Geometry.IsReady(),Diag.Message+"\n"+Diag.RawCompilerLog);

        auto& Tasks=TaskSystem();
        unsigned Frames=0;
        const auto Draw=[&](const Sand::FField& Rest,const Sand::FField& Current,bool Resolve,
                            std::span<const Sand::FGrain> Grains={})
        {
            const FPatch Patch(Rest,Current,Grains);
            Views.Set(*Device,Patch,++Frames,Resolve);
            const auto Number=Tasks.Frame()+1;
            Require(Tasks.Advance(Number).Frame==Number,"frame clock");
            const auto Submitted=Renderer.RenderFrame(Tasks);
            if (!Submitted) throw std::runtime_error("record "+std::string(Renderer.GetLastError()));
            Require(Renderer.WaitForSubmissions() && Submitted.GetStatus()==ERDGSubmitStatus::Accepted
                && Submitted.GetSubmitResult().Presentation==ERHIPresentationResult::NotRequested,"GPU submission");
            Require(Device->WaitIdle(),"GPU synchronization");
            FFrame Frame;
            Require(Device->ReadbackBuffer(Probe.Host,std::as_writable_bytes(std::span(Frame.Words))),"readback");
            std::printf("frame=%u resolve=%d grains=%zu",Frames,int(Resolve),Grains.size());
            Check(Frame,Patch,Current,Camera);
            return Frame;
        };
        // Use the same first transport and print as the CPU server.
        const auto Wind=Sand::FirstStep();
        Sand::FField Damp,Pressed;
        Sand::FDust Haze;
        Require(Sand::Advance(Source,{0,1,{}},Damp) && Sand::Advance(Source,Wind,Pressed)
            && Haze.Advance(Pressed,Wind) && !Haze.Grains().empty(),"terrain and dust simulation");
        const auto Dry=Draw(Source,Source,false);
        const auto Wet=Draw(Source,Damp,false);
        const auto Print=Draw(Source,Pressed,true);
        const auto Plume=Draw(Source,Pressed,true,Haze.Grains());
        Compare(Dry,Wet,Print,Plume);
        if (!Path.empty())
        {
            Sand::FField Next;
            Sand::FDust DirectDust;
            Require(Sand::Advance(Initial,Wind,Next) && DirectDust.Advance(Next,Wind),"direct simulation");
            Require(Initial==Source && Next==Pressed && Draw(Initial,Initial,false).Words==Dry.Words
                && Draw(Initial,Next,true,DirectDust.Grains()).Words==Plume.Words,
                "baked and direct fields or GPU results differ");
            std::printf("baked_frames_equal=2\n");
        }
        // A separate multi-step walk. Leave the first-step comparisons
        // untouched. Old grains must move and expire as new ones appear.
        auto Trail=Source;
        Sand::FDust Gust;
        constexpr std::array<Sand::FPrint,6> Steps{{
            {12,14,.21f},{11,12,.22f},{12,10,.20f},{10,8,.23f},{11,6,.25f},{9,4,.26f}}};
        for (const auto& Step : Steps)
        {
            Sand::FField Next;
            const Sand::FForcing Stride{.82f,0.f,{Step}};
            Require(Sand::Advance(Trail,Stride,Next) && Gust.Advance(Next,Stride),"walk simulation");
            Trail=Next;
        }
        Require(Trail.Step==Steps.size() && !Gust.Grains().empty(),"missing simulated trail");
        const auto Walk=Draw(Source,Trail,true,Gust.Grains());
        for (const auto& Step : Steps)
        {
            const unsigned I=(Step.Y*Tile/Edge)*Tile+(Step.X*Tile/Edge);
            Require(Dry.TopZ(I)-Walk.TopZ(I)>.035f,"footprint missing from depth");
        }
        Dry.Save("Dunes-Dry.bmp");
        Wet.Save("Dunes-Wet.bmp");
        Print.Save("Dunes-Print.bmp");
        Plume.Save("Dunes-Dust.bmp");
        Walk.Save("Dunes-Trail.bmp");
        Require(!Device->GetCounters().ValidationErrors,"validation errors");
        Renderer.Shutdown();
        std::printf("PASS ComputeDunesRendering frames=%u csm=1 vsm=1 validation=0\n",Frames);
        return 0;
    }
    catch (const std::exception& Error)
    {
        std::fprintf(stderr,"ComputeDunesRendering failed: %s\n",Error.what());
        return 1;
    }
};
} // namespace DuneView

MAHO_IMPLEMENT_ENGINE(::DuneView::FSample)
