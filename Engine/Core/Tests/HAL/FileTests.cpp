#include <Core/HAL/DirectoryWatcher.h>
#include <Core/HAL/MemoryMappedFile.h>

#include <chrono>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>
#include <utility>

namespace fs = std::filesystem;
using namespace Maho::HAL;
using namespace std::chrono_literals;

namespace
{
struct FTestDirectory
{
    fs::path Root;
    fs::path Source;
    fs::path Renamed;

    ~FTestDirectory()
    {
        std::error_code ignored;
        fs::remove(Source, ignored);
        fs::remove(Renamed, ignored);
        fs::remove(Root, ignored);
    }
};

bool Observe(FDirectoryWatcher& watcher, const fs::path& name, EFileChange kind, std::error_code& ec)
{
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    do
    {
        for (const auto& change : watcher.Poll(ec))
            if (!ec && change.Name == name && change.Kind == kind)
                return true;
        if (ec)
            return false;
        std::this_thread::sleep_for(5ms);
    } while (std::chrono::steady_clock::now() < deadline);
    ec = std::make_error_code(std::errc::timed_out);
    return false;
}
} // namespace

#define EXPECT(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "Line %d: %s (%s)\n", __LINE__, #expr, ec.message().c_str()); \
    return 1; } } while (false)

int main()
{
    std::error_code ec;
    const auto dir = fs::current_path() / ("maho-watch-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    EXPECT(fs::create_directory(dir, ec));
    const FTestDirectory tree{dir, dir / u8"测试 data.bin", dir / u8"新 文件.bin"};
    FDirectoryWatcher watcher;
    FMemoryMappedFile file;
    EXPECT(!file.Flush(ec) && ec == std::errc::bad_file_descriptor);
    EXPECT(!file.Open(tree.Source, EMapAccess::ReadOnly, ec) && ec);
    EXPECT(!file.Open(dir, EMapAccess::ReadOnly, ec) && ec);
    EXPECT(!watcher.Open(tree.Source, ec) && ec);
    EXPECT(watcher.Open(dir, ec) && !ec);
    EXPECT(!watcher.Open(dir, ec) && ec == std::errc::device_or_resource_busy);
    auto monitor = std::move(watcher);
    EXPECT(!watcher.IsOpen() && monitor.IsOpen() && monitor.Poll(ec).empty() && !ec);

    EXPECT(std::ofstream(tree.Source, std::ios::binary).good());
    EXPECT(Observe(monitor, tree.Source.filename(), EFileChange::Added, ec));
    EXPECT(file.Open(tree.Source, EMapAccess::ReadWrite, ec) && !ec);
    EXPECT(file.IsOpen() && file.Bytes().empty() && file.Flush(ec));
    file.Close();

    EXPECT((std::ofstream(tree.Source, std::ios::binary) << "abc").good());
    EXPECT(Observe(monitor, tree.Source.filename(), EFileChange::Modified, ec));
    EXPECT(file.Open(tree.Source, EMapAccess::ReadOnly, ec));
    EXPECT(file.WritableBytes().empty() && file.Bytes().size() == 3 && file.Bytes()[1] == std::byte{'b'});
    EXPECT(!file.Open(tree.Source, EMapAccess::ReadWrite, ec) && ec == std::errc::device_or_resource_busy);
    file.Close();
    EXPECT(file.Open(tree.Source, EMapAccess::ReadWrite, ec) && !ec);
    auto owner = std::move(file);
    EXPECT(!file.IsOpen() && owner.WritableBytes().size() == 3);
    owner.WritableBytes()[1] = std::byte{'z'};
    EXPECT(owner.Flush(ec) && !ec);
    owner.Close();
    owner.Close();
    std::string saved;
    std::ifstream(tree.Source, std::ios::binary) >> saved;
    EXPECT(saved == "azc");

    fs::rename(tree.Source, tree.Renamed, ec);
    EXPECT(!ec && Observe(monitor, tree.Renamed.filename(), EFileChange::Added, ec));
    EXPECT(fs::remove(tree.Renamed, ec) && Observe(monitor, tree.Renamed.filename(), EFileChange::Removed, ec));
    monitor.Close();
    EXPECT(monitor.Poll(ec).empty() && ec == std::errc::bad_file_descriptor);
    for (int n = 0; n < 10; ++n)
    {
        EXPECT(monitor.Open(dir, ec) && !ec);
        monitor.Close(); // Also exercise cancellation of an outstanding asynchronous read.
    }
    return 0;
}
