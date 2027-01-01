// Copyright (c) 2026 Maho Engine contributors.
#include <AudioFeature/AudioFeature.h>
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <Runtime/EngineBase.h>
#include <SceneComponent/SceneComponents.h>
#include <ScriptFeature/ScriptFeature.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <vector>

namespace
{
using namespace Maho;
using FGame = TGameplayWorld<ESpaceDimType::Space2D>;
constexpr FAssetGuid KClip{1, 1};
constexpr FAssetGuid KScript{1, 2};
constexpr std::array<std::int16_t, 8> KPcm{8192, 8192, 8192, 8192, 8192, 8192, 8192, 8192};
constexpr auto KFactory = R"(
    return function(index, generation, initial)
        assert(index >= 0 and generation > 0)
        local value = initial
        return function(dt, stopping)
            if stopping then return end
            value = value + dt
            return value
        end
    end
)";

#define CHECK(C) do { if (!(C)) { std::fprintf(stderr, "Media feature test failed, line %d: %s\n", __LINE__, #C); return false; } } while (false)

FWorldTransform2DComponent Pose(float X)
{
    FWorldTransform2DComponent World{};
    World.RelativePosition.X = X;
    return World;
}

bool TestRollback(IAudioService& Audio, IScriptRuntime& Script)
{
    CHECK(!Audio.IsInitialized());
    FGame Game;
    CHECK(Game.AddFeature<FScriptFeature>());
    CHECK(Game.AddFeature<FAudioFeature>());
    CHECK(!Game.Initialize());
    CHECK(!Game.IsInitialized() && Script.GetActiveVMCount() == 0);
    return true;
}

bool TestIsolation(IAudioService& Device, IScriptRuntime& Runtime)
{
    FGame A;
    FGame B;
    auto* AudioA = A.AddFeature<FAudioFeature>();
    auto* ScriptA = A.AddFeature<FScriptFeature>();
    auto* AudioB = B.AddFeature<FAudioFeature>();
    auto* ScriptB = B.AddFeature<FScriptFeature>();
    CHECK(AudioA && AudioB && ScriptA && ScriptB);
    CHECK(A.Initialize({"Left"}) && B.Initialize({"Right"}));
    CHECK(!B.AddFeature<FScriptFeature>() && !B.AddFeature<FAudioFeature>());
    CHECK(Runtime.GetActiveVMCount() == 2);
    CHECK(AudioA->RegisterPcm16(KClip, KPcm, 48000, 1));
    CHECK(AudioB->RegisterPcm16(KClip, KPcm, 48000, 1));
    CHECK(!AudioB->RegisterPcm16(KClip, KPcm, 48000, 1));
    CHECK(Device.GetStats().ClipCount == 2);
    CHECK(!ScriptA->RegisterSource(KScript, "return {function() end}"));
    CHECK(ScriptA->GetLastError() == EScriptErrorCode::TypeMismatch);
    CHECK(!ScriptA->RegisterSource(KScript, "return ("));
    CHECK(ScriptA->RegisterSource(KScript, KFactory) && ScriptB->RegisterSource(KScript, KFactory));
    CHECK(!ScriptB->RegisterSource(KScript, KFactory));

    Device.SetListener2D({51, 7});
    auto& RA = A.GetRegistry();
    auto& RB = B.GetRegistry();
    FAudioSourceComponent Source{KClip};
    Source.bSpatial2D = true;
    Source.bLoop = true;
    FScriptComponent Behavior{KScript};
    Behavior.InitialValue = 7;
    const auto Listener = RA.CreateEntity(Pose(-100), FAudioListenerComponent{});
    const auto EA = RA.CreateEntityInPartition(11, Pose(-100), Source, Behavior);
    const auto EB = RB.CreateEntity(Pose(500), Source, Behavior);
    CHECK(Listener.IsValid() && EA.IsValid() && EB.IsValid());
    CHECK(RB.CreateEntity(Pose(500), FAudioListenerComponent{}).IsValid());
    FGameplayFrameParams Frame{};
    Frame.DeltaTime = 0.125;
    CHECK(A.Tick(Frame) == EGameplayTickResult::Success);
    CHECK(AudioA->IsPlaying(EA) && !AudioA->IsPlaying(EB));
    CHECK(RA.GetComponentConst<FScriptComponent>(EA)->Value == 7.125);
    std::array<float, 16> Samples{};
    CHECK(Device.MixFrames(Samples, 8) == 8 && Samples[0] > 0);
    CHECK(RA.AddComponent(Listener, Pose(-200)));
    CHECK(A.Tick(Frame) == EGameplayTickResult::Success);
    CHECK(Device.MixFrames(Samples, 8) == 8 && Samples[0] == 0);
    CHECK(B.Tick(Frame) == EGameplayTickResult::Success);
    CHECK(RA.GetComponentConst<FScriptComponent>(EA)->Value == 7.25);
    CHECK(RB.GetComponentConst<FScriptComponent>(EB)->Value == 7.125);
    CHECK(AudioA->IsPlaying(EA) && AudioB->IsPlaying(EB));
    CHECK(Device.GetListener2D().WorldX == 51 && Device.GetListener2D().WorldY == 7);
    const auto Played = Device.GetStats().VoicesPlayedTotal;
    CHECK(Played == 2);
    RB.GetComponent<FAudioSourceComponent>(EB)->Volume = 0;
    CHECK(B.Tick(Frame) == EGameplayTickResult::Success);
    CHECK(Device.MixFrames(Samples, 8) == 8 && Samples[0] == 0);
    CHECK(Device.GetStats().VoicesPlayedTotal == Played);

    RA.SetPartitionGroupActive(11, false);
    CHECK(A.Tick(Frame) == EGameplayTickResult::Success);
    CHECK(!AudioA->IsPlaying(EA) && ScriptA->GetInstanceCount() == 0);
    CHECK(Device.GetStats().ActiveVoiceCount == 1 && AudioB->IsPlaying(EB));
    RA.SetPartitionGroupActive(11, true);
    CHECK(A.Tick(Frame) == EGameplayTickResult::Success);
    CHECK(AudioA->IsPlaying(EA) && RA.GetComponentConst<FScriptComponent>(EA)->Value == 7.125);
    CHECK(A.Tick(Frame) == EGameplayTickResult::Success);
    CHECK(RA.RemoveComponent<FScriptComponent>(EA) && RA.AddComponent(EA, Behavior));
    CHECK(RA.RemoveComponent<FAudioSourceComponent>(EA) && RA.AddComponent(EA, Source));
    CHECK(A.Tick(Frame) == EGameplayTickResult::Success);
    CHECK(RA.GetComponentConst<FScriptComponent>(EA)->Value == 7.375);
    CHECK(Device.GetStats().VoicesPlayedTotal == Played + 1);
    ++RA.GetComponent<FScriptComponent>(EA)->Revision;
    ++RA.GetComponent<FAudioSourceComponent>(EA)->Request;
    CHECK(A.Tick(Frame) == EGameplayTickResult::Success);
    CHECK(RA.GetComponentConst<FScriptComponent>(EA)->Value == 7.125);
    CHECK(Device.GetStats().VoicesPlayedTotal == Played + 2);
    CHECK(RA.DestroyPartitionGroup(11) == 1);
    const auto Replacement = RA.CreateEntity(Pose(-100), Source, Behavior);
    CHECK(Replacement.IsValid() && Replacement != EA);
    CHECK(A.Tick(Frame) == EGameplayTickResult::Success);
    CHECK(AudioA->IsPlaying(Replacement) && !AudioA->IsPlaying(EA));
    CHECK(ScriptA->GetInstanceCount() == 1);
    CHECK(AudioA->UnregisterClip(KClip) && !AudioA->IsPlaying(Replacement));
    CHECK(ScriptA->UnregisterSource(KScript) && ScriptA->GetInstanceCount() == 0);
    A.Shutdown();
    CHECK(Device.IsInitialized() && Device.GetStats().ClipCount == 1 && AudioB->IsPlaying(EB));
    CHECK(Runtime.GetActiveVMCount() == 1);
    CHECK(B.Tick(Frame) == EGameplayTickResult::Success);
    CHECK(RB.GetComponentConst<FScriptComponent>(EB)->Value == 7.375);
    CHECK(RB.RemoveComponent<FScriptComponent>(EB) && B.Tick(Frame) == EGameplayTickResult::Success);
    CHECK(ScriptB->GetInstanceCount() == 0 && AudioB->IsPlaying(EB));
    CHECK(RB.AddComponent(EB, Behavior) && RB.RemoveComponent<FAudioSourceComponent>(EB));
    CHECK(B.Tick(Frame) == EGameplayTickResult::Success);
    CHECK(!AudioB->IsPlaying(EB) && ScriptB->GetInstanceCount() == 1);
    CHECK(RB.GetComponentConst<FScriptComponent>(EB)->Value == 7.125);
    B.Shutdown();
    CHECK(Device.GetStats().ClipCount == 0 && Device.GetStats().ActiveVoiceCount == 0);
    CHECK(Runtime.GetActiveVMCount() == 0);
    return true;
}

bool TestWorldPause(IAudioService& Device)
{
    using EShot = EAudioOneShotResult;
    using EBus = EAudioBus;
    constexpr FAssetGuid Ui{7, 2}, Late{7, 3};
    // Distinct increments expose the exact frame where each voice resumes.
    constexpr std::array<std::int16_t, 4> Pulse{1024, 2048, 3072, 4096};
    FAudioFeature Audio;
    FGame A, B;
    auto* Other = B.AddFeature<FAudioFeature>();
    CHECK(!Audio.SetBusPaused(EBus::Master, true));
    CHECK(A.AttachExternalFeature(&Audio) && Other && A.Initialize() && B.Initialize());
    CHECK(!Audio.SetBusPaused(EBus::Count, true));
    CHECK(Audio.RegisterPcm16(KClip, Pulse, 48000, 1));
    CHECK(Audio.RegisterPcm16(Ui, Pulse, 48000, 1, EBus::UI));
    CHECK(Other->RegisterPcm16(KClip, Pulse, 48000, 1));
    const auto Start = Device.GetStats().VoicesPlayedTotal;
    const auto Entity = A.GetRegistry().CreateEntity(FAudioSourceComponent{.Clip=KClip, .bLoop=true});
    CHECK(Entity.IsValid() && A.Tick({}) == EGameplayTickResult::Success && Audio.IsPlaying(Entity));
    const auto Sample = [&](int Units)
    {
        std::array<float, 2> Stereo{};
        const float Expected = Units / 32.f;
        return Device.MixFrames(Stereo, 1) == 1 && std::abs(Stereo[0] - Expected) < 1e-6f
            && std::abs(Stereo[1] - Expected) < 1e-6f;
    };
    CHECK(Audio.PlayOneShot({KClip}) == EShot::Accepted && Sample(2));
    CHECK(Audio.SetBusPaused(EBus::SFX, true) && !Audio.IsPlaying(Entity));
    CHECK(Audio.IsBusPaused(EBus::SFX) && !Audio.IsBusPaused(EBus::UI));
    CHECK(Audio.PlayOneShot({Ui}) == EShot::Accepted && Other->PlayOneShot({KClip}) == EShot::Accepted);
    CHECK(Sample(2)); // A.UI + B.SFX only
    CHECK(Audio.SetBusPaused(EBus::Master, true) && Audio.IsBusPaused(EBus::UI));
    CHECK(Audio.SetBusPaused(EBus::Master, true)); // idempotent
    CHECK(Audio.RegisterPcm16(Late, Pulse, 48000, 1, EBus::UI));
    CHECK(Audio.PlayOneShot({Late}) == EShot::Accepted && Sample(2)); // B.SFX alone
    CHECK(Audio.SetBusPaused(EBus::SFX, false) && Audio.IsBusPaused(EBus::SFX));
    CHECK(Audio.SetBusPaused(EBus::UI, true));
    CHECK(Sample(3) && Sample(4) && Sample(0));
    CHECK(Device.GetStats().ActiveVoiceCount == 4);
    CHECK(Audio.SetBusPaused(EBus::Master, false));
    CHECK(!Audio.IsBusPaused(EBus::SFX) && Audio.IsBusPaused(EBus::UI));
    CHECK(Audio.IsPlaying(Entity) && Sample(4)); // loop and first shot resume on frame 2
    CHECK(Audio.SetBusPaused(EBus::UI, false) && Sample(9)); // 3 + 3 + 2 + 1
    CHECK(Device.GetStats().VoicesPlayedTotal == Start + 5);

    CHECK(Audio.SetBusPaused(EBus::Master, true));
    CHECK(Audio.UnregisterClip(Ui) && Audio.UnregisterClip(KClip));
    CHECK(Device.GetStats().ActiveVoiceCount == 1 && Sample(0));
    CHECK(Other->PlayOneShot({KClip}) == EShot::Accepted);
    A.Shutdown();
    CHECK(!Audio.IsBusPaused(EBus::UI) && Device.GetStats().ActiveVoiceCount == 1 && Sample(1));
    CHECK(A.AttachExternalFeature(&Audio) && A.Initialize());
    CHECK(Audio.RegisterPcm16(KClip, Pulse, 48000, 1));
    CHECK(Audio.PlayOneShot({KClip}) == EShot::Accepted && Sample(3));
    A.Shutdown();
    B.Shutdown();
    CHECK(!Device.GetStats().ActiveVoiceCount && !Device.GetStats().ResidentPcmBytes);
    std::puts("audio_pause worlds=2 buses=2 cursor_and_isolation=ok retired_pcm=0");
    return true;
}

bool TestSynchronizedEdits(FTaskSystem& Tasks, IAudioService& Device, IScriptRuntime& Runtime)
{
    FGame Game;
    auto* Audio = Game.AddFeature<FAudioFeature>();
    auto* Script = Game.AddFeature<FScriptFeature>();
    CHECK(Audio && Script && Game.Initialize());
    CHECK(Audio->RegisterPcm16(KClip, KPcm, 48000, 1) && Script->RegisterSource(KScript, KFactory));
    auto& Registry = Game.GetRegistry();
    const auto E = Registry.CreateEntity(FAudioSourceComponent{}, FScriptComponent{});
    CHECK(E.IsValid());
    FGameplayFrameParams Frame{};
    Frame.DeltaTime = 0.125;
    Frame.FrameNumber = Tasks.Frame() + 1;
    Frame.Tasks = &Tasks;
    Frame.bWaitTasksAtFrameEnd = false;
    Tasks.Advance(Frame.FrameNumber);
    const auto ScriptWriter = Registry.Query().ScheduleParallel(Tasks, "Media.Script",
        [](FScriptComponent& S) { S.Script = KScript; S.InitialValue = 8; });
    const auto AudioWriter = Registry.Query().ScheduleParallel(Tasks, "Media.Audio",
        [](FAudioSourceComponent& S) { S.Clip = KClip; S.bLoop = true; });
    CHECK(Game.Tick(Frame) == EGameplayTickResult::Pending);
    CHECK(Game.FinishTick() == EGameplayTickResult::Success);
    CHECK(ScriptWriter.IsValid() && AudioWriter.IsValid());
    CHECK(Audio->IsPlaying(E) && Registry.GetComponentConst<FScriptComponent>(E)->Value == 8.125);
    Game.Shutdown();
    CHECK(Device.GetStats().ClipCount == 0 && Runtime.GetActiveVMCount() == 0);
    return true;
}

bool TestFailures(IAudioService& Device, IScriptRuntime& Runtime)
{
    FScriptFeature Script(5000);
    FGame Game;
    CHECK(Game.Initialize());
    auto* Audio = Game.AddFeature<FAudioFeature>();
    CHECK(Audio && Audio->RegisterPcm16(KClip, KPcm, 48000, 1));
    auto& Reg = Game.GetRegistry();
    const auto E = Reg.CreateEntity(FAudioSourceComponent{KClip});
    CHECK(E.IsValid() && Game.Tick({}) == EGameplayTickResult::Success && Audio->IsPlaying(E));
    std::array<float, 32> Samples{};
    CHECK(Device.MixFrames(Samples, 16) == 16);
    CHECK(Game.Tick({}) == EGameplayTickResult::Success && !Audio->IsPlaying(E));
    ++Reg.GetComponent<FAudioSourceComponent>(E)->Request;
    CHECK(Game.Tick({}) == EGameplayTickResult::Success && Audio->IsPlaying(E));
    Reg.GetComponent<FAudioSourceComponent>(E)->bSpatial2D = true;
    CHECK(Game.Tick({}) != EGameplayTickResult::Success);
    CHECK(Game.GetFailedFeatureName() == "Audio");
    Reg.GetComponent<FAudioSourceComponent>(E)->bSpatial2D = false;
    CHECK(Game.Tick({}) != EGameplayTickResult::Success);
    Game.Shutdown();

    TGameplayWorld<ESpaceDimType::Space3D> Space3D;
    CHECK(Space3D.Initialize());
    auto* NonSpatial = Space3D.AddFeature<FAudioFeature>();
    CHECK(NonSpatial && NonSpatial->RegisterPcm16(KClip, KPcm, 48000, 1));
    const auto In3D = Space3D.GetRegistry().CreateEntity(FAudioSourceComponent{KClip});
    CHECK(In3D.IsValid() && Space3D.Tick({}) == EGameplayTickResult::Success);
    Space3D.GetRegistry().GetComponent<FAudioSourceComponent>(In3D)->bSpatial2D = true;
    CHECK(Space3D.Tick({}) != EGameplayTickResult::Success);
    Space3D.Shutdown();

    CHECK(Game.Initialize() && Game.AttachExternalFeature(&Script));
    CHECK(!Script.RegisterSource(KScript, "local n = 0 for i = 1, 100000 do n = n+i end return n"));
    CHECK(Script.GetLastError() == EScriptErrorCode::InstructionLimitExceeded);
    FGame Other;
    CHECK(Other.Initialize() && !Other.AttachExternalFeature(&Script));
    CHECK(Runtime.GetActiveVMCount() == 1 && Script.GetLastError() == EScriptErrorCode::InstructionLimitExceeded);
    CHECK(!Script.RegisterSource(KScript, "error('registration failed')"));
    CHECK(Script.GetLastError() == EScriptErrorCode::RuntimeError);
    CHECK(Script.RegisterSource(KScript, "return function() return function() return {} end end"));
    CHECK(Game.GetRegistry().CreateEntity(FScriptComponent{KScript}).IsValid());
    CHECK(Game.Tick({}) != EGameplayTickResult::Success);
    CHECK(Script.GetLastError() == EScriptErrorCode::TypeMismatch);
    CHECK(Game.GetFailedFeatureName() == "Script");
    Game.Shutdown();
    CHECK(Runtime.GetActiveVMCount() == 0);
    for (const char* Source : {"return function() error('factory') end",
        "return function() return function(dt, stop) if not stop then error('tick') end end end"})
    {
        CHECK(Game.Initialize() && Game.AttachExternalFeature(&Script));
        CHECK(Script.RegisterSource(KScript, Source));
        CHECK(Game.GetRegistry().CreateEntity(FScriptComponent{KScript}).IsValid());
        CHECK(Game.Tick({}) == EGameplayTickResult::FeatureFailed && Game.GetFailedFeatureName() == "Script");
        CHECK(Script.GetLastError() == EScriptErrorCode::RuntimeError);
        Game.Shutdown();
        CHECK(Runtime.GetActiveVMCount() == 0);
    }
    CHECK(Game.Initialize() && Game.AttachExternalFeature(&Script));
    CHECK(Script.RegisterSource(KScript,
        "return function() return function(dt, stop) if stop then error('stop') end return 1 end end"));
    CHECK(Game.GetRegistry().CreateEntity(FScriptComponent{KScript}).IsValid());
    CHECK(Game.Tick({}) == EGameplayTickResult::Success);
    const auto Version = Game.GetRegistry().GetWriteVersion();
    CHECK(Game.Tick({}) == EGameplayTickResult::Success);
    CHECK(Game.GetRegistry().Query().WithChangedSinceVersion<FScriptComponent>(Version).Count() == 0);
    CHECK(!Script.UnregisterSource(KScript) && Script.GetInstanceCount() == 0);
    CHECK(Script.GetLastError() == EScriptErrorCode::RuntimeError);
    CHECK(Game.DetachExternalFeature(&Script));
    CHECK(Runtime.GetActiveVMCount() == 0 && Device.GetStats().ClipCount == 0);
    return true;
}

bool TestActionDelivery(IAudioService& Device, IScriptRuntime& Runtime)
{
    using EShot = EAudioOneShotResult;
    using EResult = EGameplayTickResult;
    FAudioFeature Audio;
    const FAudioOneShot Shot{KClip};
    CHECK(Audio.PlayOneShot(Shot) == EShot::Unavailable);
    FGame Game;
    auto* Script = Game.AddFeature<FScriptFeature>();
    CHECK(Script && Game.AttachExternalFeature(&Audio) && Game.Initialize());
    CHECK(Audio.PlayOneShot(Shot) == EShot::UnknownClip);
    CHECK(Audio.RegisterPcm16(KClip, KPcm, 48000, 1));
    CHECK(Audio.PlayOneShot({.Clip = KClip, .Volume = -1}) == EShot::InvalidParameters);
    CHECK(Audio.PlayOneShot({.Clip = KClip, .bSpatial2D = true, .OffsetX = 0}) == EShot::Accepted);
    CHECK(Device.GetStats().ActiveVoiceCount == 1 && Audio.UnregisterClip(KClip));
    CHECK(Device.GetStats().ActiveVoiceCount == 0 && Audio.RegisterPcm16(KClip, KPcm, 48000, 1));

    // Every attempt has a result. A low-priority command between accepted commands
    // must not abort the remainder or be replayed when the mixer later has space.
    const auto Voices = Device.GetStats().MaxVoices;
    CHECK(Voices > 0);
    const auto Played = Device.GetStats().VoicesPlayedTotal;
    for (std::uint32_t I = 0; I < Voices; ++I) CHECK(Audio.PlayOneShot(Shot) == EShot::Accepted);
    CHECK(Audio.PlayOneShot({.Clip = KClip, .Priority = 0}) == EShot::Denied);
    CHECK(Audio.PlayOneShot({.Clip = KClip, .Priority = 255}) == EShot::Accepted);
    CHECK(Audio.GetDeniedPlayCount() == 1 && Device.GetStats().VoicesPlayedTotal == Played + Voices + 1);
    std::array<float, 32> Samples{};
    CHECK(Device.MixFrames(Samples, 16) == 16 && Samples[0] > 0);
    CHECK(Game.Tick({}) == EResult::Success && !Device.GetStats().ActiveVoiceCount);

    using Clock = std::chrono::steady_clock;
    constexpr std::size_t Rounds = 64;
    double PlayUs = 0;
    for (std::size_t Round = 0; Round < Rounds; ++Round)
    {
        const auto Start = Clock::now();
        for (std::uint32_t I = 0; I < Voices; ++I) CHECK(Audio.PlayOneShot(Shot) == EShot::Accepted);
        PlayUs += std::chrono::duration<double, std::micro>(Clock::now() - Start).count();
        CHECK(Device.MixFrames(Samples, 16) == 16 && Samples[0] > 0);
    }
    CHECK(Device.GetStats().VoicesPlayedTotal == Played + Voices + 1 + Rounds * Voices);
    std::printf("audio_delivery commands=%zu play_ns=%.2f\n", Rounds * Voices, PlayUs * 1000 / (Rounds * Voices));

    // Script restart is a final revision, in contrast to independent play actions.
    CHECK(Script->RegisterSource(KScript, R"(
        local created, stopped = 0, 0
        return function()
            created = created + 1
            local calls = 0
            return function(dt, stopping)
                if stopping then stopped = stopped + 1 return end
                calls = calls + 1
                return created * 10000 + stopped * 100 + calls
            end
        end
    )"));
    auto& Reg = Game.GetRegistry();
    const auto E = Reg.CreateEntity(FScriptComponent{KScript});
    const auto Value = [&]() { return Reg.GetComponentConst<FScriptComponent>(E)->Value; };
    FGameplayFrameParams Step{};
    Step.DeltaTime = 0;
    CHECK(E.IsValid() && Game.Tick(Step) == EResult::Success && Value() == 10001);
    ++Reg.GetComponent<FScriptComponent>(E)->Revision;
    ++Reg.GetComponent<FScriptComponent>(E)->Revision;
    CHECK(Game.Tick(Step) == EResult::Success && Value() == 20101);

    struct FEmit final : IGameplayFeature
    {
        FAudioFeature& Audio;
        explicit FEmit(FAudioFeature& In) : Audio(In) {}
        std::string_view GetName() const noexcept override { return "Emit"; }
        std::int32_t GetOrder() const noexcept override { return 31; }
        void OnTick(const FGameplayTickContext& Context) override
        {
            for (int I = 0; I < 2; ++I)
            {
                if (Audio.PlayOneShot({KClip}) != EShot::Accepted) { Context.Fail(); return; }
            }
        }
    };
    struct FReject final : IGameplayFeature
    {
        std::string_view GetName() const noexcept override { return "AfterMedia"; }
        std::int32_t GetOrder() const noexcept override { return 32; }
        void OnTick(const FGameplayTickContext& Context) override { Context.Fail(); }
    };
    CHECK(Game.AddFeature<FEmit>(Audio) && Game.AddFeature<FReject>());
    CHECK(Game.Tick(Step) == EResult::FeatureFailed && Game.GetFailedFeatureName() == "AfterMedia");
    CHECK(Value() == 20102 && Device.GetStats().ActiveVoiceCount == 2);
    CHECK(Game.Tick(Step) == EResult::FeatureFailed && Value() == 20102 && Device.GetStats().ActiveVoiceCount == 2);
    Game.Shutdown();
    CHECK(Audio.PlayOneShot(Shot) == EShot::Unavailable);
    CHECK(!Device.GetStats().ActiveVoiceCount && !Device.GetStats().ClipCount && !Runtime.GetActiveVMCount());
    return true;
}

bool TestLoad(IAudioService& Device, IScriptRuntime& Runtime)
{
    using FTime = std::chrono::steady_clock;
    FGame Game;
    auto* Audio = Game.AddFeature<FAudioFeature>();
    auto* Script = Game.AddFeature<FScriptFeature>();
    CHECK(Audio && Script && Game.Initialize());
    CHECK(Audio->RegisterPcm16(KClip, KPcm, 48000, 1));
    CHECK(Script->RegisterSource(KScript, KFactory));
    auto& Reg = Game.GetRegistry();
    constexpr std::size_t Count = 256;
    constexpr std::size_t Steps = 128;
    FAudioSourceComponent Source{KClip};
    Source.bLoop = true;
    std::vector<FEntity> Entities;
    for (std::size_t I = 0; I < Count; ++I)
    {
        const auto E = Reg.CreateEntityInPartition(1, Source, FScriptComponent{KScript});
        CHECK(E.IsValid());
        Entities.push_back(E);
    }
    FGameplayFrameParams Step{};
    Step.DeltaTime = 0.125;
    CHECK(Game.Tick(Step) == EGameplayTickResult::Success);
    CHECK(Script->GetInstanceCount() == Count && Device.GetStats().ActiveVoiceCount == Count);
    const auto Voices = Device.GetStats().VoicesPlayedTotal;
    const auto Measure = [&]()
    {
        const auto Start = FTime::now();
        for (std::size_t I = 0; I < Steps; ++I)
        {
            ++Step.FrameNumber;
            if (Game.Tick(Step) != EGameplayTickResult::Success) { return -1.0; }
        }
        return std::chrono::duration<double, std::micro>(FTime::now() - Start).count() / Steps;
    };
    const double ActiveUs = Measure();
    CHECK(ActiveUs >= 0 && Device.GetStats().VoicesPlayedTotal == Voices);
    for (const auto E : Entities)
    {
        CHECK(Reg.GetComponentConst<FScriptComponent>(E)->Value == (Steps + 1) * Step.DeltaTime);
        CHECK(Audio->IsPlaying(E));
    }
    Reg.SetPartitionGroupActive(1, false);
    CHECK(Game.Tick(Step) == EGameplayTickResult::Success);
    CHECK(Script->GetInstanceCount() == 0 && Device.GetStats().ActiveVoiceCount == 0);
    const double IdleUs = Measure();
    CHECK(IdleUs >= 0 && Audio->GetDeniedPlayCount() == 0);
    Reg.SetPartitionGroupActive(1, true);
    CHECK(Game.Tick(Step) == EGameplayTickResult::Success);
    auto LowPriority = Source;
    LowPriority.Priority = 0;
    const auto Denied = Reg.CreateEntity(LowPriority);
    CHECK(Denied.IsValid() && Game.Tick(Step) == EGameplayTickResult::Success);
    CHECK(!Audio->IsPlaying(Denied) && Audio->GetDeniedPlayCount() == 1);
    CHECK(Game.Tick(Step) == EGameplayTickResult::Success && Audio->GetDeniedPlayCount() == 1);
    CHECK(Reg.DestroyEntity(Denied));
    // Wrap the lifecycle history. A remove + add between ticks leaves identical requests active.
    const auto First = Entities.front();
    CHECK(Reg.RemoveComponent<FScriptComponent>(First) && Reg.AddComponent(First, FScriptComponent{KScript}));
    CHECK(Reg.RemoveComponent<FAudioSourceComponent>(First) && Reg.AddComponent(First, Source));
    const auto BeforeOverflow = Device.GetStats().VoicesPlayedTotal;
    for (std::size_t I = 0; I < 8192; ++I) { CHECK(Reg.CreateEntityInPartition(2, FScriptComponent{}).IsValid()); }
    CHECK(Reg.DestroyPartitionGroup(2) == 8192);
    CHECK(Game.Tick(Step) == EGameplayTickResult::Success);
    CHECK(Reg.GetComponentConst<FScriptComponent>(First)->Value == 4 * Step.DeltaTime);
    CHECK(Device.GetStats().VoicesPlayedTotal == BeforeOverflow);
    CHECK(Reg.DestroyPartitionGroup(1) == Count);
    const auto Fresh = Reg.CreateEntity(Source, FScriptComponent{KScript});
    CHECK(Fresh.IsValid() && Game.Tick(Step) == EGameplayTickResult::Success);
    CHECK(Script->GetInstanceCount() == 1 && Device.GetStats().ActiveVoiceCount == 1);
    CHECK(Reg.GetComponentConst<FScriptComponent>(Fresh)->Value == Step.DeltaTime);
    Game.Shutdown();
    CHECK(Runtime.GetActiveVMCount() == 0 && Device.GetStats().ClipCount == 0);
    std::printf("media_features entities=%zu steps=%zu active_us=%.3f idle_us=%.3f\n",
        Count, Steps, ActiveUs, IdleUs);
    return true;
}

class FMediaFeatureApp final : public FEngineBase
{
    int OnRun() override
    {
        auto Device = GetAudioService();
        auto Runtime = GetScriptRuntime();
        if (!Device || !Runtime || !TestRollback(*Device, *Runtime)) { return 1; }
        FAudioDeviceDesc Desc{};
        Desc.bHeadless = true;
        Desc.MaxVoices = 256;
        if (!Device->Initialize(Desc)) { return 2; }
        const bool Ok = TestIsolation(*Device, *Runtime) && TestSynchronizedEdits(TaskSystem(), *Device, *Runtime)
            && TestWorldPause(*Device)
            && TestFailures(*Device, *Runtime)
            && TestActionDelivery(*Device, *Runtime)
            && TestLoad(*Device, *Runtime);
        Device->Shutdown();
        return Ok ? 0 : 3;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FMediaFeatureApp)
