// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief ClassicRTS Game Template Entrypoint (`Samples/ClassicRTS`).
///
/// Wires together Maho's symmetric, stage-free frameworks and plugins in a real interactive
/// windowed (and `--headless-frames N` automated verification) application:
///   - `TGameplayFramework<ESpaceDimType::Space2_5D, ERTSGameType::ClassicRTS>`
///       + `FRTSWorldStateFeature`, `FRTSCommandFeature`, `FRTSMovementFeature`,
///         `FRTSCombatFogFeature`, `FRTSRenderExtractFeature`
///   - `TRenderFramework<ERTSRenderProfile::IsometricRTS>`
///       + `FRTSIsometricSceneFeature`, `UIRenderFeature` (engine plugin), `FRTSPresentFeature`
///   - `Window`, `Input`, `UI`, `Audio`
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>

#include <Audio/IAudio.h>
#include <Input/IInput.h>
#include <Log/ILog.h>
#include <UI/IUI.h>
#include <UIRenderFeature/IUIRenderFeature.h>
#include <Window/IWindow.h>

#include "RTSGameplayFeatures.h"
#include "RTSHudAndAudio.h"
#include "RTSRenderFeatures.h"
#include "RTSTypes.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace
{

using namespace Maho;
using namespace ClassicRTS;

enum class EActionId : std::uint64_t
{
    PanLeft    = 1,
    PanRight   = 2,
    PanUp      = 3,
    PanDown    = 4,
    BuildPower = 5,
    BuildGI    = 6,
    BuildTank  = 7,
    BuildHarv  = 8,
    Quit       = 9,
};

[[nodiscard]] bool PumpWindowUntil(IWindow& Win, const auto& Predicate, int MaxIter = 400)
{
    std::vector<HAL::FWindowEvent> Events;
    std::error_code Ec;
    for (int I = 0; I < MaxIter; ++I)
    {
        Events.clear();
        (void)Win.PollEvents(Events, Ec);
        if (Predicate()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return Predicate();
}

void RegisterRtsInputBindings(IInputService& Input)
{
    auto Reg = [&](EActionId Id, const char* Name)
    {
        FInputActionDesc Desc{};
        Desc.ActionId  = static_cast<std::uint64_t>(Id);
        Desc.Name      = Name;
        Desc.ValueType = EInputValueType::Digital;
        (void)Input.RegisterAction(Desc);
    };

    Reg(EActionId::PanLeft,    "PanLeft");
    Reg(EActionId::PanRight,   "PanRight");
    Reg(EActionId::PanUp,      "PanUp");
    Reg(EActionId::PanDown,    "PanDown");
    Reg(EActionId::BuildPower, "BuildPower");
    Reg(EActionId::BuildGI,    "BuildGI");
    Reg(EActionId::BuildTank,  "BuildTank");
    Reg(EActionId::BuildHarv,  "BuildHarv");
    Reg(EActionId::Quit,       "Quit");

    FInputMappingContextDesc Ctx{};
    Ctx.ContextId = 1u;
    Ctx.Name      = "ClassicRTS";
    Ctx.Priority  = 10;

    auto MapKey = [&](EActionId Id, HAL::EKey Key, EInputTriggerType Trig)
    {
        FInputKeyMappingDesc M{};
        M.ActionId = static_cast<std::uint64_t>(Id);
        M.KeyCode  = static_cast<std::int32_t>(Key);
        FInputTriggerDesc T{};
        T.TriggerType = Trig;
        M.Triggers.push_back(T);
        Ctx.Mappings.push_back(std::move(M));
    };

    MapKey(EActionId::PanLeft,    HAL::EKey::A,      EInputTriggerType::Down);
    MapKey(EActionId::PanLeft,    HAL::EKey::Left,   EInputTriggerType::Down);
    MapKey(EActionId::PanRight,   HAL::EKey::D,      EInputTriggerType::Down);
    MapKey(EActionId::PanRight,   HAL::EKey::Right,  EInputTriggerType::Down);
    MapKey(EActionId::PanUp,      HAL::EKey::W,      EInputTriggerType::Down);
    MapKey(EActionId::PanUp,      HAL::EKey::Up,     EInputTriggerType::Down);
    MapKey(EActionId::PanDown,    HAL::EKey::S,      EInputTriggerType::Down);
    MapKey(EActionId::PanDown,    HAL::EKey::Down,   EInputTriggerType::Down);
    MapKey(EActionId::BuildPower, HAL::EKey::Digit1, EInputTriggerType::Pressed);
    MapKey(EActionId::BuildGI,    HAL::EKey::Digit2, EInputTriggerType::Pressed);
    MapKey(EActionId::BuildTank,  HAL::EKey::Digit3, EInputTriggerType::Pressed);
    MapKey(EActionId::BuildHarv,  HAL::EKey::Digit4, EInputTriggerType::Pressed);
    MapKey(EActionId::Quit,       HAL::EKey::Escape, EInputTriggerType::Pressed);

    (void)Input.AddMappingContext(Ctx);
}

class FClassicRTSApp final : public Maho::FEngineBase
{
protected:
    bool OnParseCommandLine(int argc, const char* const* argv) override
    {
        for (int I = 1; I < argc; ++I)
        {
            const std::string_view Arg(argv[I]);
            if (Arg == "--headless")
            {
                bHeadless = true;
                if (MaxFrames == 0u) { MaxFrames = 12u; }
            }
            else if (Arg == "--headless-frames" && (I + 1) < argc)
            {
                bHeadless = true;
                MaxFrames = static_cast<std::uint64_t>(std::max(1, std::atoi(argv[++I])));
            }
            else if (Arg == "--max-frames" && (I + 1) < argc)
            {
                MaxFrames = static_cast<std::uint64_t>(std::max(1, std::atoi(argv[++I])));
            }
        }
        return true;
    }

    int OnRun() override
    {
        auto WindowSvc   = GetWindow();
        auto InputSvc    = GetInputService();
        auto UiSvc       = GetUIService();
        auto UiRenderSvc = GetUIRenderFeatureProvider();
        auto AudioSvc    = GetAudioService();

        if (!InputSvc || !UiSvc || !UiRenderSvc || !AudioSvc)
        {
            std::fprintf(stderr, "ClassicRTS: required plugin services missing\n");
            return 1;
        }
        if (!bHeadless && !WindowSvc)
        {
            std::fprintf(stderr, "ClassicRTS: Window service missing in windowed mode\n");
            return 2;
        }

        RegisterRtsInputBindings(*InputSvc);

        // 1. Optional native window & presentation surface acquisition.
        HAL::FWindowId      WinId = 0u;
        HAL::FWindowSurface Surface{};
        std::uint32_t       ViewportW = 1280u;
        std::uint32_t       ViewportH = 720u;

        if (!bHeadless)
        {
            std::error_code Ec;
            FWindowDesc WinDesc{};
            WinDesc.Title      = "Maho ClassicRTS Template (LMB Select | RMB Move | WASD Pan | 1-4 Build)";
            WinDesc.Width      = ViewportW;
            WinDesc.Height     = ViewportH;
            WinDesc.bVisible   = true;
            WinDesc.bResizable = true;
            WinDesc.bHeadless  = false;

            WinId = WindowSvc->CreateWindow(WinDesc, Ec);
            if (WinId == 0u || Ec)
            {
                std::fprintf(stderr, "ClassicRTS: failed to create window (falling back to headless)\n");
                bHeadless = true;
                if (MaxFrames == 0u) { MaxFrames = 10u; }
            }
            else if (!WindowSvc->AcquireSurface(WinId, Surface, Ec) || Ec || !Surface
                     || !PumpWindowUntil(*WindowSvc, [&]() { return Surface.GetState().CanPresent(); }))
            {
                std::fprintf(stderr, "ClassicRTS: failed to acquire presentation surface\n");
                return 3;
            }
            else
            {
                const auto Metrics = Surface.GetState().Metrics;
                if (Metrics.PixelWidth > 0 && Metrics.PixelHeight > 0)
                {
                    ViewportW = static_cast<std::uint32_t>(Metrics.PixelWidth);
                    ViewportH = static_cast<std::uint32_t>(Metrics.PixelHeight);
                }
            }
        }

        // 2. Audio initialization (real miniaudio speaker in windowed mode, deterministic null mixer in headless).
        FRTSAudioBank AudioBank;
        if (!AudioBank.Initialize(*AudioSvc, bHeadless))
        {
            std::fprintf(stderr, "ClassicRTS: Audio initialization failed\n");
            return 4;
        }

        // 3. GameplayFramework specialization: 2.5D + ECS + SpatialAccel + 30 Hz FixedStep
        //    + World-Scoped Lazy Submodules (Catalog, MapGrid, Fog, Economy, EventBus, CommandStream, AI).
        FRTSGameplayFramework Gameplay;
        ClassicRTS::Detail::RegisterDefaultSubmodules(Gameplay);
        Gameplay.AddFeature<FRTSWorldBootstrapFeature>();
        Gameplay.AddFeature<FRTSCommandIngestFeature>();
        Gameplay.AddFeature<FRTSLocomotionFeature>();
        Gameplay.AddFeature<FRTSCombatFeature>();
        Gameplay.AddFeature<FRTSLifecycleFlushFeature>();
        Gameplay.AddFeature<FRTSRenderExtractFeature>();

        FGameplayFrameworkDesc GpDesc{};
        GpDesc.WorldName = "ClassicRTS.Skirmish";
        if (!Gameplay.Initialize(GpDesc))
        {
            std::fprintf(stderr, "ClassicRTS: GameplayFramework initialization failed\n");
            AudioBank.Shutdown(*AudioSvc);
            return 5;
        }

        // 4. RenderFramework specialization: IsometricRTS + UIRenderFeature + Present.
        FRTSRenderFramework Renderer;
        auto* SceneFeature = Renderer.AddFeature<FRTSIsometricSceneFeature>();
        FUIRenderFeatureConfig UiCfg{};
        UiCfg.TargetBlackboardKey  = "SceneColor";
        UiCfg.RenderOrder          = 900;
        UiCfg.FontPixelSize        = 14.0f;
        UiCfg.bFallbackToSwapchain = false;
        UiRenderSvc->SetConfig(UiCfg);
        (void)Renderer.AttachExternalFeature(UiRenderSvc->GetRenderFeature());
        Renderer.AddFeature<FRTSPresentFeature>();

        FRenderFrameworkDesc RfDesc{};
        RfDesc.DebugName     = "ClassicRTS.IsometricRenderer";
        RfDesc.InitialExtent = { ViewportW, ViewportH };
        RfDesc.Surface       = std::move(Surface);
        if (!Renderer.Initialize(WorkerPool(), std::move(RfDesc)))
        {
            std::fprintf(stderr, "ClassicRTS: RenderFramework initialization failed: %s\n",
                std::string(Renderer.GetLastError()).c_str());
            Gameplay.Shutdown();
            AudioBank.Shutdown(*AudioSvc);
            return 6;
        }

        // 5. Declarative Sidebar HUD view.
        FRTSSidebarHUD Sidebar;
        if (!Sidebar.Initialize(*UiSvc, float(ViewportW), float(ViewportH)))
        {
            std::fprintf(stderr, "ClassicRTS: Sidebar HUD registration failed\n");
            Renderer.Shutdown();
            Gameplay.Shutdown();
            AudioBank.Shutdown(*AudioSvc);
            return 7;
        }

        // 6. Main Frame Loop (Window/Input -> GameplayFramework -> Sidebar UI -> RenderFramework).
        FRTSCameraState Camera{};
        Camera.CenterGridX = 9.5f;
        Camera.CenterGridY = 9.5f;
        Camera.Zoom        = 1.0f;
        Camera.ViewportW   = float(ViewportW);
        Camera.ViewportH   = float(ViewportH);

        FRTSRenderPacket RenderPacket{};
        std::vector<HAL::FWindowEvent> WinEvents;
        std::vector<FRawKeySample>     KeySamples;
        std::vector<bool>              KeyDown(512u, false);

        float PointerX        = 0.0f;
        float PointerY        = 0.0f;
        bool  bLeftDown       = false;
        bool  bLeftPressed    = false;
        bool  bLeftReleased   = false;
        bool  bRightPressed   = false;
        bool  bDraggingBox    = false;
        float DragStartX      = 0.0f;
        float DragStartY      = 0.0f;

        bool bRunning = true;
        std::uint64_t FrameIndex = 0u;
        auto PrevClock = std::chrono::steady_clock::now();

        while (bRunning)
        {
            const auto Now = std::chrono::steady_clock::now();
            double Dt = bHeadless
                ? (1.0 / 30.0)
                : std::chrono::duration<double>(Now - PrevClock).count();
            PrevClock = Now;
            Dt = std::clamp(Dt, 1.0 / 240.0, 0.1);

            bLeftPressed  = false;
            bLeftReleased = false;
            bRightPressed = false;

            if (!bHeadless && WindowSvc)
            {
                std::error_code Ec;
                WinEvents.clear();
                (void)WindowSvc->PollEvents(WinEvents, Ec);
                for (const HAL::FWindowEvent& Ev : WinEvents)
                {
                    switch (Ev.Type)
                    {
                    case HAL::EWindowEvent::CloseRequested:
                    case HAL::EWindowEvent::Quit:
                        bRunning = false;
                        break;
                    case HAL::EWindowEvent::Resized:
                        if (Ev.Metrics.PixelWidth > 0 && Ev.Metrics.PixelHeight > 0)
                        {
                            ViewportW        = static_cast<std::uint32_t>(Ev.Metrics.PixelWidth);
                            ViewportH        = static_cast<std::uint32_t>(Ev.Metrics.PixelHeight);
                            Camera.ViewportW = float(ViewportW);
                            Camera.ViewportH = float(ViewportH);
                            (void)Renderer.NotifyResize({ ViewportW, ViewportH });
                        }
                        break;
                    case HAL::EWindowEvent::KeyDown:
                    {
                        const auto Code = static_cast<std::size_t>(Ev.Key);
                        if (Code < KeyDown.size()) { KeyDown[Code] = true; }
                        break;
                    }
                    case HAL::EWindowEvent::KeyUp:
                    {
                        const auto Code = static_cast<std::size_t>(Ev.Key);
                        if (Code < KeyDown.size()) { KeyDown[Code] = false; }
                        break;
                    }
                    case HAL::EWindowEvent::MouseMove:
                        PointerX = static_cast<float>(Ev.X);
                        PointerY = static_cast<float>(Ev.Y);
                        break;
                    case HAL::EWindowEvent::MouseDown:
                        PointerX = static_cast<float>(Ev.X);
                        PointerY = static_cast<float>(Ev.Y);
                        if (Ev.Button == HAL::EMouseButton::Left)
                        {
                            bLeftDown    = true;
                            bLeftPressed = true;
                        }
                        else if (Ev.Button == HAL::EMouseButton::Right)
                        {
                            bRightPressed = true;
                        }
                        break;
                    case HAL::EWindowEvent::MouseUp:
                        PointerX = static_cast<float>(Ev.X);
                        PointerY = static_cast<float>(Ev.Y);
                        if (Ev.Button == HAL::EMouseButton::Left)
                        {
                            bLeftDown     = false;
                            bLeftReleased = true;
                        }
                        break;
                    case HAL::EWindowEvent::Wheel:
                        Camera.Zoom = std::clamp(Camera.Zoom + static_cast<float>(Ev.DeltaY) * 0.1f, 0.55f, 1.85f);
                        break;
                    default:
                        break;
                    }
                }
                if (WindowSvc->ShouldClose()) { bRunning = false; }
            }

            if (!bRunning) { break; }

            // Feed keyboard state into Input plugin.
            KeySamples.clear();
            for (std::size_t K = 0; K < KeyDown.size(); ++K)
            {
                if (KeyDown[K])
                {
                    KeySamples.push_back(FRawKeySample{ static_cast<std::int32_t>(K), { 1.0f, 0.0f, 0.0f }, true });
                }
            }
            InputSvc->Tick(KeySamples, static_cast<float>(Dt));

            auto IsActive = [&](EActionId Id) noexcept -> bool
            {
                const FInputActionState* St = InputSvc->GetActionState(static_cast<std::uint64_t>(Id));
                return St != nullptr && St->bActive;
            };
            auto IsTriggered = [&](EActionId Id) noexcept -> bool
            {
                const FInputActionState* St = InputSvc->GetActionState(static_cast<std::uint64_t>(Id));
                return St != nullptr && St->EventType == EInputTriggerEventType::Triggered;
            };

            if (IsTriggered(EActionId::Quit)) { break; }

            // Camera pan in isometric axes.
            const float PanSpeed = 12.0f * static_cast<float>(Dt);
            if (IsActive(EActionId::PanLeft))  { Camera.CenterGridX -= PanSpeed; Camera.CenterGridY += PanSpeed; }
            if (IsActive(EActionId::PanRight)) { Camera.CenterGridX += PanSpeed; Camera.CenterGridY -= PanSpeed; }
            if (IsActive(EActionId::PanUp))    { Camera.CenterGridX -= PanSpeed; Camera.CenterGridY -= PanSpeed; }
            if (IsActive(EActionId::PanDown))  { Camera.CenterGridX += PanSpeed; Camera.CenterGridY += PanSpeed; }
            Camera.CenterGridX = std::clamp(Camera.CenterGridX, 2.0f, float(KMapCols - 2u));
            Camera.CenterGridY = std::clamp(Camera.CenterGridY, 2.0f, float(KMapRows - 2u));

            // Keep 2D Audio listener centered on the RTS camera focus.
            AudioSvc->SetListener2D(FAudioListener2D{ Camera.CenterGridX, Camera.CenterGridY });

            // Forward pointer state to UIRenderFeature so sidebar buttons work seamlessly.
            UiRenderSvc->UpdatePointer(FUIPointerInput{ PointerX, PointerY, bLeftDown, bLeftPressed, bLeftReleased });
            const bool bUiCapturesMouse = UiRenderSvc->GetFeatureService()->WantCaptureMouse()
                || (PointerX >= Camera.PlayAreaWidth());

            // Drain sidebar UI events & refresh declarative widget tree.
            ERTSBuildRequest BuildReq = ERTSBuildRequest::None;
            bool bQuitFromUi = false;
            Sidebar.SyncAndDrain(*UiSvc, RenderPacket, BuildReq, bQuitFromUi);
            if (bQuitFromUi) { break; }

            if (IsTriggered(EActionId::BuildPower))     { BuildReq = ERTSBuildRequest::PowerPlant; }
            else if (IsTriggered(EActionId::BuildGI))   { BuildReq = ERTSBuildRequest::Infantry; }
            else if (IsTriggered(EActionId::BuildTank)) { BuildReq = ERTSBuildRequest::LightTank; }
            else if (IsTriggered(EActionId::BuildHarv)) { BuildReq = ERTSBuildRequest::Harvester; }

            // Assemble per-frame gameplay command input.
            FRTSGameplayFrameInput GpInput{};
            GpInput.Camera          = Camera;
            GpInput.BuildRequest    = BuildReq;
            GpInput.OutRenderPacket = &RenderPacket;
            GpInput.bShiftQueue     = KeyDown[static_cast<std::size_t>(HAL::EKey::LeftShift)]
                                   || KeyDown[static_cast<std::size_t>(HAL::EKey::RightShift)];
            if (!bUiCapturesMouse)
            {
                const FGridPoint HoverGp = Camera.ScreenToGrid(PointerX, PointerY);
                GpInput.HoverGridX       = HoverGp.X;
                GpInput.HoverGridY       = HoverGp.Y;
            }

            if (!bUiCapturesMouse)
            {
                if (bLeftPressed)
                {
                    bDraggingBox = true;
                    DragStartX   = PointerX;
                    DragStartY   = PointerY;
                }
                if (bDraggingBox && bLeftReleased)
                {
                    bDraggingBox = false;
                    const float Dist = std::hypot(PointerX - DragStartX, PointerY - DragStartY);
                    if (Dist < 8.0f)
                    {
                        const FGridPoint Gp      = Camera.ScreenToGrid(PointerX, PointerY);
                        GpInput.bLeftClickSelect = true;
                        GpInput.ClickGridX       = Gp.X;
                        GpInput.ClickGridY       = Gp.Y;
                    }
                    else
                    {
                        GpInput.bBoxSelectCommit = true;
                        GpInput.BoxMinScreenX    = (std::min)(DragStartX, PointerX);
                        GpInput.BoxMinScreenY    = (std::min)(DragStartY, PointerY);
                        GpInput.BoxMaxScreenX    = (std::max)(DragStartX, PointerX);
                        GpInput.BoxMaxScreenY    = (std::max)(DragStartY, PointerY);
                    }
                }
                if (bRightPressed)
                {
                    const FGridPoint Gp     = Camera.ScreenToGrid(PointerX, PointerY);
                    GpInput.bRightClickMove = true;
                    GpInput.OrderGridX      = Gp.X;
                    GpInput.OrderGridY      = Gp.Y;
                }
            }
            else if (bLeftReleased)
            {
                bDraggingBox = false;
            }

            if (bDraggingBox && bLeftDown)
            {
                GpInput.LiveBoxSelect = FRTSBoxSelectOverlay{ true, DragStartX, DragStartY, PointerX, PointerY };
            }

            // In headless automated smoke mode, inject scripted selection, move & production commands!
            if (bHeadless)
            {
                if (FrameIndex == 0u)
                {
                    GpInput.bLeftClickSelect = true;
                    GpInput.ClickGridX       = 9.0f;
                    GpInput.ClickGridY       = 11.5f;
                }
                else if (FrameIndex == 1u)
                {
                    GpInput.bRightClickMove = true;
                    GpInput.OrderGridX      = 12.0f;
                    GpInput.OrderGridY      = 13.0f;
                    GpInput.BuildRequest    = ERTSBuildRequest::Infantry;
                }
            }

            // 7. Step GameplayFramework (fixed-step DAG + render packet extraction).
            const FFrameAdvance Adv = TaskSystem().Advance(FrameIndex + 1u);
            FGameplayFrameParams GpParams{};
            GpParams.FrameNumber   = FrameIndex + 1u;
            GpParams.DeltaTime     = Dt;
            GpParams.FocusWorldPos = { double(Camera.CenterGridX), double(Camera.CenterGridY), 0.0 };
            GpParams.Tasks         = &TaskSystem();
            GpParams.UserFrameData = &GpInput;
            Gameplay.Tick(GpParams);

            // Trigger tactical SFX cues via Plugins/Audio.
            if (GpInput.bMovedEvent) { AudioBank.PlayMoveAck(*AudioSvc); }
            if (GpInput.bFiredEvent) { AudioBank.PlayWeaponFire(*AudioSvc, Camera.CenterGridX, Camera.CenterGridY); }
            if (GpInput.bBuiltEvent) { AudioBank.PlayUnitReady(*AudioSvc); }

            // Refresh UI tree with latest packet right before UIRenderFeature records.
            ERTSBuildRequest UnusedBuild = ERTSBuildRequest::None;
            bool UnusedQuit = false;
            Sidebar.SyncAndDrain(*UiSvc, RenderPacket, UnusedBuild, UnusedQuit);

            // 8. Step RenderFramework (IsometricScene -> UIRenderFeature -> Present).
            FRenderFrameParams RfParams{};
            RfParams.TargetExtent  = { ViewportW, ViewportH };
            RfParams.UserFrameData = &RenderPacket;
            if (!Renderer.RenderFrame(TaskSystem(), Adv, RfParams))
            {
                std::fprintf(stderr, "ClassicRTS: RenderFrame %llu failed: %s\n",
                    static_cast<unsigned long long>(FrameIndex),
                    std::string(Renderer.GetLastError()).c_str());
                break;
            }
            TaskSystem().Wait();

            if (bHeadless)
            {
                std::vector<float> MixBuf(512u * 2u, 0.0f);
                (void)AudioSvc->MixFrames(MixBuf, 512u);
            }

            ++FrameIndex;
            if (MaxFrames > 0u && FrameIndex >= MaxFrames)
            {
                break;
            }
        }

        // Verify clean headless results before teardown.
        const std::uint64_t RhiValErrors = (Renderer.GetRHI() != nullptr)
            ? Renderer.GetRHI()->GetValidationErrorCount()
            : 0u;
        const FUIRenderStats UiStats = UiRenderSvc->GetLastFrameStats();
        const FAudioStats AudioStats = AudioSvc->GetStats();

        if (bHeadless)
        {
            std::printf("ClassicRTS headless run: frames=%llu simTicks=%llu sceneIndices=%u uiViews=%u uiGlyphs=%u audioVoices=%llu rhiValErrors=%llu\n",
                static_cast<unsigned long long>(FrameIndex),
                static_cast<unsigned long long>(RenderPacket.SimTick),
                SceneFeature != nullptr ? SceneFeature->GetLastIndexCount() : 0u,
                UiStats.ViewsRendered,
                UiStats.GlyphQuadCount,
                static_cast<unsigned long long>(AudioStats.VoicesPlayedTotal),
                static_cast<unsigned long long>(RhiValErrors));
        }

        // 9. Strict reverse-order teardown (R0-3 / R1-9 / R1-10).
        if (Renderer.GetRHI() != nullptr)
        {
            Renderer.GetRHI()->WaitIdle();
        }
        Sidebar.Shutdown(*UiSvc);
        (void)Renderer.DetachExternalFeature(UiRenderSvc->GetRenderFeature());
        Renderer.Shutdown();
        Gameplay.Shutdown();
        AudioBank.Shutdown(*AudioSvc);

        if (!bHeadless && WindowSvc && WinId != 0u)
        {
            std::error_code Ec;
            (void)WindowSvc->DestroyWindow(WinId, Ec);
        }

        return (RhiValErrors == 0u && FrameIndex > 0u && UiStats.ViewsRendered > 0u) ? 0 : 10;
    }

private:
    bool          bHeadless = false;
    std::uint64_t MaxFrames = 0u;
};

} // namespace

MAHO_IMPLEMENT_ENGINE(FClassicRTSApp)
