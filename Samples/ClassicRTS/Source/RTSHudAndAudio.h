// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief ClassicRTS sidebar HUD (`IUIService`) and synthesized tactical SFX cues (`IAudioService`).
#pragma once

#include "RTSTypes.h"

#include <Audio/IAudio.h>
#include <UI/IUI.h>

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace ClassicRTS
{

// ── 1. Classic Right-Hand Sidebar HUD (Built with Declarative `Plugins/App/UI`) ──────────────────

class FRTSSidebarHUD
{
public:
    static constexpr std::string_view KViewId = "ClassicRTS.Sidebar";

    bool Initialize(Maho::IUIService& Ui, float ViewportW, float ViewportH)
    {
        Maho::FUIViewDesc Desc{};
        Desc.Id            = std::string(KViewId);
        Desc.Title         = "COMMAND SIDEBAR";
        Desc.RenderScope   = "Default";
        Desc.Ownership     = Maho::EUIOwnership::SameThread;
        Desc.bVisible      = true;
        Desc.bOverlay      = false;
        Desc.DefaultPosX   = (ViewportW > KSidebarWidth) ? (ViewportW - KSidebarWidth) : 0.0f;
        Desc.DefaultPosY   = 0.0f;
        Desc.DefaultWidth  = KSidebarWidth;
        Desc.DefaultHeight = ViewportH;
        bRegistered        = Ui.RegisterView(Desc);
        return bRegistered;
    }

    void Shutdown(Maho::IUIService& Ui) noexcept
    {
        if (bRegistered)
        {
            (void)Ui.UnregisterView(KViewId);
            bRegistered = false;
        }
    }

    void SyncAndDrain(Maho::IUIService& Ui, const FRTSRenderPacket& Packet,
        ERTSBuildRequest& OutBuildRequest, bool& bOutQuitRequested)
    {
        OutBuildRequest   = ERTSBuildRequest::None;
        bOutQuitRequested = false;

        // 1. Drain interaction events pushed by `UIRenderFeature`.
        std::vector<Maho::FUIEvent> Events;
        Ui.DrainEvents(KViewId, Events);
        for (const Maho::FUIEvent& Ev : Events)
        {
            if (Ev.Type != Maho::EUIEventType::Clicked) { continue; }
            if (Ev.NodeId == "btn_power")     { OutBuildRequest = ERTSBuildRequest::PowerPlant; }
            else if (Ev.NodeId == "btn_gi")   { OutBuildRequest = ERTSBuildRequest::Infantry; }
            else if (Ev.NodeId == "btn_tank") { OutBuildRequest = ERTSBuildRequest::LightTank; }
            else if (Ev.NodeId == "btn_harv") { OutBuildRequest = ERTSBuildRequest::Harvester; }
            else if (Ev.NodeId == "btn_quit") { bOutQuitRequested = true; }
        }

        // 2. Rebuild declarative widget tree from read-only `FRTSRenderPacket`.
        std::vector<Maho::FUINode> Roots;
        Maho::FUINode Root{};
        Root.Type          = Maho::EUIWidgetType::VerticalBox;
        Root.Id            = "sidebar_root";
        Root.LayoutSpacing = 6.0f;
        Root.Anchor.MinX   = 0.0f; Root.Anchor.MaxX = 1.0f;
        Root.Anchor.MinY   = 0.0f; Root.Anchor.MaxY = 1.0f;

        auto AddText = [&](std::string Id, std::string Text, Maho::FUIVal4 Color = { 0.92f, 0.95f, 0.98f, 1.0f })
        {
            Maho::FUINode N{};
            N.Type          = Maho::EUIWidgetType::Text;
            N.Id            = std::move(Id);
            N.TextValue     = std::move(Text);
            N.Height        = 20.0f;
            N.bHasColorTint = true;
            N.Vec4Value     = Color;
            Root.Children.push_back(std::move(N));
        };

        auto AddButton = [&](std::string Id, std::string Label, Maho::FUIVal4 Bg)
        {
            Maho::FUINode N{};
            N.Type          = Maho::EUIWidgetType::Button;
            N.Id            = std::move(Id);
            N.Label         = std::move(Label);
            N.Height        = 32.0f;
            N.bHasColorTint = true;
            N.Vec4Value     = Bg;
            N.bFocusable    = true;
            Root.Children.push_back(std::move(N));
        };

        auto AddSeparator = [&](std::string Id)
        {
            Maho::FUINode N{};
            N.Type   = Maho::EUIWidgetType::Separator;
            N.Id     = std::move(Id);
            N.Height = 6.0f;
            Root.Children.push_back(std::move(N));
        };

        AddText("credits", "$ CREDITS: " + std::to_string(Packet.Credits),
            { 0.98f, 0.86f, 0.28f, 1.0f });

        const bool bLowPower = (Packet.PowerProduced < Packet.PowerConsumed);
        AddText("power", "POWER: " + std::to_string(Packet.PowerProduced) + " / "
            + std::to_string(Packet.PowerConsumed),
            bLowPower ? Maho::FUIVal4{ 0.95f, 0.30f, 0.25f, 1.0f }
                      : Maho::FUIVal4{ 0.35f, 0.92f, 0.48f, 1.0f });

        Maho::FUINode PowerBar{};
        PowerBar.Type          = Maho::EUIWidgetType::ProgressBar;
        PowerBar.Id            = "power_bar";
        PowerBar.Height        = 16.0f;
        PowerBar.FloatValue    = (Packet.PowerProduced > 0)
            ? std::clamp(float(Packet.PowerConsumed) / float(Packet.PowerProduced), 0.0f, 1.0f)
            : 1.0f;
        PowerBar.bHasColorTint = true;
        PowerBar.Vec4Value     = bLowPower
            ? Maho::FUIVal4{ 0.90f, 0.24f, 0.20f, 1.0f }
            : Maho::FUIVal4{ 0.22f, 0.78f, 0.42f, 1.0f };
        Root.Children.push_back(std::move(PowerBar));

        AddSeparator("sep_stats");
        AddText("forces", "ALLIED: " + std::to_string(Packet.PlayerUnitCount)
            + "  ENEMY: " + std::to_string(Packet.EnemyUnitCount));
        AddText("selected", "SELECTED: " + std::to_string(Packet.SelectedCount));

        AddSeparator("sep_prod");
        AddText("prod_hdr", "PRODUCTION QUEUE", { 0.65f, 0.80f, 0.98f, 1.0f });

        AddButton("btn_power", "[1] POWER PLANT  $600", { 0.18f, 0.28f, 0.40f, 1.0f });
        AddButton("btn_gi",    "[2] G.I. SQUAD   $200", { 0.18f, 0.32f, 0.26f, 1.0f });
        AddButton("btn_tank",  "[3] GRIZZLY TANK $700", { 0.22f, 0.30f, 0.44f, 1.0f });
        AddButton("btn_harv",  "[4] ORE MINER   $1000", { 0.36f, 0.30f, 0.16f, 1.0f });

        Maho::FUINode BuildBar{};
        BuildBar.Type          = Maho::EUIWidgetType::ProgressBar;
        BuildBar.Id            = "build_progress";
        BuildBar.Height        = 22.0f;
        BuildBar.Label         = Packet.ActiveBuildName.empty() ? "IDLE" : Packet.ActiveBuildName;
        BuildBar.FloatValue    = Packet.BuildProgress;
        BuildBar.bHasColorTint = true;
        BuildBar.Vec4Value     = { 0.28f, 0.62f, 0.95f, 1.0f };
        Root.Children.push_back(std::move(BuildBar));

        AddSeparator("sep_ctrl");
        AddText("hint1", "LMB: Select / Drag Box");
        AddText("hint2", "RMB: Move  WASD: Pan");
        AddText("hint3", "Keys 1-4: Quick Build");
        AddButton("btn_quit", "EXIT SKIRMISH [ESC]", { 0.42f, 0.18f, 0.18f, 1.0f });

        Roots.push_back(std::move(Root));
        (void)Ui.UpdateViewTree(KViewId, std::move(Roots));
    }

private:
    bool bRegistered = false;
};

// ── 2. Procedural Tactical SFX Bank (Runs on `Plugins/Audio`) ────────────────────────────────────

class FRTSAudioBank
{
public:
    bool Initialize(Maho::IAudioService& Audio, bool bHeadless)
    {
        Maho::FAudioDeviceDesc Desc{};
        Desc.SampleRate         = 48000u;
        Desc.Channels           = 2u;
        Desc.MaxVoices          = 48u;
        Desc.bHeadless          = bHeadless;
        Desc.bAllowNullFallback = true;
        if (!Audio.Initialize(Desc)) { return false; }

        Audio.SetBusVolume(Maho::EAudioBus::Master, 0.75f);
        Audio.SetBusVolume(Maho::EAudioBus::SFX,    0.65f);
        Audio.SetBusVolume(Maho::EAudioBus::UI,     0.70f);
        Audio.SetBusVolume(Maho::EAudioBus::Voice,  0.80f);

        MoveAckClip  = SynthesizeTone(Audio, 520.0f, 660.0f, 0.08f, 0.22f, "RTS.MoveAck");
        WeaponClip   = SynthesizeTone(Audio, 190.0f, 65.0f,  0.11f, 0.30f, "RTS.Cannon");
        UnitReadyClip = SynthesizeTone(Audio, 440.0f, 880.0f, 0.18f, 0.26f, "RTS.UnitReady");
        return MoveAckClip.IsValid() && WeaponClip.IsValid() && UnitReadyClip.IsValid();
    }

    void PlayMoveAck(Maho::IAudioService& Audio) const
    {
        Maho::FAudioPlayParams P{};
        P.Bus    = Maho::EAudioBus::UI;
        P.Volume = 0.6f;
        (void)Audio.Play(MoveAckClip, P);
    }

    void PlayWeaponFire(Maho::IAudioService& Audio, float WorldX, float WorldY) const
    {
        Maho::FAudioPlayParams P{};
        P.Bus         = Maho::EAudioBus::SFX;
        P.Volume      = 0.55f;
        P.bSpatial2D  = true;
        P.WorldX      = WorldX;
        P.WorldY      = WorldY;
        P.MinDistance = 6.0f;
        P.MaxDistance = 28.0f;
        (void)Audio.Play(WeaponClip, P);
    }

    void PlayUnitReady(Maho::IAudioService& Audio) const
    {
        Maho::FAudioPlayParams P{};
        P.Bus      = Maho::EAudioBus::Voice;
        P.Volume   = 0.8f;
        P.Priority = 200u;
        (void)Audio.Play(UnitReadyClip, P);
    }

    void Shutdown(Maho::IAudioService& Audio) noexcept
    {
        Audio.Shutdown();
        MoveAckClip   = Maho::KInvalidAudioClip;
        WeaponClip    = Maho::KInvalidAudioClip;
        UnitReadyClip = Maho::KInvalidAudioClip;
    }

private:
    static Maho::FAudioClipHandle SynthesizeTone(Maho::IAudioService& Audio,
        float StartFreqHz, float EndFreqHz, float DurationSec, float Amplitude, std::string_view Name)
    {
        constexpr std::uint32_t KRate = 48000u;
        const std::size_t Frames = static_cast<std::size_t>(DurationSec * float(KRate));
        std::vector<float> Pcm(Frames, 0.0f);
        double Phase = 0.0;
        for (std::size_t I = 0; I < Frames; ++I)
        {
            const float T    = float(I) / float(Frames);
            const float Freq = StartFreqHz + (EndFreqHz - StartFreqHz) * T;
            const float Env  = (1.0f - T) * (T < 0.08f ? (T / 0.08f) : 1.0f);
            Phase += (2.0 * 3.14159265358979323846 * double(Freq)) / double(KRate);
            Pcm[I] = static_cast<float>(std::sin(Phase)) * Amplitude * Env;
        }
        return Audio.CreateClipFromFloat32(Pcm, KRate, 1u, Name);
    }

    Maho::FAudioClipHandle MoveAckClip{};
    Maho::FAudioClipHandle WeaponClip{};
    Maho::FAudioClipHandle UnitReadyClip{};
};

} // namespace ClassicRTS
