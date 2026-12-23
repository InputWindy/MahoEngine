#include "Contracts.h"
#include <MahoPlugins.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string_view>

namespace
{
using namespace Maho;
IModule* NeverCreate() { std::abort(); }
void Noop(IModule*) {}
constexpr const char* ADeps[] = {"B", nullptr};
constexpr const char* BDeps[] = {"A", nullptr};
constexpr FModuleDescriptor A{KModuleAbiVersion, "A", ADeps, NeverCreate, Noop};
constexpr FModuleDescriptor B{KModuleAbiVersion, "B", BDeps, NeverCreate, Noop};
constexpr FModuleDescriptor Bad{KModuleAbiVersion + 1, "Invalid", nullptr, NeverCreate, Noop};

#define EXPECT(Expr) do { if (!(Expr)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #Expr); return 1; } } while (0)
} // namespace

int main()
{
    using namespace Maho;
    const auto Directory = std::filesystem::current_path();
    const auto Batch = std::span(Plugins);
    Test::FTrace Trace;
    FServiceRegistry Registry;
    EXPECT(Registry.Register(&Trace));
    FModuleManager Manager(Registry);
    EXPECT(!Registry.Register(&Trace));
    EXPECT(GetService<Test::FTrace>() == nullptr);

    const FModuleSource Cycle[] = {{[] { return &A; }}, {[] { return &B; }}};
    const FModuleSource AbiMismatch[] = {{[] { return &Bad; }}};
    const FModuleSource Duplicate[] = {Plugins[1], Plugins[1]};
    EXPECT(!Manager.InstallBatch(Cycle));
    EXPECT(!Manager.InstallBatch(AbiMismatch));
    EXPECT(!Manager.InstallBatch(Duplicate, Directory));
    EXPECT(!Manager.InstallBatch(Batch.first(1), Directory));
    EXPECT(Manager.InstalledCount() == 0 && Trace.Size == 0);

    Trace.Fail = true;
    EXPECT(!Manager.InstallBatch(Batch, Directory));
    EXPECT(Registry.Count() == 1 && Manager.InstalledCount() == 0);
    EXPECT(std::string_view(Trace.Events) == "PCp");
    EXPECT(!Registry.Find<Test::IValue>() && !Registry.Find<Test::FResult>());

    Trace = {};
    EXPECT(Manager.InstallBatch(Batch, Directory));
    EXPECT(Manager.InstalledCount() == 2);
    auto* Result = Registry.Find<Test::FResult>();
    EXPECT(Result && Result->Value == 42);
    EXPECT(!Manager.Uninstall("Provider"));
    Manager.UninstallAll();
    EXPECT(std::string_view(Trace.Events) == "PCcp");
    EXPECT(Registry.Count() == 1 && Registry.Find<Test::FTrace>() == &Trace);

    // Failed incremental install must leave previously running dependencies intact.
    Trace = {};
    Trace.Fail = true;
    EXPECT(Manager.InstallBatch(Batch.last(1), Directory));
    EXPECT(!Manager.InstallBatch(Batch.first(1), Directory));
    EXPECT(Manager.IsInstalled("Provider") && !Manager.IsInstalled("Consumer"));
    EXPECT(Registry.Count() == 2 && !Registry.Find<Test::FResult>());
    Trace.Fail = false;
    EXPECT(Manager.InstallBatch(Batch.first(1), Directory));
    EXPECT(Manager.Uninstall("Consumer"));
    EXPECT(Manager.Uninstall("Provider"));
    EXPECT(Registry.Count() == 1 && std::string_view(Trace.Events) == "PCCcp");
    return 0;
}
