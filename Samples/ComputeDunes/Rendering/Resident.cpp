// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include "ResidentProbe.h"
#include <MaterialResolveRenderFeature/MaterialResolveRenderFeature.h>
#include <RenderFramework/RenderFramework.h>
#include <Runtime/EngineBase.h>
#include <TranslucencyRenderFeature/TranslucencyRenderFeature.h>
#include <map>

namespace DuneResident
{
using namespace RenderPolicyMixins;
struct FPolicy : TComposeRenderPolicy<TEnableMaterial,TEnableShaderCompiler,TGPUDrivenArch,THeadlessSurface>
{
    static constexpr bool bRequireBindless=true, bRequireMultiDrawIndirect=true;
    static constexpr bool bUseGpuTimings=true, bPreferAsyncCompute=false;
};
using FRenderer=TRenderFramework<FPolicy>;
using FGeometry=TGeometryRenderFeature<TGeometryTraits<Translucency::FAlphaTraits,true,false>>;
using FSelect=TVisibilityRenderFeature<TVisibilityTraits<false,false,false>>;
using FRaster=TMaterialResolveRenderFeature<FGeometry,FSelect>;
using FBlend=Translucency::TRenderFeature<Translucency::FAlphaTraits>;
static_assert(FRenderer::SupportsPipeline<FGeometry,FSelect,FRaster,FBlend>());

constexpr U Steps=256;
using FClock=std::chrono::steady_clock;
using FSize=unsigned long long;
inline double Us(FClock::time_point Start)
{
    return std::chrono::duration<double,std::micro>(FClock::now()-Start).count();
}

struct FSeries
{
    std::vector<double> Values;
    double Rank(U Percent) const
    {
        if (Values.empty()) return 0;
        auto V=Values;
        std::sort(V.begin(),V.end());
        return V[(Percent*V.size()+99)/100-1];
    }
};

struct FStats
{
    FSeries Local,Storm,Graphics,Save,Restore,Single,Paired,SingleGPU,PairedGPU;
    U Cancels{},Sampled{},HotFrames{},Sparse{},MaxSpans{};
    U RejectedCheckpoints{},Removed{},Joined{};
    FSize LocalBytes{},StormBytes{},ColdBytes{},Generated{},ScenePeak{},TransientPeak{},Buffers{},Textures{},Heaps{};
    std::uint64_t LastGraph{},SceneTraffic{},InternalCopies{},MaxUpload{},LastBuffers{};
    std::size_t PendingPeak{},RetainedPeak{};
    U RetainedFrames{},RetainedRun{},LongestRun{};
    struct FWindow
    {
        std::uint64_t MaxBuffers{},MaxHeaps{},MaxTextures{};
        std::uint64_t MinBuffers=UINT64_MAX,MinHeaps=UINT64_MAX,MinTextures=UINT64_MAX;
        void Observe(const FRHIResourceInspectStats& M)
        {
            MaxBuffers=std::max(MaxBuffers,M.LiveBufferBytes);
            MaxHeaps=std::max(MaxHeaps,M.LiveAliasingHeapBytes);
            MaxTextures=std::max(MaxTextures,M.LiveTextureEstBytes);
            MinBuffers=std::min(MinBuffers,M.LiveBufferBytes);
            MinHeaps=std::min(MinHeaps,M.LiveAliasingHeapBytes);
            MinTextures=std::min(MinTextures,M.LiveTextureEstBytes);
        }
    } Original,Repeat;
    struct FTiming { U Passes; bool Dual; };
    std::map<std::uint64_t,FTiming> Timed;
    double FirstUs{},ReloadUs{};

    void Record(FRenderer& Renderer,IRHI& Device,const FViews& Views,const FProbe& Probe,
                const FRDGExecution& Result,U Step,U Sequence,double Elapsed)
    {
        const auto Stats=Renderer.GetRDG()->GetLastCompileStats();
        const FSize Upload=Views.Edits.Changed.size()*sizeof(Sand::FCell);
        const auto& Cost=Probe.Uploads;
        Require(Cost.GeneratedBytes>0 && Stats.ExecutedPassCount>1,"unmaterialized geometry");
        MaxSpans=std::max(MaxSpans,static_cast<U>(Views.Edits.Ranges.size()));
        Generated+=Cost.GeneratedBytes;
        SceneTraffic+=Cost.ResidentUploadBytes;
        InternalCopies+=Cost.DeviceCopyBytes;
        MaxUpload=std::max<std::uint64_t>(MaxUpload,Upload+Cost.ResidentUploadBytes);
        (Views.Dual ? Paired : Single).Values.push_back(Elapsed);
        ScenePeak=std::max<FSize>(ScenePeak,Cost.DeviceResidentBytes);
        TransientPeak=std::max<FSize>(TransientPeak,Stats.UnaliasedTransientBytes);
        if (Step==1 || Step==129)
        {
            Require(Upload==GridDesc.SizeBytes,"incomplete initial upload");
            ColdBytes+=Upload;
            if (Sequence==1) FirstUs=Elapsed;
            if (Sequence==129) ReloadUs=Elapsed;
        }
        else if (Step<=128)
        {
            Require(Upload<=9*sizeof(Sand::FCell),"non-local footprint upload");
            if (Upload) ++Sparse;
            LocalBytes+=Upload;
            Local.Values.push_back(Elapsed);
        }
        else
        {
            StormBytes+=Upload;
            Storm.Values.push_back(Elapsed);
        }
        if (Sequence>4)
        {
            Require(!Cost.ResidentUploadBytes && !Cost.ResidentBuffersCreated &&
                    !Cost.EncodedVertices && !Cost.VertexUploadBytes,"static packet rebuilt");
            ++HotFrames;
        }
        FRHIResourceInspectStats Memory;
        Device.GetResourceInspectStats(Memory);
        // The RHI folds not-yet-complete and pinned retirements into this
        // counter at each collection. It is expected to fluctuate in flight.
        Require(Device.GetDeviceFault()==ERHIDeviceFault::None,"device fault");
        PendingPeak=std::max(PendingPeak,Memory.DeferredDestroyPending);
        RetainedPeak=std::max(RetainedPeak,Memory.DeferredDestroyQuarantine);
        if (Memory.DeferredDestroyQuarantine)
        {
            ++RetainedFrames;
            LongestRun=std::max(LongestRun,++RetainedRun);
        }
        else RetainedRun=0;
        (Sequence<=Steps*2 ? Original : Repeat).Observe(Memory);
        Buffers=std::max<FSize>(Buffers,Memory.LiveBufferBytes);
        LastBuffers=Memory.LiveBufferBytes;
        Textures=std::max<FSize>(Textures,Memory.LiveTextureEstBytes);
        Heaps=std::max<FSize>(Heaps,Memory.LiveAliasingHeapBytes);

        Timed[Result.GraphId]={Stats.TimedPassCount,Views.Dual};
        if (Timed.size()>32) Timed.erase(Timed.begin());
        const auto& Times=Renderer.GetLastGpuTimings();
        if (Times.empty() || Times.front().GraphId<=LastGraph) return;
        LastGraph=Times.front().GraphId;
        const auto Found=Timed.find(LastGraph);
        if (Found==Timed.end() || Found->second.Passes!=Times.size()) return;
        double Sum=0;
        bool Packed=false,Observed=false;
        for (const auto& Pass:Times)
        {
            Require(Pass.GraphId==LastGraph,"mixed GPU timestamps");
            Sum+=Pass.DurationMs*1000;
            Packed |= Pass.PassName=="Dunes.Pack";
            Observed |= Pass.PassName==(Found->second.Dual ? "Dunes.Observe" : "Dunes.ObserveSolo");
        }
        Require(Packed && Observed,"missing device producer");
        Graphics.Values.push_back(Sum);
        (Found->second.Dual ? PairedGPU : SingleGPU).Values.push_back(Sum);
    }

    void Report(const FProbe& Probe,FSize Retired,std::size_t Checkpoint,U Cycles) const
    {
        const bool Stress=Cycles>1;
        // Repeating both recipes must not permanently shift even the lowest
        // live footprint above the first pair's entire operating range.
        if (Stress) Require(Repeat.MinBuffers<=Original.MaxBuffers && Repeat.MinHeaps<=Original.MaxHeaps &&
                           Repeat.MinTextures<=Original.MaxTextures,"sustained resident growth");
        Require(Sparse==127*Cycles && HotFrames==Steps*Cycles-4 && MaxSpans<=32 && Cancels==4*Cycles &&
                Probe.Completed==Sampled && Sampled==(Stress?164u:37u) && Probe.Repeated==(Stress?82u:0u) &&
                Probe.SingleSamples==(Stress?40u:0u) && Probe.ComparedRecipes==U(Stress) &&
                RejectedCheckpoints==Cycles-1 && Removed==(Stress?8u:0u) && Joined==Removed &&
                Single.Values.size()==(Stress?256u:0u) && Paired.Values.size()+Single.Values.size()==Steps*Cycles &&
                Probe.Pending.empty() && Probe.PeakOutstanding<=FProbe::Slots,"unverified field samples");
        std::printf("ComputeDunesResident steps=%u max_views=2 hot=%u cancelled=%u samples=%u tested_points=%u "
            "peak_tickets=%u max_height_error_m=%.8g checkpoint=%zu\n",
            Steps*Cycles,HotFrames,Cancels,Sampled,(Sampled*2-Probe.SingleSamples)*PixelCount,
            Probe.PeakOutstanding,Probe.Worst,Checkpoint);
        std::printf("solo=%zu paired=%zu solo_samples=%u paired_samples=%u departures=%u joins=%u "
            "recipes=%u old_checkpoint_rejected=%u\n",Single.Values.size(),Paired.Values.size(),
            Probe.SingleSamples,Sampled-Probe.SingleSamples,Removed,Joined,1+U(Stress),RejectedCheckpoints);
        const auto ReportViews=[](const char* Name,const FSeries& Host,const FSeries& GPU)
        {
            if (Host.Values.empty()) return;
            std::printf("views=%s submit_p50_us=%.1f submit_p95_us=%.1f submit_p99_us=%.1f "
                "gpu_intervals=%zu pass_sum_p50_us=%.1f pass_sum_p95_us=%.1f pass_sum_p99_us=%.1f\n",
                Name,Host.Rank(50),Host.Rank(95),Host.Rank(99),GPU.Values.size(),GPU.Rank(50),GPU.Rank(95),GPU.Rank(99));
        };
        ReportViews("single",Single,SingleGPU);
        ReportViews("dual",Paired,PairedGPU);
        std::printf("grid_seed_bytes=%llu sparse_frames=%u sparse_bytes=%llu sparse_full_bytes=%llu "
            "storm_bytes=%llu max_regions=%u generated_vertex_bytes=%llu probe_read_bytes=%zu "
            "scene_peak=%llu peak_buffers=%llu peak_textures_est=%llu peak_heap=%llu retired_bytes=%llu\n",
            ColdBytes,Sparse,LocalBytes,FSize(127*Cycles*GridDesc.SizeBytes),StormBytes,MaxSpans,Generated,
            sizeof(FWords)*Sampled,ScenePeak,Buffers,Textures,Heaps,Retired);
        std::printf("cycles=%u exact_replays=%u scene_upload=%llu scene_copy=%llu peak_upload=%llu "
            "end_buffers=%llu blocking_uploads=0 blocking_readbacks=0 save_p50_us=%.1f restore_p50_us=%.1f\n",
            Cycles,Probe.Repeated,FSize(SceneTraffic),FSize(InternalCopies),FSize(MaxUpload),FSize(LastBuffers),
            Save.Rank(50),Restore.Rank(50));
        std::printf("submit_us cold=%.1f reload=%.1f local_p50=%.1f local_p95=%.1f local_p99=%.1f "
            "storm_p50=%.1f storm_p95=%.1f storm_p99=%.1f gpu_intervals=%zu "
            "gpu_pass_sum_p50_us=%.1f gpu_pass_sum_p95_us=%.1f gpu_pass_sum_p99_us=%.1f\n",
            FirstUs,ReloadUs,Local.Rank(50),Local.Rank(95),Local.Rank(99),Storm.Rank(50),Storm.Rank(95),
            Storm.Rank(99),Graphics.Values.size(),Graphics.Rank(50),Graphics.Rank(95),Graphics.Rank(99));
    }
};

struct FTest final : FEngineBase
{
    U Cycles=1;
    bool OnParseCommandLine(int Count,const char* const* Args) override
    {
        if (Count==1) return true;
        if (Count!=2 || std::string_view(Args[1])!="--stress") return false;
        Cycles=4;
        return true;
    }

    int OnRun() override try
    {
        FViews Views;
        FGeometry Geometry(std::vector<FSurface>{MakeSurface()});
        FSelect Select;
        FRaster Raster;
        FBlend Blend;
        FProbe Probe;
        FRenderer Renderer;
        FRenderFrameworkDesc Desc;
        Desc.InitialExtent={Side,Side};
        Desc.FramesInFlight=2;
        Desc.DebugName="Dunes.Resident";
        if (!Renderer.Initialize(WorkerPool(),std::move(Desc))) throw std::runtime_error(std::string(Renderer.GetLastError()));
        auto Device=GetRHI();
        Require(Device && !Device->HasPresentationSurface(),"offscreen device required");
        Require(Renderer.AttachExternalFeature(&Views) && Renderer.AttachExternalFeature(&Select) &&
            Renderer.AttachExternalFeature(&Raster) && Renderer.AttachExternalFeature(&Blend),"scene stages");
        if (!Renderer.AttachExternalFeature(&Geometry)) throw std::runtime_error(std::string(Geometry.GetAttachError()));
        Require(Renderer.AttachExternalFeature(&Probe),"probe");
        FMaterialCompileDiagnostic Diagnostic;
        const auto Deadline=FClock::now()+std::chrono::seconds(35);
        while (Geometry.GetProgramState(&Diagnostic)==EMaterialPermutationState::Pending)
        {
            Require(FClock::now()<Deadline,"material deadline");
            Renderer.GetMaterial()->PumpAsyncCompilations();
            std::this_thread::yield();
        }
        Require(Geometry.IsReady(),Diagnostic.Message+"\n"+Diagnostic.RawCompilerLog);
        const auto* Scene=Views.Scene.get();
        auto& Tasks=TaskSystem();
        FStats Stats;
        Sand::FDuneRuntime World;
        Sand::FRecipe Recipe{};
        Probe.Stress=Cycles>1;
        const auto StartCounters=Device->GetCounters();
        std::vector<std::byte> Saved;
        for (U Sequence=1;Sequence<=Steps*Cycles;++Sequence)
        {
            const U Step=(Sequence-1)%Steps+1;
            if (Step==1)
            {
                Recipe=(Sequence-1)/Steps%2 ? Sand::FRecipe{5,0} : Sand::FRecipe{};
                Require(World.Reset(Recipe),"world start");
                if (Sequence>1)
                {
                    const auto Fresh=World.Current();
                    Require(!World.Restore(Recipe,Saved) && World.Current()==Fresh,
                            "old recipe checkpoint admitted");
                    ++Stats.RejectedCheckpoints;
                }
            }
            // Reading a ready ticket is optional diagnostic work. Never wait
            // for a particular sample to admit a new frame.
            if (Step%4==0) Probe.Poll();
            const auto Input=Sand::WalkStep(Step);
            const bool Seed=Step==1 || Step==129;
            bool Reject=Step==1 || Step==64 || Step==129 || Step==223;
            const bool Dual=!Probe.Stress || !((Step>32 && Step<=64) || (Step>160 && Step<=192));
            const bool Changed=Views.Dual!=Dual;
            if (Changed)
            {
                Views.Dual=Dual;
                if (Dual) ++Stats.Joined;
                else ++Stats.Removed;
            }
            const bool Sample=Changed || Step<=2 || Step%8==0 || Step==129 || Step==223 || Step==255;
            if (Step==129)
            {
                const auto Previous=World.Current();
                const auto Encode=FClock::now();
                Require(World.Save(Saved),"checkpoint encoding");
                Stats.Save.Values.push_back(Us(Encode));
                const auto Decode=FClock::now();
                Require(World.Restore(Recipe,Saved),"checkpoint reload");
                Stats.Restore.Values.push_back(Us(Decode));
                Require(*Previous==*World.Current() && Previous!=World.Current(),"reconstructed world");
            }
            FSnapshot Failed;
            for (;;)
            {
                const auto Start=FClock::now();
                const auto Old=World.Current();
                const auto Next=World.Prepare(Step,Input);
                Require(Next && Next->Step==Step && (!Failed || (*Failed==*Next && !World.Confirm(Failed))),
                        "candidate retry");
                Views.Edits.Prepare(*Old,*Next,Seed);
                Views.Rotate=Step%3!=0;
                Probe.Begin(Sample,Reject,Dual);
                const auto Clock=Tasks.Frame()+1;
                Require(Tasks.Advance(Clock).Frame==Clock,"frame clock");
                const auto Before=Device->GetCounters();
                const auto Result=Renderer.RenderFrame(Tasks);
                if (Reject)
                {
                    Require(!Result && Views.Update.Ticket.GetStatus()==ERDGSubmitStatus::Invalid &&
                            World.Cancel(Next) && World.Current()==Old,"cancel graph and simulation");
                    Probe.Reject();
                    Failed=Next;
                    ++Stats.Cancels;
                    Reject=false;
                    continue;
                }
                if (!Result) throw std::runtime_error("render "+std::string(Renderer.GetLastError()));
                Require(Views.Update.Ticket==Result && Scene==Views.Scene.get(),"recording identity");
                Probe.Commit(Result,Next,Views.Rotate,Recipe);
                // CPU submission result is the only authority to publish this simulation step.
                Tasks.Wait(Result.Task);
                Require(Result.GetStatus()==ERDGSubmitStatus::Accepted &&
                        Result.GetSubmitResult().Presentation==ERHIPresentationResult::NotRequested &&
                        World.Confirm(Next) && World.Current()==Next,"submit and publish");
                const double Elapsed=Us(Start);
                const auto After=Device->GetCounters();
                Require(Before.Readbacks==After.Readbacks && Before.BlockingUploads==After.BlockingUploads,
                        "synchronous frame transfer");
                Stats.Record(Renderer,*Device,Views,Probe,Result,Step,Sequence,Elapsed);
                if (Sample) ++Stats.Sampled;
                break;
            }
        }
        Require(Renderer.WaitForSubmissions(),"join submissions");
        Probe.Drain();
        const auto EndCounters=Device->GetCounters();
        Require(StartCounters.Readbacks==EndCounters.Readbacks &&
                StartCounters.BlockingUploads==EndCounters.BlockingUploads,"blocking transport in sample loop");
        FRHIResourceInspectStats Before,After;
        Device->GetResourceInspectStats(Before);
        Require(Renderer.DetachExternalFeature(&Probe) && Renderer.DetachExternalFeature(&Geometry) &&
                Geometry.WasReleased() && Renderer.DetachExternalFeature(&Views),"retire resident resources");
        // Detach drains *before* OnDetach. Flush the final handler's releases
        // once at teardown, after every frame and all optional samples.
        Require(Device->WaitIdle(),"final release barrier");
        Device->GetResourceInspectStats(After);
        constexpr auto Owned=GridDesc.SizeBytes+OutputDesc.SizeBytes+FProbe::Slots*DownloadDesc.SizeBytes;
        std::printf("pending_peak=%zu retained_peak=%zu retained_frames=%u longest_retained=%u "
            "pending_end=%zu retained_end=%zu destroyed_buffers=%llu first_pair_peak=%llu/%llu/%llu\n",
            Stats.PendingPeak,Stats.RetainedPeak,Stats.RetainedFrames,Stats.LongestRun,
            After.DeferredDestroyPending,After.DeferredDestroyQuarantine,FSize(After.BufferDestroys-Before.BufferDestroys),
            FSize(Stats.Original.MaxBuffers),FSize(Stats.Original.MaxHeaps),FSize(Stats.Original.MaxTextures));
        if (Cycles>1) std::printf("repeat_min=%llu/%llu/%llu repeat_peak=%llu/%llu/%llu\n",
            FSize(Stats.Repeat.MinBuffers),FSize(Stats.Repeat.MinHeaps),FSize(Stats.Repeat.MinTextures),
            FSize(Stats.Repeat.MaxBuffers),FSize(Stats.Repeat.MaxHeaps),FSize(Stats.Repeat.MaxTextures));
        Require(!After.DeferredDestroyPending && !After.DeferredDestroyQuarantine &&
                After.BufferDestroys>=Before.BufferDestroys+FProbe::Slots+2 &&
                Before.LiveBufferBytes>=After.LiveBufferBytes+Owned &&
                !Views.Resident.IsValid() && !Probe.Output.IsValid(),"release resident buffers");
        Require(!Device->GetCounters().ValidationErrors && !Device->GetCounters().ValidationWarnings,
                "validation diagnostics");
        Stats.Report(Probe,Before.LiveBufferBytes-After.LiveBufferBytes,Saved.size(),Cycles);
        Renderer.Shutdown();
        return 0;
    }
    catch (const std::exception& E)
    {
        std::fprintf(stderr,"ComputeDunesResident failed: %s\n",E.what());
        return 1;
    }
};
} // namespace DuneResident

MAHO_IMPLEMENT_ENGINE(::DuneResident::FTest)
