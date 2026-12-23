#pragma once

#include <Core/Module/ServiceRegistry.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>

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

class IModule
{
public:
    virtual ~IModule() = default;
    [[nodiscard]] virtual bool Startup(FModuleContext& Context) = 0;
    virtual void Shutdown(FModuleContext& Context) = 0;
};

inline constexpr std::uint32_t KModuleAbiVersion = 1;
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
};

// The host owns the manager and serializes lifecycle operations. A supplied
// registry must outlive the manager. Uninstall consumers before providers.
class CORE_API FModuleManager
{
public:
    explicit FModuleManager(FServiceRegistry& Services = GetServiceRegistry());
    ~FModuleManager();
    FModuleManager(const FModuleManager&) = delete;
    FModuleManager& operator=(const FModuleManager&) = delete;

    [[nodiscard]] bool InstallBatch(std::span<const FModuleSource> Sources,
                                    const std::filesystem::path& PluginDirectory = {});
    [[nodiscard]] bool IsInstalled(std::string_view Name) const;
    [[nodiscard]] std::size_t InstalledCount() const;
    [[nodiscard]] bool Uninstall(std::string_view Name);
    void UninstallAll();
    void SetQuiescenceFence(std::function<void()> WaitForConsumers);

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

#define MAHO_IMPLEMENT_MODULE(ModuleClass, ModuleNameLiteral, DependenciesArray)      \
    extern "C" MAHO_MODULE_ENTRY()                                                  \
    {                                                                               \
        static const ::Maho::FModuleDescriptor Descriptor{                           \
            ::Maho::KModuleAbiVersion, ModuleNameLiteral, DependenciesArray,          \
            []() -> ::Maho::IModule* { return new ModuleClass(); },                  \
            [](::Maho::IModule* Instance) { delete Instance; }                       \
        };                                                                          \
        return &Descriptor;                                                         \
    }
