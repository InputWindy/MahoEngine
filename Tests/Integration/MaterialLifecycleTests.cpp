// Copyright (c) 2026 Maho Engine contributors.
#include <MahoPlugins.h>
#include <Material/IMaterial.h>
#include <Reflect/IReflect.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <new>
#include <string_view>
#include <utility>

namespace
{
using namespace Maho;
using namespace std::chrono_literals;
using EStatus = EModuleOperationStatus;

#define EXPECT(X) do { if (!(X)) { std::fprintf(stderr, "Material lifecycle %d: %s\n", \
    __LINE__, #X); std::_Exit(EXIT_FAILURE); } } while (false)

constexpr std::array LogOnly{Plugins[0]};
constexpr std::array WithReflect{Plugins[0], Plugins[1]};
constexpr std::array MaterialOnly{Plugins[2]};

// The host forwards to a separately leased real Reflect plugin. Faults are
// injected on either side of publication without changing either plugin.
struct FRegistry final : IReflectRegistry
{
    enum class EFault { None, Reject, BeforeInsert, AfterInsert, AfterErase, BlockRollback };

    explicit FRegistry(TServiceLease<IReflectRegistry> registry) : Inner(std::move(registry)) {}
    TServiceLease<IReflectRegistry> Inner;
    EFault Fault = EFault::None;
    unsigned Faults = 0;

    bool RegisterType(FReflectTypeDesc desc) override
    {
        if (desc.TypeId == TypeToken<FMaterialInstanceAsset>())
        {
            if (Fault == EFault::Reject) { ++Faults; return false; }
            if (Fault == EFault::BeforeInsert) { ++Faults; throw std::bad_alloc{}; }
        }
        const bool last = desc.TypeId == TypeToken<FMaterialPsoCollection>();
        const bool accepted = Inner->RegisterType(std::move(desc));
        if (last && accepted && (Fault == EFault::AfterInsert || Fault == EFault::BlockRollback))
        {
            ++Faults;
            throw std::bad_alloc{};
        }
        return accepted;
    }

    bool UnregisterType(const void* id) override
    {
        if (id == TypeToken<FMaterialPsoCollection>())
        {
            if (Fault == EFault::BlockRollback) { ++Faults; throw std::bad_alloc{}; }
            if (Fault == EFault::AfterErase)
            {
                EXPECT(Inner->UnregisterType(id));
                ++Faults;
                throw std::bad_alloc{};
            }
        }
        return Inner->UnregisterType(id);
    }

    bool GetTypeDesc(const void* id, FReflectTypeDesc& out) const override
    { return Inner->GetTypeDesc(id, out); }
    bool GetTypeDescByName(std::string_view name, FReflectTypeDesc& out) const override
    { return Inner->GetTypeDescByName(name, out); }
    bool HasType(const void* id) const override { return Inner->HasType(id); }
    std::vector<FReflectTypeDesc> ListTypes() const override { return Inner->ListTypes(); }
    std::size_t GetTypeCount() const override { return Inner->GetTypeCount(); }
};

void Exercise(bool blocked)
{
    using EFault = FRegistry::EFault;
    const auto directory = std::filesystem::current_path();
    FServiceRegistry providers;
    FModuleManager backing(providers);
    EXPECT(backing.InstallBatch(WithReflect, directory));
    FRegistry registry(GetReflectRegistry(providers));
    EXPECT(registry.Inner);
    FServiceRegistry services;
    FModuleManager manager(services);
    EXPECT(manager.InstallBatch(LogOnly, directory));

    if (blocked)
    {
        EXPECT(services.Register<IReflectRegistry>(&registry));
        registry.Fault = EFault::BlockRollback;
        const auto result = manager.BeginInstallBatch(MaterialOnly, directory);
        EXPECT(result.Status == EStatus::Blocked && result.Module == "Material");
        EXPECT(manager.GetModuleState("Material") == EModuleState::StopFailed);
        EXPECT(manager.IsInstalled("Log") && !GetMaterialService(services));
        EXPECT(registry.Faults >= 2 && registry.HasType(TypeToken<FMaterialPsoCollection>()));
        // Never run a destructor or force-unload a library whose callbacks remain live.
        std::_Exit(EXIT_SUCCESS);
    }

    // Reserve the service key in another host using a real, continuously leased
    // service. Publication fails only after the full schema has been installed.
    EXPECT(manager.InstallBatch(MaterialOnly, directory));
    auto material = GetMaterialService(services);
    EXPECT(material && providers.Register<IMaterialService>(&*material));
    EXPECT(backing.InstallBatch(MaterialOnly, directory).Status == EStatus::Failed);
    EXPECT(registry.GetTypeCount() == 0 && !backing.IsInstalled("Material"));
    EXPECT(providers.Unregister<IMaterialService>(&*material));
    material.Reset();
    EXPECT(manager.Uninstall("Material"));
    EXPECT(backing.InstallBatch(MaterialOnly, directory));
    EXPECT(registry.HasType(TypeToken<FMaterialPsoCollection>()));
    EXPECT(backing.Uninstall("Material") && !registry.GetTypeCount());

    // A preexisting registration belongs to the host on failure and success.
    EXPECT(TReflectTypeBuilder<FMaterialCodeBlock>("FMaterialCodeBlock")
        .Field("Name", &FMaterialCodeBlock::Name).Field("Code", &FMaterialCodeBlock::Code).Register(registry));
    EXPECT(services.Register<IReflectRegistry>(&registry));
    for (auto fault : {EFault::Reject, EFault::BeforeInsert, EFault::AfterInsert})
    {
        registry.Fault = fault;
        registry.Faults = 0;
        const auto result = manager.InstallBatch(MaterialOnly, directory);
        EXPECT(result.Status == EStatus::Failed && result.Module == "Material" && registry.Faults == 1);
        EXPECT(manager.InstalledCount() == 1 && !GetMaterialService(services));
        EXPECT(registry.GetTypeCount() == 1 && registry.HasType(TypeToken<FMaterialCodeBlock>()));
    }

    registry.Fault = EFault::None;
    EXPECT(manager.InstallBatch(MaterialOnly, directory));
    material = GetMaterialService(services);
    EXPECT(material && registry.HasType(TypeToken<FMaterialPsoCollection>()));
    registry.Fault = EFault::AfterErase;
    registry.Faults = 0;
    EXPECT(manager.BeginUninstall("Material").IsPending());
    EXPECT(!GetMaterialService(services) && manager.WaitFor(0ms).TimedOut);
    EXPECT(!registry.Faults && registry.HasType(TypeToken<FMaterialPsoCollection>()));
    material.Reset();
    EXPECT(manager.WaitFor(2s) && registry.Faults == 1);
    EXPECT(registry.GetTypeCount() == 1 && registry.UnregisterType(TypeToken<FMaterialCodeBlock>()));
    EXPECT(services.Unregister<IReflectRegistry>(&registry));

    // Reflect may first become available when Initialize runs. Its failure
    // must be retryable on the same Material instance, even without Async.
    EXPECT(manager.InstallBatch(MaterialOnly, directory));
    material = GetMaterialService(services);
    EXPECT(material && services.Register<IReflectRegistry>(&registry));
    FMaterialServiceConfig config;
    config.bEnableAsyncCompile = config.bEnableAsyncPsoCreate = false;
    registry.Fault = EFault::AfterInsert;
    EXPECT(!material->Initialize(config) && !material->IsInitialized() && !registry.GetTypeCount());
    registry.Fault = EFault::None;
    EXPECT(material->Initialize(config) && registry.HasType(TypeToken<FMaterialPsoCollection>()));
    // Withdraw a late host service. Its registry is still alive, so the
    // original lease must be used to remove every array accessor on unload.
    EXPECT(services.Unregister<IReflectRegistry>(&registry));
    material.Reset();
    EXPECT(manager.UninstallAll() && !registry.GetTypeCount() && !services.Count());
    registry.Inner.Reset();
    EXPECT(backing.UninstallAll() && !providers.Count());

    // In the reverse installation order Reflect is destroyed first. Material
    // must not keep an optional lease that would deadlock the reverse walk.
    constexpr std::array lateReflect{Plugins[0], Plugins[2], Plugins[1]};
    EXPECT(manager.InstallBatch(lateReflect, directory));
    material = GetMaterialService(services);
    auto reflect = GetReflectRegistry(services);
    EXPECT(material && reflect && !reflect->GetTypeCount());
    EXPECT(material->Initialize(config) && reflect->HasType(TypeToken<FMaterialPsoCollection>()));
    reflect.Reset();
    material.Reset();
    auto status = manager.BeginUninstallAll();
    if (status.IsPending()) status = manager.WaitFor(2s);
    EXPECT(status && !services.Count());
}
} // namespace

int main(int argc, char** argv)
{
    Exercise(argc == 2 && std::string_view(argv[1]) == "blocked");
    return EXIT_SUCCESS;
}
