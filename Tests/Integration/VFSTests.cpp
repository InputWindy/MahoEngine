#include <MahoPlugins.h>
#include <VFS/IVFS.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <future>
#include <utility>

namespace
{
using namespace Maho;
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using FBytes = std::vector<std::byte>;
#define EXPECT(expr) do { if (!(expr)) { std::fprintf(stderr, "VFS %d: %s\n", __LINE__, #expr); return false; } } while (false)

FBytes Bytes(std::string_view text)
{
    const auto data = std::as_bytes(std::span(text.data(), text.size()));
    return {data.begin(), data.end()};
}

std::string Utf8(const fs::path& path)
{
    const auto text = path.u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

struct FTestDirectory
{
    fs::path Root;
    bool Create()
    {
        const auto id = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto path = fs::current_path() / ("MahoVFS-" + std::to_string(id));
        if (!fs::create_directory(path))
            return false;
        Root = path;
        return true;
    }

    ~FTestDirectory()
    {
        if (!Root.empty())
        {
            std::error_code ec;
            fs::remove_all(Root, ec);
        }
    }
};

bool CheckMounts(IVirtualFileSystem& vfs, const fs::path& root)
{
    const auto dir = Utf8(root / u8"数据");
    const auto disk = vfs.MountPhysical("/data", dir);
    EXPECT(disk.IsValid() && vfs.GetMountCount() == 1);
    EXPECT(vfs.WriteFile("/data/子目录/文件", Bytes("plain")));
    EXPECT(fs::file_size(root / u8"数据/子目录/文件") == 5);
    EXPECT(!vfs.WriteFile("/data/../outside", Bytes("wrong")) && !fs::exists(root / "outside"));
    EXPECT(!vfs.MountMemory("/../bad").IsValid());
    EXPECT(!vfs.MountBackend("/bad", nullptr).IsValid());
    EXPECT(!vfs.WriteFile("/database/other", {}));
    EXPECT(!vfs.WriteFile("data/./bad", {}) && !vfs.WriteFile("data/C:bad", {}));
    EXPECT(!vfs.WriteFile(std::string_view("/data/a\0b", 9), {}));
    FBytes bytes;
    EXPECT(vfs.ReadFileRange("/data/子目录/文件", 3, 10, bytes) && bytes == Bytes("in"));
    EXPECT(vfs.ReadFileRange("/data/子目录/文件", 5, 2, bytes) && bytes.empty());
    EXPECT(!vfs.ReadFileRange("/data/子目录/文件", 6, 1, bytes) && bytes.empty());
    EXPECT(vfs.MountPhysical("/readonly", dir, 0, true).IsValid());
    EXPECT(vfs.Exists("/readonly/子目录/文件") && !vfs.DeleteFile("/readonly/子目录/文件"));
    EXPECT(!vfs.WriteFile("/readonly/new", {}));

    const auto memory = vfs.MountMemory("/data", 3);
    EXPECT(memory.IsValid() && vfs.WriteFile("data\\子目录//文件", Bytes("overlay")));
    EXPECT(vfs.WriteFile("/data/top", {}));
    std::string text;
    EXPECT(vfs.ReadTextFile("/data/top", text) && text.empty());
    EXPECT(vfs.ReadFileRange("/data/子目录/文件", 1, 4, bytes) && bytes == Bytes("verl"));
    auto later = vfs.MountMemory("/data", 3);
    EXPECT(later.IsValid() && vfs.WriteFile("/data/子目录/文件", Bytes("last")));
    EXPECT(vfs.ReadTextFile("/data/子目录/文件", text) && text == "last");
    EXPECT(vfs.Unmount(later) && !vfs.Unmount(later));
    EXPECT(vfs.ReadTextFile("/data/子目录/文件", text) && text == "overlay");
    std::vector<FVFSFileInfo> listing;
    vfs.EnumerateFiles("/", false, listing);
    EXPECT(listing.empty());
    vfs.EnumerateFiles("/data", false, listing);
    EXPECT(listing.size() == 1 && listing[0].VirtualPath == "/data/top");
    vfs.EnumerateFiles("/", true, listing);
    EXPECT(listing.size() == 3 && listing[1].VirtualPath == "/data/子目录/文件");
    EXPECT(listing[1].Priority == 3 && listing[1].SourceType == EVFSMountType::Memory);
    EXPECT(vfs.DeleteFile("/data/子目录/文件"));
    EXPECT(vfs.ReadTextFile("/data/子目录/文件", text) && text == "plain");
    EXPECT(vfs.DeleteFile("/data/子目录/文件") && !vfs.Exists("/readonly/子目录/文件"));
    vfs.UnmountAll();
    return vfs.GetMountCount() == 0;
}

bool CheckArchive(IVirtualFileSystem& vfs, const fs::path& root)
{
    const auto archive = Utf8(root / u8"包/内容.mpak");
    FBytes image, payload;
    const FVFSPakEntryInput entries[] = {{"sub/item", Bytes("packed")}, {"empty", {}}};
    const FVFSPakEntryInput duplicates[] = {{"a/b", {}}, {"a\\b", {}}};
    const FVFSPakEntryInput unsafe[] = {{"../bad", {}}};
    EXPECT(!vfs.BuildPakBytes({}, image) && !vfs.BuildPakBytes(duplicates, image));
    EXPECT(!vfs.BuildPakBytes(unsafe, image));
    EXPECT(vfs.BuildPakBytes(entries, image) && image.size() > 32);
    EXPECT(vfs.BuildPakFile(archive, entries));
    EXPECT(vfs.MountPak("/disk", archive).IsValid());
    EXPECT(vfs.MountMemory("/image").IsValid());
    EXPECT(vfs.WriteFile("/image/sub/item", Bytes("loose")));
    const auto patch = vfs.MountPakFromBytes("/image", image, 10);
    EXPECT(patch.IsValid());
    for (const auto* file : {"/image/sub/item", "/disk/sub/item"})
    {
        FVFSFileInfo info;
        EXPECT(vfs.GetFileInfo(file, info) && info.bReadOnly && info.SizeBytes == 6);
        EXPECT(info.SourceType == EVFSMountType::Pak);
        EXPECT(vfs.ReadFile(file, payload) && payload == Bytes("packed"));
        EXPECT(vfs.ReadFileRange(file, 2, 2, payload) && payload == Bytes("ck"));
    }
    EXPECT(vfs.ReadFile("/disk/empty", payload) && payload.empty());
    EXPECT(!vfs.WriteFile("/disk/sub/item", {}) && !vfs.DeleteFile("/disk/sub/item"));
    EXPECT(vfs.Unmount(patch) && vfs.ReadFile("/image/sub/item", payload) && payload == Bytes("loose"));

    image[32] ^= std::byte{1};
    EXPECT(vfs.MountPakFromBytes("/damaged", image).IsValid());
    EXPECT(!vfs.ReadFile("/damaged/sub/item", payload) && payload.empty());
    EXPECT(!vfs.ReadFileRange("/damaged/sub/item", 0, 6, payload) && payload.empty());
    image.pop_back();
    EXPECT(!vfs.MountPakFromBytes("/invalid", image).IsValid());
    image[0] = std::byte{};
    EXPECT(!vfs.MountPakFromBytes("/invalid", image).IsValid());
    vfs.UnmountAll();
    return true;
}

// Resident host code. A caller that has already taken a mount snapshot
// stays inside Exists until the host removes this mount.
struct FBackend final : IVFSBackend
{
    mutable std::promise<void> Entered;
    std::shared_future<void> Release;
    EVFSMountType GetBackendType() const noexcept override { return EVFSMountType::Custom; }
    bool IsReadOnly() const noexcept override { return true; }
    bool Exists(std::string_view path) const override
    {
        if (path != "item")
            return false;
        Entered.set_value();
        Release.wait();
        return true;
    }
    bool ReadFile(std::string_view, FBytes&) const override { return false; }
    bool ReadFileRange(std::string_view, std::uint64_t, std::size_t, FBytes&) const override { return false; }
    bool WriteFile(std::string_view, std::span<const std::byte>) override { return false; }
    bool DeleteFile(std::string_view) override { return false; }
    bool GetFileSize(std::string_view, std::uint64_t&) const override { return false; }
    void EnumerateFiles(std::string_view, bool, std::vector<std::string>&) const override {}
};

bool CheckUnmount(FModuleManager& manager, TServiceLease<IVirtualFileSystem>& vfs)
{
    auto backend = std::make_shared<FBackend>();
    std::weak_ptr<FBackend> observer = backend;
    std::promise<void> release;
    backend->Release = release.get_future();
    auto entered = backend->Entered.get_future();
    const auto mounted = vfs->MountBackend("/custom", std::move(backend));
    EXPECT(mounted.IsValid() && vfs->MountMemory("/").IsValid());
    EXPECT(vfs->WriteFile("/saved", Bytes("live")));
    auto read = std::async(std::launch::async, [service = GetVFS()] {
        return service && service->Exists("/custom/item");
    });
    const bool active = entered.wait_for(5s) == std::future_status::ready;
    const bool removed = vfs->Unmount(mounted) && !observer.expired();
    release.set_value();
    EXPECT(read.get() && active && removed && observer.expired());
    EXPECT(!vfs->Exists("/custom/item"));
    EXPECT(manager.BeginUninstall("VFS").IsPending());
    EXPECT(!GetVFS() && manager.WaitFor(0ms).TimedOut);
    std::string text;
    EXPECT(vfs->ReadTextFile("/saved", text) && text == "live");
    EXPECT(!vfs->MountMemory("/new").IsValid() && !vfs->DeleteFile("/saved"));
    vfs.Reset();
    return bool(manager.Wait());
}
} // namespace

int main()
{
    FTestDirectory dir;
    if (!dir.Create())
        return 1;
    Maho::FModuleManager manager;
    if (!manager.InstallBatch(Maho::Plugins, fs::current_path()))
        return 2;
    bool passed = false;
    try
    {
        auto vfs = Maho::GetVFS();
        passed = vfs && CheckMounts(*vfs, dir.Root) && CheckArchive(*vfs, dir.Root) && CheckUnmount(manager, vfs);
    }
    catch (...) { std::fprintf(stderr, "VFS test threw\n"); }
    if (manager.GetOperationStatus() == Maho::EModuleOperationStatus::Pending && !manager.Wait())
        return 3;
    return manager.UninstallAll() && passed ? 0 : 4;
}
