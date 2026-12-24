# MahoEngine · Phase 2.2

Maho 是一个 C++20 应用程序框架。项目继承 `Maho::FEngineBase`，通过 `MAHO_IMPLEMENT_ENGINE` 绑定应用类型。CMake 负责选择 Windows、macOS、Linux、Android 或 iOS 的原生入口，编译并打包应用。

**Phase 2.2 的 Core（含 HAL）和 Runtime 已全部冻结。** 当前范围见[协作准则](AGENTS.md)和[窗口与输入能力清单](Docs/HAL-WindowInput.md)。`FEngineBase` 内置 [Runtime/Async](Docs/Async.md)，统一管理工作线程、专用线程和应用插件的生命周期。原基线的独立审查、回归结果和各平台待验项见[五端验收记录](Docs/EngineAcceptance.md)。

**Common 的八个插件已冻结**，应用仍可按需选用或零插件运行。参见[接口与依赖](Plugins/Common/README.md)和[冻结验收记录](Docs/CommonAcceptance.md)。

**[Window 和 Input](Docs/WindowInput.md) 已作为通用应用插件冻结。** 桌面与移动应用、编辑器、工具和 2D、3D 引擎可独立选用。Window 处理窗口状态、原生事件和[跨帧呈现目标](Docs/WindowSurface.md)，Input 支持多消费者快照、动作映射和无窗口回放。

图形模块的下一阶段工作见 [RHI 与 RDG 迁移交接](Docs/RenderingHandoff.md)，其中列出 Maho2 源码依据、四类绘制需求和待确认事项。

[HAL](Docs/HAL.md) 随 Core 编译，提供动态库、调试与诊断、系统与线程、应用目录、子进程、环境变量修改、内存映射、目录变化监听及按需启用的[窗口与输入](Docs/HAL-WindowInput.md)。可按需包含 `<Core/HAL/...>` 或统一包含 `<Maho.h>`。Linux 构建需系统 X11、XInput2 和 XRandR 开发包，支持 X11 与 XWayland。`FWindowSystem` 负责显示、输入法和原始窗口事件，`FInputDevices` 负责手柄、运动传感器和振动。Android、iOS 继续使用系统托管窗口，见[移动端窗口与输入](Docs/HAL-MobileGaps.md)。

[Phase 2.1 的 Android Runtime](Docs/Android.md) 支持 API 26 起的设备。NDK App Glue 持续处理系统事件，应用在 `OnRun()` 中自行安排短任务或常驻循环。窗口、焦点、内存压力、状态恢复和退出接口见 [AndroidLifecycle.h](Engine/Runtime/Public/Runtime/Platform/AndroidLifecycle.h)。

[Phase 2.2 的 iOS Runtime](Docs/Apple.md#ios) 支持 iOS 15.0 起的真机与模拟器。每个进程运行一次 `MahoMain`，可在窗口连接前启动。应用通过 [IOSLifecycle.h](Engine/Runtime/Public/Runtime/Platform/IOSLifecycle.h) 处理场景事件、访问主线程窗口、发布或恢复快照，以及协作停止。

## 在 Windows 上运行示例

从仓库根目录执行。需要 Visual Studio 2022 的 C++ 桌面开发工具、Windows SDK 和 CMake 3.30+。仅编译、测试时可以跳过 WiX。

```powershell
cmake --preset windows-development
cmake --build --preset windows-development
ctest --preset windows-development
.\Binaries\Windows\x64\Development\MinimalApp.exe "中文 参数"
```

示例从应用随附的 `Assets/hello.txt` 读取问候语，并输出命令行参数。找不到资源时返回 2。资源定位示例在 [Greeting.cpp](Samples/MinimalApp/Greeting.cpp)。

安装 [CPack 所用的 WiX 4 和 UI 扩展](https://cmake.org/cmake/help/latest/cpack_gen/wix.html) 后，可用以下命令一次完成配置、构建、测试和打包。

```powershell
cmake --workflow --preset windows-development
cmake --workflow --preset windows-shipping
```

若机器没有 WiX，可用 .NET SDK 9+ 在仓库的构建目录安装。已有可用的 WiX 4 时跳过此步。

```powershell
$env:WIX_EXTENSIONS = Join-Path $PWD.Path 'Build/tools'
dotnet tool install wix --tool-path Build/tools/wix4 --version 4.0.6 --allow-roll-forward
& .\Build\tools\wix4\wix.exe extension add --global WixToolset.UI.wixext/4.0.6
```

## 写自己的应用

创建一个项目目录，例如仓库旁的 `Hello`。下面两个文件即可启动一个应用。完整的资源示例见 [Samples/MinimalApp](Samples/MinimalApp/)。

**Main.cpp**

```cpp
#include <EntryPoint.h>

class FHello final : public Maho::FEngineBase
{
    int OnRun() override { return 0; }
};

MAHO_IMPLEMENT_ENGINE(FHello)
```

**CMakeLists.txt**

```cmake
maho_add_application(NAME Hello SOURCES Main.cpp)
```

在 Maho 根目录指定项目目录。需要资源时给 `maho_add_application` 增加 `ASSETS Assets`，发布前用 `IDENTIFIER com.example.hello` 指定自己的应用标识。

```powershell
cmake --preset windows-development -DMAHO_APPLICATION_DIR=../Hello
cmake --workflow --preset windows-development
```

每个预设有独立的 CMake 缓存。切回示例时运行 `cmake --preset windows-development -DMAHO_APPLICATION_DIR=`。一次配置只选择一个待打包应用。只构建框架时将 `MAHO_BUILD_SAMPLES` 和 `BUILD_TESTING` 设为 `OFF`，然后单独执行构建步骤。

- 每个应用只在一个源文件的全局作用域使用一次 `MAHO_IMPLEMENT_ENGINE`。迁移旧项目时移除手写的 `MahoMain`，由 Runtime 为每次入口调用创建一个派生类实例。
- [FEngineBase](Engine/Runtime/Public/Runtime/EngineBase.h) 依次调用 `OnParseCommandLine(int argc, const char* const* argv)`、`OnStartup()`、`OnRun()`、`OnShutdown()`。四个回调都可按需重写。Windows 将参数转为 UTF-8。项目可继承空的 `Maho::FEngineConfig` 并自行保存解析结果。
- 参数解析成功后，基座创建线程池并按构建清单启动插件，再调用 `OnStartup()`。零插件项目也可以用 `TaskSystem().Advance(frame)` 推进帧，用 `AddTask` 声明读写依赖。业务对象可持有 `FThreadedServer` 在专用线程执行工作，通过 `TMailbox<T>` 在指定时机移交数据。
- 项目启动成功后只调用一次 `OnRun()`，默认返回 0。返回或抛出异常后，基座关闭项目投递、排空任务，再调用一次 `OnShutdown()`。项目启动失败也会排空已提交任务，跳过 `OnShutdown()`。派生对象释放后由基座逆序卸载插件并回收线程。
- `<Maho.h>` 汇总 Core 的公共接口。需要使用诊断、模块或服务时显式包含它。普通源文件可按需包含 `<Core/...>`。
- `Maho::Runtime` 和 Core 采用相同的链接模式。桌面 Development 中宿主和插件共享同一份调度代码，Shipping 与移动端静态链接。各平台的入口随应用编译，应用自行决定主循环。
- Windows 和 Linux 的 `Binaries/.../Assets` 是构建输出。更换项目或移除资源时，旧条目会移到对应构建目录的 `previous-assets-*` 中。应用存档请使用[应用数据目录](Docs/HAL-Paths.md)。
- 正常退出时桌面端使用 `OnRun()` 的返回值作为进程退出码。Android 在每个 Activity 首次恢复时启动独立的应用线程，常驻应用收到退出请求后应及时返回。iOS 在后台队列调用一次入口，UIKit 继续管理主线程和窗口。移动端返回值记入设备日志。

## 五个平台

使用 `cmake --workflow --preset <平台>-<配置>`。配置名用 `development` 或 `shipping`，`cmake --workflow --list-presets` 可列出五端打包工作流和两种 iOS 模拟器构建工作流。桌面工作流包含 CTest。移动端另有 [Android](Docs/Android.md) 和 [iOS](Tests/E2E/IOSLifecycle/README.md) 设备验收。最低 CMake 版本为 3.25，Windows 打包要求 3.30+。

| 平台 | 构建环境 | 包和默认签名状态 |
|---|---|---|
| `windows` | VS 2022、Windows SDK、WiX 4 和 UI 扩展 | x64 MSI 和便携 ZIP。无证书时 MSI 标注 unsigned |
| `linux` | Debian 或 Ubuntu、支持 C++20 的编译器、Ninja、dpkg-dev | DEB 和 tar.gz。缺少 GPG 身份时标注 unsigned |
| `macos` | macOS、Xcode，目标 macOS 13+ | 本机架构的 APP 和 DMG。无 Developer ID 时应用仅做本机签名 |
| `android` | JDK 17、Android SDK、NDK、Ninja，详见 [Android 指南](Docs/Android.md) | ARM64 APK。开发版自动调试签名，未签名发布版仅供检查 |
| `ios` | macOS、Xcode，目标 iOS 15.0+ ARM64 真机，详见 [Apple 指南](Docs/Apple.md) | 无凭据可编译 APP，生成 IPA 需要已配置签名和已注册设备。`ios-simulator` 工作流单独生成模拟器 APP |

`Build/<预设>/` 保存中间文件。程序位于 `Binaries/<平台>/<架构>/<配置>/`，安装包位于 `Packages/<平台>/<架构>/<配置>/`。三者都被 Git 忽略。Windows、Linux 的开发版安装目录附带 `-Development`，避免覆盖发布版。应用资源保持相对目录结构，打包范围限于应用、所选模块、资源和许可文件。

Linux 动态模块和宿主应共用同一份 C++ 运行库。请在 Linux 上使用 CPack 生成 tar.gz，本轮验证中 Windows 交叉打包丢失了 Linux 可执行权限。

### 发布签名

建议正式打包时开启 `MAHO_REQUIRE_SIGNING`，缺少签名条件时构建会失败。此选项会保留在对应预设的缓存中。签名凭据通过构建机环境和系统证书库提供。

```sh
cmake --preset windows-shipping -DMAHO_REQUIRE_SIGNING=ON
cmake --workflow --preset windows-shipping
```

- Windows 通过 `MAHO_WINDOWS_CERT_SHA1` 选择已安装证书，要求能从 PATH 找到 `signtool`。可用 `MAHO_WINDOWS_TIMESTAMP_URL` 设置时间戳服务。签名覆盖 MSI，便携 ZIP 不签名。
- Linux 通过 `MAHO_LINUX_SIGNING_KEY` 选择 GPG 密钥，为 DEB 和 tar.gz 生成并验证分离签名 `.asc`。
- [Android 签名](Docs/Android.md) 使用发布密钥库。[Apple 签名](Docs/Apple.md) 使用钥匙串身份和 iOS 描述文件。macOS 公证与应用商店提交需另外处理。

### 一次触发五端构建

[GitHub Actions 工作流](.github/workflows/phase1.yml) 仅支持手动触发。从 Run workflow 选择配置，五个任务分别调用相同的 CMake 预设。Shipping 强制签名。默认将文件保留在构建机，勾选 `collect` 后会把安装包上传为该次运行的附件。

构建机需预装对应工具链，并给受信的自托管 runner 添加 `maho-windows`、`maho-linux`、`maho-macos`、`maho-android` 或 `maho-ios` 标签。在执行任务前配置该模式对应的凭据，尤其是 iOS 的开发或 Ad Hoc 描述文件。

## Core 与模块边界

| 能力 | Development | Shipping |
|---|---|---|
| 桌面 Core、Runtime 和插件 | 默认动态链接 | 默认静态链接 |
| Android 与 iOS Core、Runtime 和插件 | 静态链接 | 静态链接 |
| `MAHO_CHECK`、`MAHO_CHECKF` | 失败时报告并终止 | 不求值 |
| `MAHO_ENSURE`、`MAHO_ENSURE_BREAK` | 每个调用点只报告首次失败 | 不求值 |
| `MAHO_VERIFY` | 求值一次，失败终止 | 求值一次，失败终止 |

- `MAHO_PLATFORM_WINDOWS/MACOS/LINUX/ANDROID/IOS` 分别表示五个平台。用 `#if MAHO_PLATFORM_WINDOWS` 等判断。配置使用 `MAHO_BUILD_DEVELOPMENT` 和 `MAHO_BUILD_SHIPPING`。这些宏的值为 0 或 1。
- `FMemory` 默认使用标准 C++ 分配和释放。项目通过 `MAHO_MALLOC_SOURCE` 在构建时替换后端。释放时须传回原始指针、字节数和对齐值。
- 模块 ABI 已升级为 **2**，所有模块须重新编译。服务查询改用 `Acquire<T>()`。宿主在管理器析构前须完成安全卸载。构建选择、迁移要求、停止和回滚流程见 [模块与服务](Docs/Modules.md)。
- [Common 插件](Plugins/Common/README.md) 提供 Log、Paths、Config、VFS、Name、Reflect、Archive 和 Transaction，按宿主清单选用。文件变化监听直接使用 [Core HAL 的 FDirectoryWatcher](Docs/HAL.md#文件变化监听)。
- [Core 单元测试](Engine/Core/Tests/) 和 [Runtime 单元测试](Engine/Runtime/Tests/) 跟随模块。根目录 [Tests](Tests/) 包含跨模块集成测试和示例资源测试。冻结后的日常开发默认在 Windows 上验证 Development 与 Shipping，继续保持五端兼容。

### 断言与错误处理

静态断言直接使用 C++ 原生 `static_assert`，两种配置都会在编译期检查。以下诊断头文件可按需独立包含，也可通过 `<Maho.h>` 一并引入。

- `<Core/Diagnostics/Assertion.h>` 提供上表的五个运行时断言宏和 `Maho::ReportEnsureBreak()`。带副作用的操作应放在普通语句或 `MAHO_VERIFY` 中。
- `<Core/Diagnostics/Exception.h>` 提供 `Maho::InstallFatalHandlers()`，应用可调用它来接管 `std::terminate`。
- `<Core/Diagnostics/Fatal.h>` 提供 `Maho::ReportError()` 和 `Maho::ReportFatal()`，后者报告错误后终止进程。可通过 `Maho::SetErrorSink()` 注册错误回调。

## 来源与协作

Core 的模块接口和诊断约定沿用 [Maho2](https://github.com/InputWindy/Maho2) 的设计。Runtime 的任务系统、专用线程和消息容器移植自 [Maho2 的固定版本](https://github.com/InputWindy/Maho2/tree/73e19235e3582d60f33721dd2b0cdc250f52cec6/Engine/Core/Public/Core/Task)。复用部分保留 [Maho2 MIT 许可](LICENSE.Maho2.txt)。

后续功能只使用 Maho 已有的公共基础能力和标准 C++ 库。能力不足时立即停止相关开发并主动报告，具体以 [AGENTS.md](AGENTS.md) 的 R0 和 R1 为准。
