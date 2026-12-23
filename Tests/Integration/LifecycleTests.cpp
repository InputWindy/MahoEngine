#include <LifecycleContracts.h>
#include <MahoPlugins.h>
#include <filesystem>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>

namespace
{
using namespace Maho;
using namespace Lifecycle;
using namespace std::chrono_literals;
using EStatus = EModuleOperationStatus;
using EStop = EModuleStopStatus;
enum class EScenario { Exit, Single, Rollback };
static_assert(!std::is_copy_constructible_v<TServiceLease<FValue>>);

// Existing is installed in a previous batch. Consumer -> Middle -> Provider
// makes rollback order observable even when the failing consumer never starts.
template<char Id>
struct TDependency final : IModule
{
    TServiceLease<FProbe> Probe;
    TMarker<Id> Service;
    bool Startup(FModuleContext& ctx) override
    {
        Probe = ctx.Services.Acquire<FProbe>();
        return Probe && ctx.Services.Register(&Service);
    }
    void Shutdown(FModuleContext&) override {}
    ~TDependency() override { Probe->Destroyed += Id; }
};

template<class T>
constexpr FModuleDescriptor Describe(const char* name, const char* const* dependencies = nullptr)
{
    return {KModuleAbiVersion, name, dependencies, []() -> IModule* { return new T; },
            [](IModule* object) { delete object; }};
}

constexpr const char* NeedsProvider[] = {"Provider", nullptr};
constexpr auto Existing = Describe<TDependency<'E'>>("Existing");
constexpr auto Provider = Describe<TDependency<'P'>>("Provider");
constexpr auto Middle = Describe<TDependency<'M'>>("Middle", NeedsProvider);
constexpr FModuleSource Previous[] = {{[] { return &Existing; }}};
constexpr FModuleSource Batch[] = {Plugins[0], {[] { return &Middle; }}, {[] { return &Provider; }}};

void Exercise(EScenario scenario, EHold hold)
{
    const auto directory = std::filesystem::current_path();
    const bool rollback = scenario == EScenario::Rollback;
    FProbe probe{hold, rollback};
    FServiceRegistry registry;
    EXPECT(registry.Register(&probe));
    FModuleManager manager(registry);
    EXPECT(manager.GetOperationStatus() == EStatus::Idle);
    EXPECT(manager.SetQuiescenceFence([&](std::string_view name) {
        return name == "LifecycleConsumer" && hold == EHold::Callback && probe.InFlight()
            ? EStop::Pending : EStop::Ready;
    }));
    if (scenario != EScenario::Exit)
        EXPECT(manager.InstallBatch(Previous));
    if (!rollback)
    {
        EXPECT(manager.InstallBatch(Batch, directory));
        EXPECT(!manager.Uninstall("Middle"));
        EXPECT(manager.GetModuleState("Middle") == EModuleState::Running);
    }

    // Race Acquire against admission closure. Both outcomes are valid.
    TServiceLease<FValue> raced;
    std::thread borrower;
    if (hold == EHold::Lease && !rollback)
        borrower = std::thread([&] { raced = registry.Acquire<FValue>(); });
    const auto begin = rollback ? manager.BeginInstallBatch(Batch, directory)
        : scenario == EScenario::Exit ? manager.BeginUninstallAll() : manager.BeginUninstall("LifecycleConsumer");
    if (borrower.joinable())
        borrower.join();

    if (hold == EHold::StopFailure)
    {
        EXPECT(begin.Status == EStatus::Blocked && manager.GetOperationStatus() == EStatus::Blocked);
        EXPECT(manager.GetModuleState("LifecycleConsumer") == EModuleState::StopFailed);
        EXPECT(!registry.Acquire<FValue>() && registry.Acquire<TMarker<'M'>>());
        EXPECT(probe.Stops == 1 && probe.Shutdowns == 0 && probe.Destroyed.empty());
        return; // The manager destructor must issue the fatal diagnostic.
    }

    EXPECT(begin.IsPending() && !begin && probe.Stops == 1);
    EXPECT(begin.Module == "LifecycleConsumer");
    const auto expectedState = hold == EHold::Work || hold == EHold::Capture
        ? EModuleState::Stopping : EModuleState::Quiescent;
    EXPECT(manager.GetModuleState("LifecycleConsumer") == expectedState);
    EXPECT(!registry.Acquire<FValue>());
    EXPECT(manager.BeginInstallBatch(Batch, directory).Status == EStatus::Rejected);
    EXPECT(manager.BeginUninstall("Middle").Status == EStatus::Rejected);
    EXPECT(manager.BeginUninstallAll().Status == EStatus::Rejected);
    EXPECT(!manager.SetQuiescenceFence({}));
    EXPECT(manager.GetOperationStatus() == EStatus::Pending);
    EXPECT(manager.Poll().IsPending());
    const auto timeout = manager.WaitFor(1ms);
    EXPECT(timeout.IsPending() && timeout.TimedOut && !timeout);
    EXPECT(probe.Shutdowns == 0 && probe.Destroyed.empty());
    EXPECT(registry.Acquire<TMarker<'M'>>());
    if (scenario != EScenario::Exit)
        EXPECT(registry.Acquire<TMarker<'E'>>());

    if (hold == EHold::Lease)
    {
        EXPECT(probe.OldLease && probe.OldLease->Number == 17);
        // In one case leave only the unregistered service outstanding.
        if (scenario == EScenario::Exit)
            raced.Reset();
        EXPECT(manager.Poll().IsPending());
        // A final release on a worker must not run the module destructor.
        std::thread([lease = std::move(probe.OldLease)]() mutable { lease.Reset(); }).join();
        EXPECT(!probe.OldLease);
        if (raced)
        {
            EXPECT(manager.Poll().IsPending() && raced->Number == 42);
            raced.Reset();
        }
    }
    else if (hold == EHold::Capture)
        probe.Retained = {};
    else
    {
        probe.Release.set_value();
        probe.Worker.get();
    }
    EXPECT(probe.Destroyed.empty() && probe.Shutdowns == 0);

    const auto done = rollback ? manager.Wait() : scenario == EScenario::Exit ? manager.WaitFor(1s) : manager.Poll();
    EXPECT(!done.TimedOut && done.Status == (rollback ? EStatus::Failed : EStatus::Succeeded));
    EXPECT(!rollback || done.Module == "LifecycleConsumer");
    EXPECT(manager.GetModuleState("LifecycleConsumer") == EModuleState::NotInstalled);
    EXPECT(probe.Stops == 1 && probe.Shutdowns == (rollback ? 0 : 1));
    EXPECT(probe.Destroyed == (scenario == EScenario::Single ? "C" : "CMP"));
    if (scenario != EScenario::Exit)
    {
        EXPECT(registry.Acquire<TMarker<'E'>>());
        if (rollback)
        {
            probe.FailStartup = false;
            probe.Hold = EHold::None;
            EXPECT(manager.InstallBatch(Batch, directory));
            EXPECT(registry.Acquire<FValue>());
        }
        EXPECT(manager.UninstallAll());
        EXPECT(probe.Destroyed == (rollback ? "CMPCMPE" : "CMPE"));
        EXPECT(probe.Shutdowns == 1);
    }
    EXPECT(manager.InstalledCount() == 0 && registry.Count() == 1);
}
} // namespace

int main(int argc, char** argv)
{
    if (argc == 2 && std::string_view(argv[1]) == "blocked")
    {
        Exercise(EScenario::Exit, EHold::StopFailure);
        return 0;
    }
    for (auto scenario : {EScenario::Exit, EScenario::Single, EScenario::Rollback})
        for (auto hold : {EHold::Work, EHold::Lease, EHold::Callback, EHold::Capture})
            Exercise(scenario, hold);
    return 0;
}
