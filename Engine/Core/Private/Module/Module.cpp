#include <Core/Module/Module.h>
#include <Core/Diagnostics/Fatal.h>
#include <Core/HAL/DynamicLibrary.h>

#include <algorithm>
#include <bit>
#include <memory>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Maho
{
namespace
{
using EStatus = EModuleOperationStatus;

FGetModuleDescriptorFn Resolve(HAL::FDynamicLibrary& image, FModuleSource source,
                               const std::filesystem::path& directory)
{
    if (source.Entry)
        return source.Library ? nullptr : source.Entry;
    if (!source.Library || !directory.is_absolute())
        return nullptr;
    const std::filesystem::path name(source.Library);
    if (name.empty() || name.has_parent_path() || name == "." || name == "..")
        return nullptr;
    std::error_code ec;
    if (!image.Open(directory / name, ec))
        return nullptr;
    auto entry = image.FindSymbol("MahoGetModuleDescriptor", ec);
    return entry ? std::bit_cast<FGetModuleDescriptorFn>(entry) : nullptr;
}

bool Error(std::string_view Reason, std::string_view Name) noexcept
{
    try { ReportError((std::string(Reason) + ": " + std::string(Name)).c_str()); }
    catch (...) { ReportError("Module operation failed, diagnostic unavailable"); }
    return false;
}

struct FLoadedModule
{
    // Destroy the library last, after shutdown, service removal and instance destruction.
    HAL::FDynamicLibrary Image;
    const FModuleDescriptor* Descriptor = nullptr;
    FModuleContext Context;
    IModule* Instance = nullptr;
    EModuleState State = EModuleState::Starting;
    bool Started = false;
    bool ExternalReady = false;

    FLoadedModule(FServiceRegistry& Services, FModuleManager& Manager) : Context(Services, Manager) {}

    bool Stage(FModuleSource Source, const std::filesystem::path& Directory)
    {
        FGetModuleDescriptorFn Entry;
        try { Entry = Resolve(Image, Source, Directory); }
        catch (...) { return Error("Invalid module path", Source.Library ? Source.Library : "(null)"); }
        if (!Entry)
            return Error("Invalid module source or unavailable entry", Source.Library ? Source.Library : "(null)");
        try { Descriptor = Entry(); }
        catch (...) { return Error("Descriptor threw", Source.Library ? Source.Library : "static module"); }
        if (!Descriptor || Descriptor->AbiVersion != KModuleAbiVersion || !Descriptor->Name ||
            !*Descriptor->Name || !Descriptor->CreateModule || !Descriptor->DestroyModule)
            return Error("Invalid module descriptor or ABI", Source.Library ? Source.Library : "static module");
        if (Source.ExpectedName && std::string_view(Source.ExpectedName) != Descriptor->Name)
            return Error("Unexpected logical module name", Descriptor->Name);
        return true;
    }

    bool Start()
    {
        try
        {
            Instance = Descriptor->CreateModule();
            Started = Instance && Instance->Startup(Context);
        }
        catch (...) { return Error("Module creation or startup threw", Descriptor->Name); }
        return Started || Error("Module startup failed", Descriptor->Name);
    }

    // Only called once the manager has proved quiescence. Staged libraries
    // with no instance can simply fall out of scope.
    void Finish()
    {
        State = EModuleState::ShuttingDown;
        if (Started)
            Instance->Shutdown(Context);
        Context.Services.Clear();
        Descriptor->DestroyModule(Instance);
        Instance = nullptr;
    }
};

struct FMutation
{
    bool& Busy;
    explicit FMutation(bool& Flag) : Busy(Flag) { Busy = true; }
    ~FMutation() { Busy = false; }
};
} // namespace

struct FModuleManager::FImpl
{
    explicit FImpl(FServiceRegistry& InServices) : Services(InServices) {}

    FServiceRegistry& Services;
    std::vector<std::unique_ptr<FLoadedModule>> Modules;
    std::function<EModuleStopStatus(std::string_view)> PollConsumers;
    bool Busy = false;
    FModuleOperationResult Result;
    // One reverse range covers single removal, full shutdown and rollback.
    std::size_t Current = 0;
    std::size_t First = 0;
    std::string FailedStartup;

    bool CanBegin() const
    {
        return !Busy && !Result.IsPending() && Result.Status != EStatus::Blocked;
    }

    FModuleOperationResult Fail(std::string_view Name)
    {
        return Result = {EStatus::Failed, std::string(Name)};
    }

    FModuleOperationResult Fail(std::string_view Reason, std::string_view Name)
    {
        Error(Reason, Name);
        return Fail(Name);
    }

    auto Find(std::string_view Name)
    {
        return std::find_if(Modules.begin(), Modules.end(), [Name](const auto& Module) {
            return Module->Descriptor->Name == Name;
        });
    }

    FModuleOperationResult Block(FLoadedModule& Module, std::string_view Reason)
    {
        Module.State = EModuleState::StopFailed;
        Result.Status = EStatus::Blocked;
        Error(Reason, Result.Module);
        return Result;
    }

    FModuleOperationResult Advance()
    {
        for (;;)
        {
            auto& Module = *Modules[Current];
            auto& ServicesView = Module.Context.Services;
            if (Module.State == EModuleState::Running || Module.State == EModuleState::Starting)
            {
                Result = {EStatus::Pending, Module.Descriptor->Name};
                Module.State = EModuleState::Stopping;
                ServicesView.CloseAdmission();
                Module.Instance->RequestStop(Module.Context);
            }

            // Independent checks: the host must close outside entry points even
            // if the module is still draining its own asynchronous work.
            if (!Module.ExternalReady)
            {
                EModuleStopStatus External = EModuleStopStatus::Ready;
                try
                {
                    if (PollConsumers)
                        External = PollConsumers(Module.Descriptor->Name);
                }
                catch (...) { return Block(Module, "Host quiescence check threw"); }
                if (External == EModuleStopStatus::Failed)
                    return Block(Module, "Host quiescence check failed");
                Module.ExternalReady = External == EModuleStopStatus::Ready;
            }
            if (Module.State == EModuleState::Stopping)
            {
                const auto Internal = Module.Instance->PollStop(Module.Context);
                if (Internal == EModuleStopStatus::Failed)
                    return Block(Module, "Module stop failed");
                if (Internal == EModuleStopStatus::Ready)
                    Module.State = EModuleState::Quiescent;
            }
            if (Module.State != EModuleState::Quiescent || !Module.ExternalReady || !ServicesView.IsDrained())
                return Result;

            try { Module.Finish(); }
            catch (...) { return Block(Module, "Module shutdown or destruction threw"); }
            // A library finalizer may query the manager. Remove its entry before
            // releasing the library, and never keep views into its descriptor.
            auto Released = std::move(Modules[Current]);
            Modules.erase(Modules.begin() + static_cast<std::ptrdiff_t>(Current));
            Released.reset();
            if (Current == First)
            {
                if (!FailedStartup.empty())
                    return Result = {EStatus::Failed, std::exchange(FailedStartup, {})};
                return Result = {EStatus::Succeeded};
            }
            --Current;
        }
    }

    FModuleOperationResult BeginStop(std::size_t LastIndex, std::size_t FirstIndex)
    {
        Current = LastIndex;
        First = FirstIndex;
        return Advance();
    }
};

FModuleManager::FModuleManager(FServiceRegistry& Services) : Impl(new FImpl(Services)) {}
FModuleManager::~FModuleManager()
{
    if (!Impl->CanBegin() || !Impl->Modules.empty())
        ReportFatal("Module manager destroyed before safe shutdown");
    delete Impl;
}

FModuleOperationResult FModuleManager::BeginInstallBatch(std::span<const FModuleSource> Sources,
                                                        const std::filesystem::path& PluginDirectory)
{
    if (!Impl->CanBegin())
        return {EStatus::Rejected};
    FMutation Guard(Impl->Busy);

    // Maho2's three-stage install: validate the entire batch, sort, then start.
    const std::size_t N = Sources.size();
    std::vector<std::unique_ptr<FLoadedModule>> Staged;
    std::unordered_map<std::string_view, std::size_t> BatchIndex;
    for (auto Source : Sources)
    {
        auto Module = std::make_unique<FLoadedModule>(Impl->Services, *this);
        if (!Module->Stage(Source, PluginDirectory))
            return Impl->Fail(Source.Library ? Source.Library : "static module");
        const std::string_view Name = Module->Descriptor->Name;
        if (IsInstalled(Name) || !BatchIndex.emplace(Name, Staged.size()).second)
            return Impl->Fail("Duplicate module", Name);
        Staged.push_back(std::move(Module));
    }

    std::vector<std::size_t> InDegree(N);
    std::vector<std::vector<std::size_t>> Edges(N);
    std::queue<std::size_t> Ready;
    for (std::size_t I = 0; I < N; ++I)
    {
        for (auto Dep = Staged[I]->Descriptor->Dependencies; Dep && *Dep; ++Dep)
        {
            if (IsInstalled(*Dep))
                continue;
            auto It = BatchIndex.find(*Dep);
            if (It == BatchIndex.end())
                return Impl->Fail("Missing module dependency", *Dep);
            Edges[It->second].push_back(I);
            ++InDegree[I];
        }
        if (!InDegree[I])
            Ready.push(I);
    }
    std::vector<std::size_t> Order;
    while (!Ready.empty())
    {
        const auto I = Ready.front();
        Ready.pop();
        Order.push_back(I);
        for (const auto Child : Edges[I])
            if (--InDegree[Child] == 0)
                Ready.push(Child);
    }
    if (Order.size() != N)
    {
        const auto It = std::find_if(InDegree.begin(), InDegree.end(), [](auto D) { return D != 0; });
        return Impl->Fail("Cycle blocks module", Staged[static_cast<std::size_t>(It - InDegree.begin())]->Descriptor->Name);
    }

    const auto Baseline = Impl->Modules.size();
    Impl->Modules.reserve(Baseline + N);
    // A factory may fail because allocation is exhausted. Prepare the
    // rollback name before inserting any partially initialized instance.
    for (const auto& Module : Staged)
        Impl->FailedStartup.reserve(std::string_view(Module->Descriptor->Name).size());
    // Only a valid stop range may be resumed by Poll. Validation and loading
    // are synchronous and protected against re-entry by the mutation guard.
    Impl->Result = {};
    for (const auto I : Order)
    {
        Impl->Modules.push_back(std::move(Staged[I]));
        auto& Module = *Impl->Modules.back();
        if (!Module.Start())
        {
            Impl->FailedStartup = Module.Descriptor->Name;
            // A failed factory never entered Startup. Otherwise even a
            // partially initialized instance must participate in stop.
            if (!Module.Instance)
                Impl->Modules.pop_back();
            if (Impl->Modules.size() == Baseline)
                return Impl->Result = {EStatus::Failed, std::exchange(Impl->FailedStartup, {})};
            return Impl->BeginStop(Impl->Modules.size() - 1, Baseline);
        }
        Module.State = EModuleState::Running;
    }
    return Impl->Result = {EStatus::Succeeded};
}

bool FModuleManager::IsInstalled(std::string_view Name) const { return Impl->Find(Name) != Impl->Modules.end(); }
std::size_t FModuleManager::InstalledCount() const { return Impl->Modules.size(); }

EModuleState FModuleManager::GetModuleState(std::string_view Name) const
{
    auto It = Impl->Find(Name);
    return It == Impl->Modules.end() ? EModuleState::NotInstalled : (*It)->State;
}

EModuleOperationStatus FModuleManager::GetOperationStatus() const
{
    return Impl->Busy && Impl->Result.Status == EStatus::Idle ? EStatus::Pending : Impl->Result.Status;
}

FModuleOperationResult FModuleManager::BeginUninstall(std::string_view Name)
{
    if (!Impl->CanBegin())
        return {EStatus::Rejected};
    FMutation Guard(Impl->Busy);
    auto It = Impl->Find(Name);
    if (It == Impl->Modules.end())
        return Impl->Fail("Module not installed", Name);
    for (const auto& Module : Impl->Modules)
        for (auto Dep = Module->Descriptor->Dependencies; Dep && *Dep; ++Dep)
            if (Name == *Dep)
                return Impl->Fail("Module still required by", Module->Descriptor->Name);
    const auto Index = static_cast<std::size_t>(It - Impl->Modules.begin());
    return Impl->BeginStop(Index, Index);
}

FModuleOperationResult FModuleManager::BeginUninstallAll()
{
    if (!Impl->CanBegin())
        return {EStatus::Rejected};
    FMutation Guard(Impl->Busy);
    if (Impl->Modules.empty())
        return Impl->Result = {EStatus::Succeeded};
    return Impl->BeginStop(Impl->Modules.size() - 1, 0);
}

FModuleOperationResult FModuleManager::Poll()
{
    if (Impl->Busy)
        return {EStatus::Rejected};
    if (!Impl->Result.IsPending())
        return Impl->Result;
    FMutation Guard(Impl->Busy);
    return Impl->Advance();
}

FModuleOperationResult FModuleManager::WaitFor(std::chrono::milliseconds Timeout)
{
    using namespace std::chrono;
    const auto Start = steady_clock::now();
    for (;;)
    {
        auto Result = Poll();
        if (!Result.IsPending())
            return Result;
        if (duration_cast<milliseconds>(steady_clock::now() - Start) >= Timeout)
        {
            Result.TimedOut = true;
            return Result;
        }
        std::this_thread::sleep_for(milliseconds(1));
    }
}

FModuleOperationResult FModuleManager::Wait() { return WaitFor(std::chrono::milliseconds::max()); }

FModuleOperationResult FModuleManager::InstallBatch(std::span<const FModuleSource> Sources,
                                                   const std::filesystem::path& PluginDirectory)
{
    auto Result = BeginInstallBatch(Sources, PluginDirectory);
    return Result.IsPending() ? Wait() : Result;
}

FModuleOperationResult FModuleManager::Uninstall(std::string_view Name)
{
    auto Result = BeginUninstall(Name);
    return Result.IsPending() ? Wait() : Result;
}

FModuleOperationResult FModuleManager::UninstallAll()
{
    auto Result = BeginUninstallAll();
    return Result.IsPending() ? Wait() : Result;
}

bool FModuleManager::SetQuiescenceFence(std::function<EModuleStopStatus(std::string_view)> PollConsumers)
{
    if (!Impl->CanBegin())
        return false;
    FMutation Guard(Impl->Busy);
    Impl->PollConsumers = std::move(PollConsumers);
    return true;
}
} // namespace Maho
