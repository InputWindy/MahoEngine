#include <Core/HAL/Paths.h>
#if MAHO_PLATFORM_LINUX
#  include <Core/HAL/Environment.h>
#endif
#include <array>
#include <chrono>
#include <cstdio>
#include <string>

#define EXPECT(expr) do { if (!(expr)) { std::fprintf(stderr, "Line %d: %s\n", __LINE__, #expr); return 1; } } while (false)

int main()
{
    namespace fs = std::filesystem;
    using namespace Maho::HAL;
    using enum EApplicationDirectory;

    const auto invalid = std::make_error_code(std::errc::invalid_argument);
    std::error_code ec = invalid;
    const auto exe = GetExecutablePath(ec);
    EXPECT(!ec && exe.is_absolute() && fs::is_regular_file(exe, ec));
    for (std::string_view id : {"", ".", "..", "../app", "/abs", "x/y", "x\\y", "C:x",
                                "app.", "app..id", "Aux.bin", "nul", "Com1.txt", "LPT9"})
    {
        ec.clear();
        EXPECT(GetApplicationDirectory(Data, id, ec).empty() && ec == invalid);
    }
    EXPECT(GetApplicationDirectory(Data, std::string_view("a\0b", 3), ec).empty() && ec == invalid);
    EXPECT(GetApplicationDirectory(static_cast<EApplicationDirectory>(99), "valid", ec).empty() && ec == invalid);

    const auto id = "org.maho.path-test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
#if MAHO_PLATFORM_LINUX
    // Set only this short-lived test process's environment. Do not touch the filesystem.
    EXPECT(SetEnv("HOME", "/tmp/maho-hal-home", ec));
    EXPECT(SetEnv("XDG_DATA_HOME", "/tmp/maho-hal-data", ec));
    EXPECT(SetEnv("XDG_CACHE_HOME", "relative-cache", ec));
    EXPECT(UnsetEnv("XDG_CONFIG_HOME", ec));
#endif
    const auto query = [&](EApplicationDirectory kind) {
        ec = invalid;
        return GetApplicationDirectory(kind, id, ec);
    };
    const auto data = query(Data);
    EXPECT(!ec && data.is_absolute());
    const auto cache = query(Cache);
    EXPECT(!ec && cache.is_absolute());
    const auto config = query(Config);
    EXPECT(!ec && config.is_absolute());
    EXPECT(data != cache && cache != config && data != config);
    for (const auto& path : std::array{data, cache, config})
    {
        EXPECT(path.filename() == id || path.parent_path().filename() == id);
        EXPECT(!fs::exists(path, ec) && !ec);
    }
#if MAHO_PLATFORM_LINUX
    EXPECT(data == fs::path("/tmp/maho-hal-data") / id);
    EXPECT(cache == fs::path("/tmp/maho-hal-home/.cache") / id);
    EXPECT(config == fs::path("/tmp/maho-hal-home/.config") / id);
#endif
    return 0;
}
