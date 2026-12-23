#pragma once

#include <Core/Module/ServiceRegistry.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <string>

namespace Maho
{
class FModuleManager;

struct FModuleContext
{
    FServiceRegistry Services;
    FModuleManager& Modules;

    FModuleContext(FServiceRegistry& Registry, FModuleManager& Manager)
        : Services(Registry.Index), Modules(Manager) {}
};

enum class EModuleStopStatus { Pending, Ready, Failed };

class IModule
{
public:
    virtual ~IModule() = default;
    [[nodiscard]] virtual bool Startup(FModuleContext& Context) = 0;

    // Also called following a partial/throwing Startup. Never block here.
    // Stop admission first. Keep services alive for outstanding borrowers.
    virtual void RequestStop(FModuleContext&) noexcept {}
    // Ready is permanent: no async work, callbacks or captures left to run.
    [[nodiscard]] virtual EModuleStopStatus PollStop(FModuleContext&) noexcept
    {
        return EModuleStopStatus::Ready;
    }
    // Synchronous cleanup only, once, after a successful Startup.
    virtual void Shutdown(FModuleContext& Context) = 0;
};

inline constexpr std::uint32_t KModuleAbiVersion = 2;
struct FModuleDescriptor
{
    std::uint32_t AbiVersion = KModuleAbiVersion;
    const char* Name = nullptr;
    const char* const* Dependencies = nullptr; // null-terminated list of module names
    IModule* (*CreateModule)() = nullptr;
    void (*DestroyModule)(IModule*) = nullptr;
};

using FGetModuleDescriptorFn = const FModuleDescriptor* (*)();
struct FModuleSource
{
    FGetModuleDescriptorFn Entry = nullptr; // linked into the host
    const char* Library = nullptr;        // or an adjacent shared library filename
    const char* ExpectedName = nullptr;   // logical name in a generated manifest
};

enum class EModuleState { NotInstalled, Starting, Running, Stopping, Quiescent, ShuttingDown, StopFailed };
enum class EModuleOperationStatus { Idle, Pending, Succeeded, Failed, Rejected, Blocked };

struct FModuleOperationResult
{
    EModuleOperationStatus Status = EModuleOperationStatus::Idle;
    std::string Module{}; // Pending/failed module, owned even after unloading.
    bool TimedOut = false; // Only applies to the current WaitFor call.

    [[nodiscard]] bool IsPending() const noexcept { return Status == EModuleOperationStatus::Pending; }
    explicit operator bool() const noexcept { return Status == EModuleOperationStatus::Succeeded; }
};

// The host serializes all calls on one thread. A supplied registry must outlive
// the manager. Finish unloading before destruction, including pending rollbacks.
class CORE_API FModuleManager
{
public:
    explicit FModuleManager(FServiceRegistry& Services = GetServiceRegistry());
    ~FModuleManager();
    FModuleManager(const FModuleManager&) = delete;
    FModuleManager& operator=(const FModuleManager&) = delete;

    // Startup is synchronous. Begin methods never wait for stop conditions.
    [[nodiscard]] FModuleOperationResult BeginInstallBatch(std::span<const FModuleSource> Sources,
                                                          const std::filesystem::path& PluginDirectory = {});
    [[nodiscard]] FModuleOperationResult BeginUninstall(std::string_view Name);
    [[nodiscard]] FModuleOperationResult BeginUninstallAll();
    [[nodiscard]] FModuleOperationResult Poll();
    [[nodiscard]] FModuleOperationResult Wait();
    [[nodiscard]] FModuleOperationResult WaitFor(std::chrono::milliseconds Timeout);

    [[nodiscard]] FModuleOperationResult InstallBatch(std::span<const FModuleSource> Sources,
                                                     const std::filesystem::path& PluginDirectory = {});
    [[nodiscard]] FModuleOperationResult Uninstall(std::string_view Name);
    [[nodiscard]] FModuleOperationResult UninstallAll();
    [[nodiscard]] bool IsInstalled(std::string_view Name) const;
    [[nodiscard]] std::size_t InstalledCount() const;
    [[nodiscard]] EModuleState GetModuleState(std::string_view Name) const;
    [[nodiscard]] EModuleOperationStatus GetOperationStatus() const;

    // Host-owned nonblocking check for external calls outside service leases.
    // Close ingress on first check. Ready must be final for this instance.
    [[nodiscard]] bool SetQuiescenceFence(std::function<EModuleStopStatus(std::string_view)> PollConsumers);

private:
    struct FImpl;
    FImpl* Impl;
};
} // namespace Maho

// CMake binds MAHO_PLUGIN_API to this module's generated XXX_API and supplies
// a unique entry name when merging module objects into one image.
#if defined(MAHO_PLUGIN_HEADER)
#include MAHO_PLUGIN_HEADER
#endif
#if MAHO_MODULAR
#define MAHO_MODULE_ENTRY MAHO_PLUGIN_API const ::Maho::FModuleDescriptor* MahoGetModuleDescriptor
#else
#define MAHO_MODULE_ENTRY MAHO_PLUGIN_API const ::Maho::FModuleDescriptor* MAHO_STATIC_MODULE_ENTRY
#endif

#if defined(MAHO_LOGICAL_MODULE_NAME)
#define MAHO_CHECK_MODULE_NAME(Name) static_assert(std::string_view(Name) == MAHO_LOGICAL_MODULE_NAME)
#else
#define MAHO_CHECK_MODULE_NAME(Name) static_assert(true)
#endif

#define MAHO_IMPLEMENT_MODULE(ModuleClass, ModuleNameLiteral, DependenciesArray)      \
    MAHO_CHECK_MODULE_NAME(ModuleNameLiteral);                                       \
    extern "C" MAHO_MODULE_ENTRY()                                                  \
    {                                                                               \
        static const ::Maho::FModuleDescriptor Descriptor{                           \
            ::Maho::KModuleAbiVersion, ModuleNameLiteral, DependenciesArray,          \
            []() -> ::Maho::IModule* { return new ModuleClass(); },                  \
            [](::Maho::IModule* Instance) { delete Instance; }                       \
        };                                                                          \
        return &Descriptor;                                                         \
    }
