#if defined(_MSC_VER)
#  define _CRT_SECURE_NO_WARNINGS // Exercise the standard getenv interface.
#endif
#include <Core/HAL/Environment.h>
#include <Core/HAL/Paths.h>
#include <Core/HAL/Process.h>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <type_traits>
#include <utility>
#if MAHO_PLATFORM_WINDOWS
#  include <windows.h>
#endif

using namespace Maho::HAL;
using namespace std::chrono_literals;
using namespace std::string_view_literals;
static_assert(!std::is_copy_constructible_v<FProcess> && std::is_nothrow_move_constructible_v<FProcess>);

namespace
{
constexpr char Key[] = "MAHO_HAL_PROCESS_TEST_163319";
constexpr std::array Args{"--child"sv, ""sv, "two words"sv, "a\"b"sv, "end \\"sv,
                          "before\\\"quote"sv, "&$|%<>"sv, "中文"sv};

int Child(int argc, char** argv)
{
    const char* value = std::getenv(Key);
    if (!value || value != "from parent"sv)
        return 30;
    if (argc == 2 && argv[1] == "--sleep"sv)
    {
        std::this_thread::sleep_for(5s);
        return 0;
    }
    if (argc != static_cast<int>(Args.size()) + 1)
        return 31;
    for (std::size_t i = 0; i < Args.size(); ++i)
    {
#if MAHO_PLATFORM_WINDOWS
        // A narrow Windows main may see the active ANSI code page.
        if (i + 1 == Args.size())
        {
            if (std::wstring_view(::GetCommandLineW()).find(L"中文") == std::wstring_view::npos)
                return 32;
            continue;
        }
#endif
        if (Args[i] != argv[i + 1])
            return 33;
    }
    return 37;
}
} // namespace

#define EXPECT(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "Line %d failed: %s (%s)\n", __LINE__, #expr, ec.message().c_str()); \
    return 1; } } while (false)

int main(int argc, char* argv[])
{
    if (argc > 1 || std::getenv(Key))
        return Child(argc, argv);

    std::error_code ec;
    const auto exe = GetExecutablePath(ec);
    EXPECT(!ec && exe.is_absolute());
    EXPECT(!SetEnv("bad=key", "value", ec) && ec == std::errc::invalid_argument);
    EXPECT(!UnsetEnv("", ec) && ec == std::errc::invalid_argument);
    EXPECT(!SetEnv(Key, "bad\0value"sv, ec) && ec == std::errc::invalid_argument);
    EXPECT(SetEnv(Key, "first", ec) && !ec);
    EXPECT(std::getenv(Key) && std::getenv(Key) == "first"sv);
#if MAHO_PLATFORM_WINDOWS
    EXPECT(!SetEnv(Key, "", ec) && ec == std::errc::not_supported);
    EXPECT(std::getenv(Key) && std::getenv(Key) == "first"sv);
#else
    EXPECT(SetEnv(Key, "", ec) && std::getenv(Key) && std::getenv(Key) == ""sv);
#endif
    EXPECT(SetEnv(Key, "from parent", ec) && !ec);

    auto invalid = FProcess::Start(exe / "not-a-file", {}, ec);
    EXPECT(ec && !invalid.IsValid());
    EXPECT(!invalid.Wait(ec) && ec == std::errc::invalid_argument);
    EXPECT(!FProcess::Start(exe, std::array{"bad\0argument"sv}, ec).IsValid());
    EXPECT(ec == std::errc::invalid_argument);
    auto child = FProcess::Start(exe, Args, ec);
    EXPECT(!ec && child.IsValid());
    auto owner = std::move(child);
    EXPECT(!child.IsValid() && owner.IsValid());
    EXPECT(owner.WaitFor(10s, ec) == 37u && !ec);
    EXPECT(owner.Wait(ec) == 37u && !ec);

    owner = FProcess::Start(exe, std::array{"--sleep"sv}, ec);
    EXPECT(owner.IsValid() && !ec);
    EXPECT(!owner.WaitFor(-1ms, ec) && ec == std::errc::invalid_argument);
    EXPECT(!owner.WaitFor(2ms, ec) && ec == std::errc::timed_out);
    EXPECT(owner.Terminate(ec) && !ec);
    const auto status = owner.Wait(ec);
    EXPECT(!ec && status && *status != 0);
    EXPECT(owner.Terminate(ec) && !ec);

    EXPECT(UnsetEnv(Key, ec) && !ec && !std::getenv(Key));
    EXPECT(UnsetEnv(Key, ec) && !ec);
    return 0;
}
