#include <Core/Module/Module.h>
#include <Core/Diagnostics/Fatal.h>
#include <Core/HAL/DynamicLibrary.h>

#include <algorithm>
#include <bit>
#include <memory>
#include <queue>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Maho
{
namespace
{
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

bool Error(std::string_view Reason, std::string_view Name)
{
    ReportError((std::string(Reason) + ": " + std::string(Name)).c_str());
    return false;
}

struct FLoadedModule
{
    // Destroy the library last, after shutdown, service removal and instance destruction.
    HAL::FDynamicLibrary Image;
    const FModuleDescriptor* Descriptor = nullptr;
    FModuleContext Context;
    IModule* Instance = nullptr;
    bool Started = false;

    FLoadedModule(FServiceRegistry& Services, FModuleManager& Manager) : Context(Services, Manager) {}

    bool Stage(FModuleSource Source, const std::filesystem::path& Directory)
    {
        const auto Entry = Resolve(Image, Source, Directory);
        if (!Entry)
            return Error("Invalid module source or unavailable entry", Source.Library ? Source.Library : "(null)");
        try { Descriptor = Entry(); }
        catch (...) { return Error("Descriptor threw", Source.Library ? Source.Library : "static module"); }
        if (!Descriptor || Descriptor->AbiVersion != KModuleAbiVersion || !Descriptor->Name ||
            !*Descriptor->Name || !Descriptor->CreateModule || !Descriptor->DestroyModule)
            return Error("Invalid module descriptor or ABI", Source.Library ? Source.Library : "static module");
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

    ~FLoadedModule()
    {
        if (!Instance)
            return;
        if (Started)
        {
            try { Instance->Shutdown(Context); }
            catch (...) { ReportError("Module shutdown threw"); }
        }
        // Startup may have published services before returning false or throwing.
        Context.Services.Clear();
        try { Descriptor->DestroyModule(Instance); }
        catch (...) { ReportError("Module destruction threw"); }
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
    std::function<void()> WaitForConsumers;
    bool Busy = false;

    auto Find(std::string_view Name)
    {
        return std::find_if(Modules.begin(), Modules.end(), [Name](const auto& Module) {
            return Module->Descriptor->Name == Name;
        });
    }

    void Unload(std::size_t Index)
    {
        if (WaitForConsumers)
            WaitForConsumers();
        auto KeepAlive = std::move(Modules[Index]);
        Modules.erase(Modules.begin() + static_cast<std::ptrdiff_t>(Index));
        // Destruction runs callbacks only after removal from the visible list.
    }
};

FModuleManager::FModuleManager(FServiceRegistry& Services) : Impl(new FImpl(Services)) {}
FModuleManager::~FModuleManager()
{
    UninstallAll();
    delete Impl;
}

bool FModuleManager::InstallBatch(std::span<const FModuleSource> Sources,
                                  const std::filesystem::path& PluginDirectory)
{
    if (Impl->Busy)
        return false;
    FMutation Guard(Impl->Busy);

    // Maho2's three-stage install: validate the entire batch, sort, then start.
    const std::size_t N = Sources.size();
    std::vector<std::unique_ptr<FLoadedModule>> Staged;
    std::unordered_map<std::string_view, std::size_t> BatchIndex;
    for (auto Source : Sources)
    {
        auto Module = std::make_unique<FLoadedModule>(Impl->Services, *this);
        if (!Module->Stage(Source, PluginDirectory))
            return false;
        const std::string_view Name = Module->Descriptor->Name;
        if (IsInstalled(Name) || !BatchIndex.emplace(Name, Staged.size()).second)
            return Error("Duplicate module", Name);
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
                return Error("Missing module dependency", *Dep);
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
        return Error("Cycle blocks module", Staged[static_cast<std::size_t>(It - InDegree.begin())]->Descriptor->Name);
    }

    const auto Baseline = Impl->Modules.size();
    Impl->Modules.reserve(Baseline + N);
    for (const auto I : Order)
    {
        if (!Staged[I]->Start())
        {
            if (Impl->WaitForConsumers)
                Impl->WaitForConsumers();
            Staged[I].reset();
            while (Impl->Modules.size() > Baseline)
                Impl->Unload(Impl->Modules.size() - 1);
            return false;
        }
        Impl->Modules.push_back(std::move(Staged[I]));
    }
    return true;
}

bool FModuleManager::IsInstalled(std::string_view Name) const { return Impl->Find(Name) != Impl->Modules.end(); }
std::size_t FModuleManager::InstalledCount() const { return Impl->Modules.size(); }

bool FModuleManager::Uninstall(std::string_view Name)
{
    if (Impl->Busy || !IsInstalled(Name))
        return false;
    FMutation Guard(Impl->Busy);
    for (const auto& Module : Impl->Modules)
        for (auto Dep = Module->Descriptor->Dependencies; Dep && *Dep; ++Dep)
            if (Name == *Dep)
                return Error("Module still required by", Module->Descriptor->Name);
    Impl->Unload(static_cast<std::size_t>(Impl->Find(Name) - Impl->Modules.begin()));
    return true;
}

void FModuleManager::UninstallAll()
{
    if (Impl->Busy)
        return;
    FMutation Guard(Impl->Busy);
    while (!Impl->Modules.empty())
        Impl->Unload(Impl->Modules.size() - 1);
}

void FModuleManager::SetQuiescenceFence(std::function<void()> WaitForConsumers)
{
    if (!Impl->Busy)
        Impl->WaitForConsumers = std::move(WaitForConsumers);
}
} // namespace Maho
