#include "MahoMain.h"
#include <Core/Base/Platform.h>
#include <Core/Diagnostics/Fatal.h>
#include <Core/HAL/Paths.h>
#include <Runtime/Async/AsyncHost.h>
#include <Runtime/EngineBase.h>
#include <cstdlib>
#include <exception>

#if defined(MAHO_HAS_PLUGIN_MANIFEST)
#  include <MahoPlugins.h>
#endif

#if MAHO_PLATFORM_WINDOWS
#  include "WindowsEntryPoint.h"
#elif MAHO_PLATFORM_LINUX
#  include "LinuxEntryPoint.h"
#endif

namespace
{
#if defined(MAHO_HAS_PLUGIN_MANIFEST)
constexpr std::span<const Maho::FModuleSource> Manifest = Maho::Plugins;
#else
constexpr std::span<const Maho::FModuleSource> Manifest{};
#endif

template<class F>
int GuardEntry(F call) noexcept
{
    try
    {
        return call();
    }
    catch (const std::exception& error)
    {
        Maho::ReportError(error.what());
    }
    catch (...)
    {
        Maho::ReportError("Unhandled exception in application lifecycle");
    }
    return EXIT_FAILURE;
}
} // namespace

namespace Maho
{
struct FEngineBase::FHost
{
    std::unique_ptr<IAsyncHost> Threads;
    FModuleManager Modules;
    // Give the host service its own admission lifetime in the shared index.
    // A leaked lease must be diagnosed before the engine releases Threads.
    FModuleContext HostServices{GetServiceRegistry(), Modules};
    bool Published = false;

    explicit FHost(unsigned workers) : Threads(CreateAsyncHost(workers, Manifest)) {}

    bool Start()
    {
        if (!Threads)
            return false;
        std::filesystem::path directory;
#if MAHO_MODULAR
        if (!Manifest.empty())
        {
            std::error_code ec;
            directory = HAL::GetExecutablePath(ec).parent_path();
            if (ec || !directory.is_absolute())
            {
                ReportError("Cannot locate application plugins");
                return false;
            }
#  if MAHO_PLATFORM_MACOS
            if (directory.filename() == "MacOS" && directory.parent_path().filename() == "Contents")
                directory = directory.parent_path() / "Frameworks";
#  endif
        }
#endif
        if (!Modules.SetQuiescenceFence([this](std::string_view name) noexcept {
                return Threads->PollStop(name);
            }))
            return false;
        Published = HostServices.Services.Register<IAsyncRuntime>(Threads.get());
        if (!Published)
        {
            ReportError("Cannot publish engine async service");
            return false;
        }
        const auto installed = Modules.InstallBatch(Manifest, directory);
        if (installed.Status == EModuleOperationStatus::Blocked)
            ReportFatal("Cannot safely roll back engine plugins");
        return bool(installed);
    }

    ~FHost()
    {
        // Derived engine members (including service leases) have been destroyed.
        // Keep Async alive throughout reverse-dependency shutdown and rollback.
        if (!Modules.UninstallAll())
            ReportFatal("Cannot safely unload engine plugins");
        if (Published && !HostServices.Services.Unregister<IAsyncRuntime>(Threads.get()))
            ReportFatal("Cannot withdraw engine async service");
    }
};

FEngineBase::FEngineBase() = default;
FEngineBase::~FEngineBase() = default;

IAsyncContext& FEngineBase::Project() const noexcept
{
    if (!Host || !Host->Threads)
        ReportFatal("Engine Async is unavailable before startup");
    return Host->Threads->Project();
}

FTaskSystem& FEngineBase::TaskSystem() const noexcept { return Project().TaskSystem(); }
const FWorkerPool& FEngineBase::WorkerPool() const noexcept { return Project().WorkerPool(); }
bool FEngineBase::IsAcceptingTasks() const noexcept { return Project().IsAccepting(); }

int FEngineBase::Execute(int argc, const char* const* argv)
{
    if (!OnParseCommandLine(argc, argv))
        return EXIT_FAILURE;
    Host = std::make_unique<FHost>(GetWorkerCount());
    if (!Host->Start())
        return EXIT_FAILURE;

    bool started = false;
    const int result = GuardEntry([&] {
        started = OnStartup();
        return started ? OnRun() : EXIT_FAILURE;
    });
    Host->Threads->DrainProject();
    return GuardEntry([&] {
        if (started)
            OnShutdown();
        return result;
    });
}
} // namespace Maho

int MahoMain(int argc, char* argv[])
{
    return GuardEntry([&] { return Maho::Detail::RunEngine(argc, argv); });
}
