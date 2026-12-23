#include <Core/HAL/Debug.h>
#include <Core/HAL/DynamicLibrary.h>
#include <Core/HAL/Paths.h>
#include <bit>
#include <cstdio>
#include <utility>

using namespace Maho::HAL;
#define EXPECT(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "Line %d: %s (%s)\n", __LINE__, #expr, ec.message().c_str()); \
    return 1; } } while (false)

int main()
{
    std::error_code ec;
    (void)IsDebuggerAttached(); // Never trap a debugger running the test suite.
    const auto host = GetExecutablePath(ec);
    EXPECT(!ec && host.is_absolute());
    FDynamicLibrary library;
#if MAHO_MODULAR
    const auto image = host.parent_path() / MAHO_HAL_TEST_LIBRARY;
    EXPECT(!library.Open(image.filename(), ec) && ec == std::errc::invalid_argument);
    EXPECT(!library.Open(host / "missing", ec) && ec);
    EXPECT(!library.FindSymbol("unknown", ec) && ec == std::errc::bad_file_descriptor);
    EXPECT(library.Open(image, ec) && !ec);
    EXPECT(!library.Open(image, ec) && ec == std::errc::device_or_resource_busy);
    auto owner = std::move(library);
    EXPECT(owner.IsOpen() && !library.IsOpen());
    EXPECT(!owner.FindSymbol("missing", ec) && ec);
    EXPECT(!owner.FindSymbol(std::string_view("a\0b", 3), ec) && ec == std::errc::invalid_argument);
    const auto address = owner.FindSymbol("MahoHALFixture", ec);
    EXPECT(!ec && address && std::bit_cast<int (*)()>(address)() == 42);
    owner.Close();
    owner.Close();
    EXPECT(!owner.IsOpen() && owner.Open(image, ec));
#else
    EXPECT(!library.Open(host, ec) && ec == std::errc::not_supported);
    EXPECT(!library.FindSymbol("MahoHALFixture", ec) && ec == std::errc::not_supported);
#endif
    return 0;
}
