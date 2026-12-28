// Copyright (c) 2026 Maho Engine contributors.
#include "EditorCamera.h"
#include "IslandPipeline.h"
#include "PreviewWindow.h"

#include <Core/HAL/Paths.h>
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>

#include <iterator>

namespace Maho::GraphicsValidation
{
namespace
{
struct FPreviewPolicy : TRenderTraits<ERenderProfile::GPUDriven>
{
    static constexpr bool bUseWindowSurface = true;
    static constexpr bool bPreferDirectSwapchain = true;
    static constexpr bool bRequireBindless = true;
    static constexpr bool bRequireMultiDrawIndirect = true;
    static constexpr bool bUseGpuTimings = true;
};
using FPreviewRenderer = TRenderFramework<ERenderProfile::GPUDriven,FPreviewPolicy>;
using FPipeline = TIslandPipeline<Translucency::FWeightedOITTraits,true>;

struct FCloseRequested {};

void PresentIsland(FPreviewWindow& Window, const FOptions& Options, std::string_view Script,
                   const FWorkerPool& Pool, FTaskSystem& Tasks, bool Smoke)
{
    const auto Pump = [&]
    {
        FCameraInput Discard{};
        if (!Window.Poll(Discard)) throw FCloseRequested{};
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    };
    auto Surface=Window.AcquireSurface();
    const auto Timeout=FClock::now()+std::chrono::seconds(5);
    while (!Surface.GetState().CanPresent())
    {
        Require(FClock::now()<Timeout,"waiting for a drawable desktop surface");
        Pump();
    }
    // Save the logical size alongside the initial swapchain. Scene loading
    // pumps window events and may already have accepted a user resize.
    const auto Original=Window.Metrics();
    FDevice Device(Pool,std::move(Surface));
    FScene Scene(*Device.RHI);
    Window.SetTitle("Maho | Floating Island | Loading 3D scene...");
    Scene.Load(Options);
    Pump();
    Require(Scene.Cameras.size()>=10,"incomplete island camera list");
    const auto Swap=Device.RHI->GetSwapchainInfo();
    const auto InitialExtent=LogicalViewExtent(Swap.Extent,Swap.Transform);
    Require(InitialExtent.Width && InitialExtent.Height,"invalid island preview surface");
    FEditorCamera Camera;
    Camera.Spawn(Scene.Cameras.back(),Script,float(InitialExtent.Width)/float(InitialExtent.Height));
    FPipeline Pipeline(Scene,Options);
    TOutputRenderFeature<FPresentOutputTraits> Output;
    FPreviewRenderer Renderer;
    Pipeline.Initialize(Renderer,Output,Options,Pool,Pump);
    const auto Display=Renderer.GetCurrentExtent();
    Require(Display.Width && Display.Height,"invalid island display");
    Camera.SetAspect(float(Display.Width)/float(Display.Height));
    std::printf("Island preview %ux%u / %zu cameras / %u sections\n",Display.Width,Display.Height,
                Scene.Cameras.size(),Scene.Delivery.Rows);
    const auto Initial=Camera.View().Eye;
    auto Last=FClock::now(), Start=Last;
    unsigned Count=0, Sample=0, Total=0;
    float Time=0;
    unsigned AcquireMisses=0, Resizes=0;
    bool Refresh=false, ResizePending=false;
    auto Requested=Display;
    auto ResizeAfter=Last;
    unsigned ResizeMisses=0;
    bool Cut=true, Moved=false, Turned=false;
    FCameraInput Input{};
    while (Window.Poll(Input))
    {
        const auto Metrics=Window.Metrics();
        if (!Window.Drawable() || (!Smoke && Total && !Metrics.Focused))
        {
            // Leave time, motion and history untouched while minimized.
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
            Last=Start=FClock::now();
            Count=0;
            Cut=true;
            continue;
        }
        const FRHIExtent2D Extent{static_cast<unsigned>(Metrics.PixelWidth),static_cast<unsigned>(Metrics.PixelHeight)};
        if (Extent!=Requested)
        {
            // Coalesce live drag events before reallocating temporal and HZB history.
            Requested=Extent;
            ResizePending=true;
            ResizeMisses=0;
            ResizeAfter=FClock::now()+std::chrono::milliseconds(32);
        }
        if (ResizePending || Refresh)
        {
            if (FClock::now()<ResizeAfter)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
                continue;
            }
            // A failed NotifyResize must be replayed through the framework,
            // even if the user has dragged back to the original size.
            const bool Restored=ResizePending ? Renderer.NotifyResize(Extent)
                                              : Device.RHI->Resize(Extent.Width,Extent.Height);
            if (!Restored)
            {
                Require(Device.RHI->GetDeviceFault()==ERHIDeviceFault::None
                    && Device.RHI->HasPresentationSurface() && ++ResizeMisses<=5,"preview surface resize");
                ResizeAfter=FClock::now()+std::chrono::milliseconds(32);
                continue;
            }
            Camera.SetAspect(float(Extent.Width)/float(Extent.Height));
            if (ResizePending) ++Resizes;
            Refresh=ResizePending=false;
            ResizeMisses=0;
            Last=Start=FClock::now();
            Count=0;
            Cut=true;
        }
        const auto Now=FClock::now();
        const auto Delta=Smoke ? 1./60. : std::clamp(std::chrono::duration<double>(Now-Last).count(),0.,.1);
        Last=Now;
        auto Preset=Window.TakePreset();
        if (Smoke)
        {
            Input={};
            if (Total<16) Input.Forward=1;
            else if (Total<32) Input.MouseX=4;
            else if (Total==32) Input.Reset=true;
            else if (Total==40) Preset=0;
            else if (Total==56) Preset=9;
        }
        if (Preset>=0)
        {
            Camera.ResetLens(Preset==9 ? Scene.Cameras.back() : Scene.Cameras.at(Preset));
            Cut=true;
        }
        Cut |= Input.Reset;
        if (Cut) Sample=0;
        const auto Before=Camera.View().VP;
        const auto& View=Camera.Tick(Input,Delta);
        if (Smoke)
        {
            if (Total==15) Moved=View.Eye!=Initial;
            if (Total==25) Turned=View.VP!=Before;
            if (Total==32)
                for (unsigned I=0; I<3; ++I) Require(std::abs(View.Eye[I]-Initial[I])<.001f,"camera reset");
        }
        const auto N=Tasks.Frame()+1;
        Require(Tasks.Advance(N).Frame==N,"preview task advance");
        const float Next=Time+float(Delta);
        const FShot Shot{View,Cut,false,false,Temporal::Jitter(Sample),{},Next,Cut ? Next : Time};
        const auto Work=Renderer.RenderFrame(Tasks,{.UserFrameData=&Shot});
        if (!Work)
        {
            // Direct output acquires before scheduling. No graph was submitted,
            // so forget its history and allow a bounded re-acquire on the next
            // event pump. Never replay an issued or failed device submission.
            Pipeline.Source.DiscardPending();
            if (Device.RHI->GetDeviceFault()!=ERHIDeviceFault::None || !Device.RHI->HasPresentationSurface()
                || ++AcquireMisses>2)
                throw std::runtime_error("preview record "+std::string(Renderer.GetLastError()));
            std::fprintf(stderr,"Preview graph not scheduled (%s), checking surface\n",
                std::string(Renderer.GetLastError()).c_str());
            Refresh=Cut=true;
            continue;
        }
        AcquireMisses=0;
        Pipeline.Geometry.Observe(Work);
        Require(Renderer.WaitForSubmissions() && Work.GetStatus()==ERDGSubmitStatus::Accepted,"preview submission");
        Pipeline.Source.Accept(Work);
        Time=Next;
        const auto Status=Work.GetSubmitResult().Presentation;
        Cut=Status!=ERHIPresentationResult::Presented;
        if (Cut)
        {
            Refresh=Status==ERHIPresentationResult::ResizeNeeded || Status==ERHIPresentationResult::Suspended;
            Require(Refresh || Status==ERHIPresentationResult::TimedOut,"preview presentation failed");
            if (Refresh) std::this_thread::sleep_for(std::chrono::milliseconds(16));
            continue;
        }
        ++Sample;
        ++Count;
        ++Total;
        const double Interval=std::chrono::duration<double>(Now-Start).count();
        if (Interval>=.5 || Total==1)
        {
            char Caption[240]{};
            std::snprintf(Caption,sizeof Caption,
                "Maho | Floating Island | %s  %ux%u  %.0f fps  (%.1f, %.1f, %.1f) | WASD QE  RMB look  Shift  1-9 / 0  R  Esc",
                View.Name.c_str(),Extent.Width,Extent.Height,Total==1 ? 0. : Count/Interval,View.Eye[0],View.Eye[1],View.Eye[2]);
            Window.SetTitle(Caption);
            Count=0;
            Start=Now;
        }
        if (Smoke)
        {
            // Exercise the actual desktop event path and present several
            // frames per orientation before switching to the next one.
            if (Total==36) Window.SetSize(947,513);
            if (Total==48) Window.SetSize(513,747);
            if (Total==64) Window.SetSize(Original.Width,Original.Height);
            if (Total==44 || Total==55 || Total==72)
            {
                const auto Live=Device.RHI->GetSwapchainInfo();
                Require(Extent==LogicalViewExtent(Live.Extent,Live.Transform),"stale swapchain dimensions");
                const auto Axis=[&](unsigned I){ return std::hypot(View.VP[I],View.VP[I+4],View.VP[I+8]); };
                Require(std::abs(Axis(1)/Axis(0)-float(Extent.Width)/float(Extent.Height))<.001f,
                    "stretched camera projection");
                if (Total==44) Require(Extent.Width>Extent.Height && Resizes>=1,"wide resize");
                if (Total==55) Require(Extent.Width<Extent.Height && Resizes>=2,"portrait resize");
                if (Total==72) Require(Extent==Display && Resizes>=3,"restore preview size");
                std::printf("Presented resized island %ux%u\n",Extent.Width,Extent.Height);
            }
            if (Total>=72) break;
        }
    }
    Renderer.Shutdown();
    if (Smoke)
    {
        Require(Moved && Turned && Total>=72,"interactive camera smoke failed");
        std::printf("Lua preview passed: move, turn, reset, close-up, panorama, %u presentations\n",Total);
    }
}
} // namespace

class FIslandPreview final : public FEngineBase
{
    FOptions Options{};
    std::filesystem::path Script;
    bool Smoke=false, CameraTest=false;
    bool OnParseCommandLine(int Count, const char* const* Args) override
    {
        Options.ProgramMaterials=Options.SoftSun=true;
        Options.Temporal=Options.SingleQueue=Options.IsleSky=true;
        Options.AnimateMaterials=Options.IsleMaterials=Options.LayeredMaterials=true;
        Options.Width=FPreviewWindow::Width;
        Options.Height=FPreviewWindow::Height;
        const auto Path=[](std::string_view Utf8)
        {
            return std::filesystem::path(std::u8string(Utf8.begin(),Utf8.end()));
        };
        for (int I=1; I<Count; ++I)
        {
            const std::string_view Flag=Args[I];
            if (Flag=="--reference-sun") { Options.SoftSun=false; continue; }
            if (Flag=="--camera-test") { CameraTest=true; continue; }
            if (Flag=="--smoke") { Smoke=true; continue; }
            if (Flag=="--scene" && I+1<Count) Options.Scene=Path(Args[++I]);
            else if (Flag=="--script" && I+1<Count) Script=Path(Args[++I]);
            else return false;
        }
        return CameraTest || !Options.Scene.empty();
    }
    int OnRun() override try
    {
        if (Script.empty())
        {
            std::error_code Error;
            const auto Executable=HAL::GetExecutablePath(Error);
            Require(!Error && !Executable.empty(),"cannot locate island preview executable");
            Script=Executable.parent_path()/"Island"/"EditorCamera.lua";
        }
        std::ifstream File(Script,std::ios::binary);
        Require(bool(File),"cannot open EditorCamera.lua");
        const std::string Lua{std::istreambuf_iterator<char>(File),{}};
        Require(!Lua.empty() && !File.bad(),"cannot read EditorCamera.lua");
        if (CameraTest)
        {
            // No external assets or desktop required. Exercise the same VM,
            // component and transform extraction as the interactive camera.
            FCamera Lens{0,"home"};
            Lens.Eye={0,0,0};
            Lens.VP={1,0,0,0, 0,-1.5f,0,0, 0,0,.01f,-1, 0,0,.1f,0};
            FEditorCamera Camera;
            Camera.Spawn(Lens,Lua,1.5f);
            const auto Initial=Camera.View();
            Camera.SetAspect(1.0f);
            Require(Camera.View().Eye==Initial.Eye && Camera.View().VP!=Initial.VP,"camera viewport resize");
            Camera.SetAspect(1.5f);
            Require(Camera.View().VP==Initial.VP,"camera viewport restore");
            const auto Tick=[&](FCameraInput Input){return Camera.Tick(Input,1./60.);};
            const auto Reset=[&]{Require(Tick({.Reset=true}).Eye==Initial.Eye,"camera reset");};
            const auto Straight=Tick({.Forward=1});
            Require(Straight.Eye[2]<0,"forward direction");
            Reset();
            const auto Diagonal=Tick({.Forward=1,.Right=1});
            Require(Diagonal.Eye[0]>0 && std::abs(std::hypot(Diagonal.Eye[0],Diagonal.Eye[2])+Straight.Eye[2])<1e-5,
                "diagonal acceleration");
            Reset();
            Require(Tick({.Up=1}).Eye[1]>0,"camera elevation");
            Reset();
            Require(Tick({.Forward=1,.Fast=true}).Eye[2]<Straight.Eye[2],"speed boost");
            Reset();
            Require(Tick({.Forward=1,.Slow=true}).Eye[2]>Straight.Eye[2],"fine speed");
            Reset();
            Require(Tick({.MouseX=20,.MouseY=-8}).VP!=Initial.VP,"mouse look");
            Reset();
            Require(Tick({.Forward=1,.Wheel=1}).Eye[2]<Straight.Eye[2],"wheel speed");
            Lens.Eye={11,22,33};
            Camera.ResetLens(Lens);
            Require(Camera.View().Eye==Lens.Eye,"camera preset");
            try { static_cast<void>(Tick({.Forward=NAN})); }
            catch (const std::runtime_error&) { return 0; }
            throw std::runtime_error("camera accepted a non-finite input");
        }
        FPreviewWindow Window;
        Window.Open();
        try { PresentIsland(Window,Options,Lua,WorkerPool(),TaskSystem(),Smoke); }
        catch (const FCloseRequested&) { if (Smoke) return 1; }
        Require(Window.Close(),"preview surface was not released");
        return 0;
    }
    catch (const std::exception& Error)
    {
        std::fprintf(stderr,"Island preview: %s\n",Error.what());
        return 1;
    }
};
} // namespace Maho::GraphicsValidation

MAHO_IMPLEMENT_ENGINE(::Maho::GraphicsValidation::FIslandPreview)
