// Copyright (c) 2026 Maho Engine contributors.
// Exercise the same public service through a Core host that controls asynchronous
// admission and unload. Deadlocks are guarded by CTest, never by a sleep-based pass.
#include <MahoPlugins.h>
#include <Audio/IAudio.h>
#include <Runtime/Async/AsyncHost.h>
#include <Runtime/Async/ThreadedServer.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>

namespace
{
using namespace Maho;
using namespace std::chrono_literals;

#define CHECK(Expr) do { if (!(Expr)) { \
    std::fprintf(stderr, "AudioStop failed at line %d: %s\n", __LINE__, #Expr); \
    std::_Exit(EXIT_FAILURE); } } while (false)

// Hold the first attempt to arm device retirement. The initializer still
// owns the device lifecycle lock. The manager must be able to stop and poll.
struct FOpenGate final : IAsyncRuntime
{
    std::unique_ptr<IAsyncHost> Host = CreateAsyncHost(1, Plugins);
    std::atomic<bool> Entered{false};
    std::atomic<bool> Release{false};

    IAsyncContext& Project() noexcept override { return Host->Project(); }
    IAsyncContext* ForModule(std::string_view Name) noexcept override
    {
        if (Name == "Audio")
        {
            Entered.store(true);
            Entered.notify_one();
            Release.wait(false);
        }
        return Host->ForModule(Name);
    }
};

void CheckStopDuringOpen()
{
    FOpenGate Gate;
    auto& Registry = GetServiceRegistry();
    CHECK(Registry.Register<IAsyncRuntime>(&Gate));
    FModuleManager Manager;
    CHECK(Manager.SetQuiescenceFence([&](std::string_view Name) noexcept {
        return Gate.Host->PollStop(Name);
    }));
    CHECK(Manager.InstallBatch(Plugins, std::filesystem::current_path()));
    auto Audio = GetAudioService();
    CHECK(Audio);
    FThreadedServer Caller("AudioOpenTest");
    CHECK(Caller.Initialize());
    CHECK(Caller.TryPost([Lease = GetAudioService()] {
        CHECK(Lease);
        CHECK(!Lease->Initialize({}));
    }));
    Gate.Entered.wait(false);
    CHECK(Manager.BeginUninstall("Audio").IsPending());
    CHECK(!GetAudioService());
    CHECK(!Audio->IsInitialized());
    CHECK(!Audio->Initialize({}));
    Audio->Shutdown(); // cannot wait on the opener through an old lease
    constexpr int Iterations = 10000;
    const auto Start = std::chrono::steady_clock::now();
    for (int I = 0; I < Iterations; ++I)
    {
        CHECK(Manager.Poll().IsPending());
        CHECK(Manager.GetModuleState("Audio") == EModuleState::Stopping);
    }
    const auto Elapsed = std::chrono::steady_clock::now() - Start;
    std::printf("Audio stop during open, %d polls in %.3f ms\n", Iterations,
        std::chrono::duration<double, std::milli>(Elapsed).count());
    Gate.Release.store(true);
    Gate.Release.notify_one();
    Caller.Shutdown();
    while (Manager.GetModuleState("Audio") == EModuleState::Stopping)
    {
        CHECK(Manager.Poll().IsPending());
    }
    CHECK(Manager.GetModuleState("Audio") == EModuleState::Quiescent);
    CHECK(!Audio->GetStats().bDeviceActive);
    Audio.Reset();
    CHECK(Manager.WaitFor(3s));
    CHECK(Registry.Unregister<IAsyncRuntime>(&Gate));
    CHECK(Registry.Count() == 0);
}

void CheckDeviceDrain()
{
    auto Host = CreateAsyncHost(1, Plugins);
    auto& Registry = GetServiceRegistry();
    CHECK(Registry.Register<IAsyncRuntime>(Host.get()));
    FModuleManager Manager;
    CHECK(Manager.SetQuiescenceFence([&](std::string_view Name) noexcept {
        return Host->PollStop(Name);
    }));
    CHECK(Manager.InstallBatch(Plugins, std::filesystem::current_path()));
    auto Audio = GetAudioService();
    CHECK(Audio && Audio->Initialize({}));
    CHECK(Manager.BeginUninstallAll().IsPending());
    CHECK(!Audio->IsInitialized() && !Audio->Initialize({}));
    CHECK(Manager.WaitFor(0ms).IsPending());
    while (Manager.GetModuleState("Audio") == EModuleState::Stopping)
    {
        CHECK(Manager.Poll().IsPending());
    }
    CHECK(Manager.GetModuleState("Audio") == EModuleState::Quiescent);
    CHECK(!Audio->GetStats().bDeviceActive);
    CHECK(!Audio->Initialize({}));
    Audio.Reset();
    CHECK(Manager.WaitFor(3s));
    CHECK(Registry.Unregister<IAsyncRuntime>(Host.get()));
    CHECK(!Registry.Count());
}

void CheckStandalone()
{
    FServiceRegistry Registry;
    FModuleManager Manager(Registry);
    const auto Directory = std::filesystem::current_path();
    CHECK(Manager.InstallBatch(Plugins, Directory));
    auto Audio = GetAudioService(Registry);
    CHECK(Audio);

    // A second instance cannot register the service. Its failed Startup
    // rolls back without Shutdown and must leave the first instance live.
    FModuleManager Conflict(Registry);
    CHECK(Conflict.InstallBatch(Plugins, Directory).Status == EModuleOperationStatus::Failed);
    CHECK(Conflict.InstalledCount() == 0 && Registry.Count() == 1);
    FAudioDeviceDesc Desc{};
    Desc.bAllowNullFallback = false;
    CHECK(!Audio->Initialize(Desc) && !Audio->IsInitialized());
    Desc.bAllowNullFallback = true;
    CHECK(Audio->Initialize(Desc));
    CHECK(Audio->GetStats().bHeadless);
    std::array<float, 64> Samples{};
    const auto Clip = Audio->CreateClipFromFloat32(Samples, 48000, 1);
    const auto Voice = Audio->Play(Clip);
    CHECK(Voice.IsValid());
    Audio->SetBusVolume(EAudioBus::SFX, 0.25f);
    CHECK(Manager.BeginUninstallAll().IsPending());
    CHECK(!Audio->Initialize(Desc) && !GetAudioService(Registry));
    CHECK(!Audio->Play(Clip).IsValid() && !Audio->DestroyClip(Clip));
    CHECK(!Audio->SetVoiceVolume(Voice, 1.f) && !Audio->StopVoice(Voice));
    CHECK(!Audio->SetClipsPaused({&Clip, 1}, true));
    Audio->SetBusVolume(EAudioBus::SFX, 0.5f);
    CHECK(Audio->GetBusVolume(EAudioBus::SFX) == 0.25f);
    CHECK(Audio->MixFrames(Samples, 16) == 0);
    CHECK(Manager.Poll().IsPending());
    Audio.Reset();
    CHECK(Manager.WaitFor(3s));
    CHECK(!Registry.Count());
}

struct FFailAfterOpen final : IModule
{
    static inline bool Opened = false;
    bool Startup(FModuleContext& Context) override
    {
        auto Audio = GetAudioService(Context.Services);
        Opened = Audio && Audio->Initialize({});
        return false;
    }
    void Shutdown(FModuleContext&) override { CHECK(false); }
};

void CheckRollback()
{
    static constexpr const char* NeedsAudio[] = {"Audio", nullptr};
    static constexpr FModuleDescriptor Failing{
        KModuleAbiVersion, "FailAfterOpen", NeedsAudio,
        []() -> IModule* { return new FFailAfterOpen; }, [](IModule* Module) { delete Module; }};
    const FModuleSource Batch[] = {Plugins[0], {[] { return &Failing; }, nullptr, "FailAfterOpen"}};
    auto Host = CreateAsyncHost(1, Batch);
    auto& Registry = GetServiceRegistry();
    CHECK(Registry.Register<IAsyncRuntime>(Host.get()));
    FModuleManager Manager;
    CHECK(Manager.SetQuiescenceFence([&](std::string_view Name) noexcept {
        return Host->PollStop(Name);
    }));
    auto Result = Manager.BeginInstallBatch(Batch, std::filesystem::current_path());
    if (Result.IsPending()) { Result = Manager.WaitFor(5s); }
    CHECK(FFailAfterOpen::Opened);
    CHECK(Result.Status == EModuleOperationStatus::Failed && Result.Module == "FailAfterOpen");
    CHECK(!Manager.InstalledCount() && !GetAudioService());
    CHECK(Registry.Unregister<IAsyncRuntime>(Host.get()));
    CHECK(!Registry.Count());
}
} // namespace

int main()
{
    CheckStandalone();
    CheckStopDuringOpen();
    CheckDeviceDrain();
    CheckRollback();
    return EXIT_SUCCESS;
}
