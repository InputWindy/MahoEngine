# HAL 路径定位

`<Core/HAL/Paths.h>` 提供两个 C++20 标准库未统一的查询。查询成功后返回绝对的 `std::filesystem::path` 并清空 `ec`。失败返回空路径并设置 `ec`，调用者应先检查错误，避免把空路径拼成相对路径。

```cpp
std::error_code ec;
auto executable = Maho::HAL::GetExecutablePath(ec);
if (ec)
    return 1;
auto data = Maho::HAL::GetApplicationDirectory(
    Maho::HAL::EApplicationDirectory::Data, "org.maho.minimalapp", ec);
if (ec)
    return 2;
std::filesystem::create_directories(data, ec);
if (ec)
    return 3;
```

## 可执行文件

`GetExecutablePath` 查找当前宿主程序的映像。Windows 调用 [GetModuleFileNameW](https://learn.microsoft.com/en-us/windows/win32/api/libloaderapi/nf-libloaderapi-getmodulefilenamew)，Linux 和 Android 用 `std::filesystem::read_symlink` 读取 `/proc/self/exe`，Apple 平台使用 [主 Bundle 的 executableURL](https://developer.apple.com/documentation/foundation/bundle/executableurl)。

Android 的宿主映像通常是系统进程程序。读取 APK 内的资源请使用 `AAssetManager`，Apple 包内资源使用 Bundle 接口。查询工作目录与临时目录时，直接使用 `std::filesystem::current_path` 和 `std::filesystem::temp_directory_path`。

## 用户目录

`GetApplicationDirectory` 只定位路径。表中的 `<id>` 是应用标识。需要新建目录时由应用调用 `std::filesystem::create_directories`。缓存数据应允许随时丢失。

| 平台 | Data | Cache | Config |
|---|---|---|---|
| Windows | `LocalAppData/<id>/Data` | `LocalAppData/<id>/Cache` | `LocalAppData/<id>/Config` |
| Linux | `XDG_DATA_HOME/<id>` | `XDG_CACHE_HOME/<id>` | `XDG_CONFIG_HOME/<id>` |
| macOS、iOS | `Application Support/<id>/Data` | `Caches/<id>` | `Application Support/<id>/Config` |
| Android | `internalDataPath/<id>/Data` | `getCacheDir()/<id>` | `internalDataPath/<id>/Config` |

- Windows 使用当前用户的 [Known Folder](https://learn.microsoft.com/en-us/windows/win32/api/shlobj_core/nf-shlobj_core-shgetknownfolderpath)。Apple 使用 Foundation 返回的 [用户域目录](https://developer.apple.com/documentation/foundation/filemanager/urls%28for%3Ain%3A%29)，由系统决定容器位置。
- Linux 遵循 [XDG 规范](https://specifications.freedesktop.org/basedir/latest/)。未设置、空值或相对路径分别回退到 `$HOME/.local/share`、`$HOME/.cache`、`$HOME/.config`。无有效 `HOME` 时查询本机用户记录。避免并发修改环境变量。
- Android Runtime 在 `MahoMain` 前复制 NativeActivity 提供的私有目录路径并查询系统 [getCacheDir()](https://developer.android.com/reference/android/content/Context#getCacheDir())。Core 保留路径值，不持有 Activity 或 JNI 引用。系统可能自行准备缓存根目录。无法取得相应根目录时，查询报错。
- 标识使用 1 至 255 个 ASCII 字符，可含字母、数字、连字符、下划线及分隔用的点。首尾点、连续点、路径分隔符、内嵌 NUL 和 Windows 保留设备名会返回 `invalid_argument`。路径定位不检查磁盘上已有符号链接的目标，也不负责路径挂载、别名或资源搜索。
