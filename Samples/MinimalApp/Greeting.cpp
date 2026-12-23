// Example-only resource access; no Paths, Task or VFS dependency.
#include <Core/Base/Platform.h>
#include <string>
#if MAHO_PLATFORM_ANDROID
#  include <Runtime/Platform/AndroidEntryPoint.h>
#  include <memory>
#else
#  include <filesystem>
#  include <fstream>
#  if MAHO_PLATFORM_WINDOWS || MAHO_PLATFORM_LINUX
#    include <Core/HAL/Paths.h>
#  elif MAHO_PLATFORM_MACOS || MAHO_PLATFORM_IOS
#    include <CoreFoundation/CoreFoundation.h>
#    include <limits.h>
#  endif
#endif

std::string ReadGreeting()
{
    std::string result;
#if MAHO_PLATFORM_ANDROID
    auto* manager = Maho::GetAndroidAssetManager();
    if (!manager)
        return {};
    std::unique_ptr<AAsset, decltype(&AAsset_close)> file(
        AAssetManager_open(manager, "hello.txt", AASSET_MODE_BUFFER), AAsset_close);
    if (file)
    {
        const auto* bytes = static_cast<const char*>(AAsset_getBuffer(file.get()));
        if (bytes)
            result.assign(bytes, static_cast<std::size_t>(AAsset_getLength(file.get())));
    }
#else
    namespace fs = std::filesystem;
    fs::path path;
#  if MAHO_PLATFORM_WINDOWS || MAHO_PLATFORM_LINUX
    std::error_code error;
    const auto exe = Maho::HAL::GetExecutablePath(error);
    if (error)
        return {};
    path = exe.parent_path() / "Assets" / "hello.txt";
#  else
    const auto url = CFBundleCopyResourceURL(CFBundleGetMainBundle(), CFSTR("hello"),
                                              CFSTR("txt"), CFSTR("Assets"));
    if (!url)
        return {};
    UInt8 buffer[PATH_MAX]{};
    const bool ok = CFURLGetFileSystemRepresentation(url, true, buffer, sizeof buffer);
    CFRelease(url);
    if (!ok)
        return {};
    path = reinterpret_cast<const char*>(buffer);
#  endif
    std::ifstream file(path, std::ios::binary);
    std::getline(file, result);
#endif
    while (!result.empty() && (result.back() == '\r' || result.back() == '\n'))
        result.pop_back();
    return result;
}
