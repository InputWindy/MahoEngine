#include <Config/IConfig.h>
#include <Log/ILog.h>
#include <MahoPlugins.h>
#include <Paths/IPaths.h>
#include <VFS/IVFS.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>

namespace
{
using namespace Maho;
namespace fs = std::filesystem;
#define EXPECT(test) do { if (!(test)) { std::fprintf(stderr, "Common %d: %s\n", __LINE__, #test); return false; } } while (false)

bool Exercise(FModuleManager& manager, FServiceRegistry& registry, const fs::path& directory)
{
    // A private registry must work even when no plugin uses the global registry.
    EXPECT(manager.InstallBatch(Plugins, directory));
    EXPECT(!GetLog() && !GetPaths() && !GetConfig() && !GetVFS());
    auto log = GetLog(registry);
    auto paths = GetPaths(registry);
    auto config = GetConfig(registry);
    auto vfs = GetVFS(registry);
    EXPECT(log && paths && config && vfs);
    log->SetConsoleStream(ELogConsoleStreamType::None);

    constexpr std::string_view text = "[Input]\nSource=Memory\n";
    const auto mount = vfs->MountMemory("/App");
    EXPECT(mount.IsValid());
    EXPECT(vfs->WriteFile("/App/settings.ini", std::as_bytes(std::span(text))));
    EXPECT(config->LoadFile("/App/settings.ini"));
    EXPECT(config->GetString("Input", "Source") == "Memory");
    EXPECT(!config->LoadFile("/App/missing.ini"));

    // Paths supplies the physical directory. VFS directly accepts UTF-8.
    paths->SetRoot("Scratch", fs::current_path());
    const auto location = paths->Resolve("Scratch/data").generic_u8string();
    const std::string physical(reinterpret_cast<const char*>(location.data()), location.size());
    EXPECT(vfs->MountPhysical("/Data", physical).IsValid());
    EXPECT(vfs->WriteFile("/Data/test.txt", std::as_bytes(std::span(text))));
    EXPECT(fs::exists(paths->Resolve("Scratch/data/test.txt")));

    EXPECT(!manager.Uninstall("Paths")); // Config still depends on Paths.
    log.Reset();
    EXPECT(manager.Uninstall("Log"));   // VFS diagnostics are optional.
    EXPECT(!registry.Acquire<ILog>());
    std::string read;
    EXPECT(vfs->ReadTextFile("/Data/test.txt", read) && read == text);
    EXPECT(vfs->Unmount(mount));
    vfs.Reset();
    EXPECT(manager.Uninstall("VFS"));   // Config only borrowed VFS for the read.
    EXPECT(config->GetString("Input", "Source") == "Memory");
    EXPECT(config->LoadFile("data/test.txt"));
    return true;
}
} // namespace

int main()
{
    const auto directory = fs::current_path();
    const auto temp = directory /
        ("MahoCommon-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    if (!fs::create_directory(temp))
        return 1;
    fs::current_path(temp);
    FServiceRegistry registry;
    FModuleManager manager(registry);
    const bool passed = Exercise(manager, registry, directory);
    const auto stopped = manager.UninstallAll();
    fs::current_path(directory);
    fs::remove_all(temp);
    return passed && stopped && registry.Count() == 0 ? 0 : 1;
}
