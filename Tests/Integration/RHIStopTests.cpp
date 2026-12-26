// Copyright (c) 2026 Maho Engine contributors.
#include <MahoPlugins.h>
#include <RHI/IRHI.h>
#include <array>
#include <Runtime/Async/AsyncHost.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>

namespace
{
using namespace Maho;
using namespace std::chrono_literals;

#define CHECK_RHI(X) do { if (!(X)) { std::fprintf(stderr, "RHI stop failed at %d: %s\n", \
    __LINE__, #X); std::_Exit(EXIT_FAILURE); } } while (false)

void StopWithRecordedCommands()
{
    auto Host = CreateAsyncHost(1, Plugins);
    auto& Registry = GetServiceRegistry();
    CHECK_RHI(Host && Registry.Register<IAsyncRuntime>(Host.get()));
    FModuleManager Manager;
    CHECK_RHI(Manager.SetQuiescenceFence([&](std::string_view Name) noexcept {
        return Host->PollStop(Name);
    }));
    CHECK_RHI(Manager.InstallBatch(Plugins, std::filesystem::current_path()));
    auto Rhi = GetRHI(Registry);
    CHECK_RHI(Rhi && Rhi->Initialize({}));
    auto Resources = Registry.Acquire<IRHIResources>();
    CHECK_RHI(Resources && &*Resources == &Rhi->ResourceAccess());
    CHECK_RHI(Rhi->BeginFrameSlot(0));
    CHECK_RHI(Rhi->SubmitBatches(0, {}));
    CHECK_RHI(Rhi->BeginFrameSlot(1));
    auto* List = Rhi->AcquireCommandList(1, 0);
    CHECK_RHI(List);
    List->Begin();
    const auto Handle = List->GetRecordingResult().Handle;
    CHECK_RHI(Handle.IsValid());

    CHECK_RHI(Manager.BeginUninstall("RHI").IsPending());
    CHECK_RHI(!GetRHI(Registry) && !Registry.Acquire<IRHIResources>() && !Rhi->AcquireCommandList(1, 0));
    CHECK_RHI(Manager.WaitFor(0ms).IsPending());
    const auto Deadline = std::chrono::steady_clock::now() + 10s;
    while (Manager.GetModuleState("RHI") == EModuleState::Stopping)
    {
        CHECK_RHI(Manager.Poll().IsPending() && std::chrono::steady_clock::now() < Deadline);
    }
    CHECK_RHI(Manager.GetModuleState("RHI") == EModuleState::Quiescent);
    // The GPU is drained but this CPU recording is still protected by the original lease.
    CHECK_RHI(Rhi->IsInitialized());
    const auto ListResult = List->End();
    CHECK_RHI(ListResult.Executable && ListResult.Handle == Handle);
    CHECK_RHI(!Rhi->SubmitBatches(1, std::array{ FRHISubmitBatch{ ERHIQueueType::Graphics, {&Handle, 1} } }));
    CHECK_RHI(!Rhi->GetCounters().ValidationErrors);
    Rhi.Reset();
    CHECK_RHI(Manager.WaitFor(0ms).IsPending() && Resources->IsInitialized());
    Resources.Reset();
    CHECK_RHI(Manager.WaitFor(10s));
    auto Status = Manager.BeginUninstallAll();
    if (Status.IsPending()) { Status = Manager.WaitFor(10s); }
    CHECK_RHI(Status && !Manager.InstalledCount());
    CHECK_RHI(Registry.Unregister<IAsyncRuntime>(Host.get()) && !Registry.Count());
}
} // namespace

int main()
{
    StopWithRecordedCommands();
    StopWithRecordedCommands();
    return EXIT_SUCCESS;
}
