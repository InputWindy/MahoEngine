#include "../PathsInternal.h"
#import <Foundation/Foundation.h>

namespace Maho::HAL
{
namespace
{
std::filesystem::path FilePath(NSURL* url, std::error_code& ec)
{
    const char* path = [url isFileURL] ? url.fileSystemRepresentation : nullptr;
    if (!path || path[0] != '/')
    {
        ec = std::make_error_code(std::errc::no_such_file_or_directory);
        return {};
    }
    ec.clear();
    return path;
}
} // namespace

std::filesystem::path GetExecutablePath(std::error_code& ec)
{
    @autoreleasepool {
        return FilePath(NSBundle.mainBundle.executableURL, ec);
    }
}

std::filesystem::path Detail::GetApplicationRoot(EApplicationDirectory kind, std::error_code& ec)
{
    @autoreleasepool {
        const NSSearchPathDirectory location = kind == EApplicationDirectory::Cache
            ? NSCachesDirectory : NSApplicationSupportDirectory;
        auto* urls = [NSFileManager.defaultManager URLsForDirectory:location inDomains:NSUserDomainMask];
        return FilePath(urls.firstObject, ec);
    }
}
} // namespace Maho::HAL
