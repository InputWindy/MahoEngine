#include <Contracts.h>
#include <Core/Memory/Memory.h>
#include <MahoPlugins.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <new>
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
constexpr FModuleDescriptor Legacy{1, "Legacy", nullptr, NeverCreate, Noop};
constexpr FModuleDescriptor Impostor{KModuleAbiVersion, "Other", nullptr, NeverCreate, Noop};
constexpr const char* FactoryDeps[] = {"Provider", nullptr};
constexpr FModuleDescriptor BadFactory{KModuleAbiVersion, "ThrowingModuleFactory", FactoryDeps,
    []() -> IModule* { throw std::bad_alloc(); }, [](IModule*) { std::abort(); }};

bool TransferBothWays(const Test::FMemoryTransfer& Transfer, std::size_t Size, std::size_t Alignment)
{
    void* FromHost = FMemory::Malloc(Size, Alignment);
    if (!FromHost)
        return false;
    Transfer.Release(FromHost, Size, Alignment);
    void* FromProvider = Transfer.Allocate(Size, Alignment);
    const bool Valid = FromProvider && reinterpret_cast<std::uintptr_t>(FromProvider) % Alignment == 0;
    FMemory::Free(FromProvider, Size, Alignment);
    return Valid;
}

#define EXPECT(Expr) do { if (!(Expr)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #Expr); return 1; } } while (0)
} // namespace

int main(int argc, char** argv)
{
    using namespace Maho;
    EXPECT(argc == 2 && std::string_view(argv[1]).size() == 1);
    const char Expected = argv[1][0];
    const auto Directory = std::filesystem::current_path();
    static_assert(Plugins.size() == 2);
    EXPECT(Plugins[0].ExpectedName && std::string_view(Plugins[0].ExpectedName) == "Consumer");
    EXPECT(Plugins[1].ExpectedName && std::string_view(Plugins[1].ExpectedName) == "Provider");
    const auto Batch = std::span(Plugins);
    Test::FTrace Trace;
    FServiceRegistry Registry;
    EXPECT(Registry.Register(&Trace));
    FModuleManager Manager(Registry);
    EXPECT(!Registry.Register(&Trace));
    EXPECT(!GetService<Test::FTrace>());

    const FModuleSource Cycle[] = {{[] { return &A; }}, {[] { return &B; }}};
    const FModuleSource AbiMismatch[] = {{[] { return &Bad; }}};
    const FModuleSource OldAbi[] = {{[] { return &Legacy; }}};
    const FModuleSource WrongName[] = {{[] { return &Impostor; }, nullptr, "Provider"}};
    const FModuleSource Duplicate[] = {Plugins[1], Plugins[1]};
    EXPECT(!Manager.InstallBatch(Cycle));
    EXPECT(!Manager.InstallBatch(AbiMismatch));
    EXPECT(!Manager.InstallBatch(OldAbi));
    EXPECT(!Manager.InstallBatch(WrongName));
    EXPECT(!Manager.InstallBatch(Duplicate, Directory));
    EXPECT(!Manager.InstallBatch(Batch.first(1), Directory));
    EXPECT(Manager.InstalledCount() == 0 && Trace.Size == 0);

    const FModuleSource FactoryFailure[] = {Plugins[1], {[] { return &BadFactory; }}};
    const auto Failure = Manager.InstallBatch(FactoryFailure, Directory);
    EXPECT(Failure.Status == EModuleOperationStatus::Failed && Failure.Module == BadFactory.Name);
    EXPECT(Registry.Count() == 1 && Manager.InstalledCount() == 0);
    EXPECT(std::string_view(Trace.Events) == "Pp");
    Trace = {};
    Trace.Fail = true;
    EXPECT(!Manager.InstallBatch(Batch, Directory));
    EXPECT(Registry.Count() == 1 && Manager.InstalledCount() == 0);
    EXPECT(std::string_view(Trace.Events) == "PCp");
    EXPECT(!Registry.Acquire<Test::IValue>() && !Registry.Acquire<Test::FResult>());

    Trace = {};
    EXPECT(Manager.InstallBatch(Batch, Directory));
    EXPECT(Manager.InstalledCount() == 2);
    EXPECT(Trace.Selected == Expected);
    {
        auto Result = Registry.Acquire<Test::FResult>();
        EXPECT(Result && Result->Value == 42);
        auto Memory = Registry.Acquire<Test::FMemoryTransfer>();
        EXPECT(Memory && TransferBothWays(*Memory, 17, FMemory::DefaultAlignment));
        EXPECT(TransferBothWays(*Memory, 109, 64));
    }
    EXPECT(!Manager.Uninstall("Provider"));
    EXPECT(Manager.UninstallAll());
    EXPECT(std::string_view(Trace.Events) == "PCcp");
    {
        auto HostTrace = Registry.Acquire<Test::FTrace>();
        EXPECT(Registry.Count() == 1 && HostTrace && &*HostTrace == &Trace);
    }

    // Failed incremental install must leave previously running dependencies intact.
    Trace = {};
    Trace.Fail = true;
    EXPECT(Manager.InstallBatch(Batch.last(1), Directory));
    EXPECT(!Manager.InstallBatch(Batch.first(1), Directory));
    EXPECT(Manager.IsInstalled("Provider") && !Manager.IsInstalled("Consumer"));
    EXPECT(Registry.Count() == 3 && !Registry.Acquire<Test::FResult>());
    Trace.Fail = false;
    EXPECT(Manager.InstallBatch(Batch.first(1), Directory));
    EXPECT(Manager.Uninstall("Consumer"));
    // Both services belong to a single module. No new leases are issued after
    // stop begins, but each held lease must still keep the provider image live.
    auto Value = Registry.Acquire<Test::IValue>();
    auto Memory = Registry.Acquire<Test::FMemoryTransfer>();
    EXPECT(Value && Memory && Trace.Selected == Expected);
    EXPECT(Manager.BeginUninstall("Provider").IsPending());
    const auto Timeout = Manager.WaitFor(std::chrono::milliseconds::zero());
    EXPECT(Timeout.IsPending() && Timeout.TimedOut);
    EXPECT(!Registry.Acquire<Test::IValue>() && !Registry.Acquire<Test::FMemoryTransfer>());
    EXPECT(Value->Read() == 42 && TransferBothWays(*Memory, 97, 64));
    Memory.Reset();
    EXPECT(Manager.Poll().IsPending() && Value->Read() == 42);
    Value.Reset();
    EXPECT(std::string_view(Trace.Events) == "PCCc");
    EXPECT(Manager.Wait());
    EXPECT(Registry.Count() == 1 && std::string_view(Trace.Events) == "PCCcp");
    return 0;
}
