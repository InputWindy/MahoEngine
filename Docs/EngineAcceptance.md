# Engine 功能冻结与五端验收 · Phase 2.2

**Engine 功能已冻结，五端验收仍有待验证项。** 冻结范围为 `Engine/Core` 与 `Engine/Runtime`。2026-12-23 的本地验收已验证 Windows、Linux、Android 程序启动。macOS 和 iOS 的原生编译、链接、签名和运行验收推迟到具备 Mac 和 Xcode 后进行。

构建输入包括 Engine、Samples、Tests、cmake 下的非文档文件，以及根目录的 CMakeLists.txt、CMakePresets.json、LICENSE.Maho2.txt。共 111 个文件。按相对路径排序的 `EngineInputs.sha256` 清单摘要为 `f16ffbcb69b03281b5b3b10f9241d2bcaa425ce5e39d00a0eb65bae162ff6065`。

## 两种构建配置的实测结果

| 平台 | Development | Shipping | 未覆盖范围 |
|---|---|---|---|
| Windows x64 | 动态 Core，CTest 16/16。MSI 管理解包与 ZIP 解压后均成功运行 | 静态 Core，CTest 16/16。两种包均成功运行 | 未做系统级安装、升级、卸载和正式签名。Development 依赖 VC++ 运行库 |
| Linux x64 | 共享 Core，Debian 环境 CTest 16/16。DEB 与 tar.gz 解出运行成功 | 静态 Core，Debian 环境 CTest 16/16。两种包均成功运行 | 交叉编译，未运行完整原生编译工作流、dpkg 自动依赖扫描、系统级安装或 GPG 签名 |
| Android | ARM64 APK 调试签名验证通过。在 API 36 通过 ARM 转译启动，API 26 用 x86_64 启动 | 两个模拟器均使用单独的调试签名副本启动。发布目录保留未签名 APK | 未验证物理设备、16 KiB 内存页设备或正式发布签名 |
| macOS 13+ | ARM64 / x64 目标文件和配置预检通过 | 同左 | 需要真实 Apple SDK、Xcode 链接、CTest、APP 和 DMG 验证 |
| iOS 15.0+ | ARM64 真机、ARM64 / x64 模拟器目标文件和配置预检通过 | 同左 | 需要 Xcode 链接、模拟器运行、签名 IPA、已注册设备验收 |

桌面两端每种配置的 16 项包含诊断、五组 HAL、入口参数和退出码、两个移动生命周期状态测试、模块集成和两项资源测试。桌面生命周期测试不覆盖 UIKit、App Glue 或设备回调。

## 发现与复测

### 桌面资源残留已修复

从外部测试项目将资源目录由包含 `nested/text.txt` 的目录切换到只含 `new.txt` 的目录。原构建目录仍能读到旧文件并返回 0，同次 ZIP 的程序因缺少必需资源返回 46。该返回码来自专用测试项目。

[桌面资源暂存](../cmake/StageDesktopAssets.cmake) 在复制前检查生成目录，遇到已移除或类型变化的条目，将它们移到应用构建目录的 `previous-assets-*` 下保留。源资源保持原样。只把应用随附资源放进生成的 `Assets`，持久数据写入 [HAL 应用目录](HAL-Paths.md)。

复测时构建目录和 ZIP 都只有新资源，两处按预期返回 46。Windows 和 Linux 均通过新增的 [E2E.DesktopAssetSwitch](../Tests/E2E/DesktopAssetSwitch.cmake)，覆盖切换、重复复制、空目录以及文件与目录互换。

### Linux 运行库与包权限

首次用 Windows 上的 Zig 交叉工具链测试，Development 的五项 HAL 测试在比较错误类别时失败。可执行文件和 Core 共享库各有独立的 libc++ 错误类别实例。最终采用 Clang 18 和 Debian 12 sysroot 交叉编译，程序与动态模块共用 `libstdc++.so.6`。原 Zig 组合不在本轮通过范围内。

Windows CPack 创建的 Linux tar.gz 丢失可执行位，解压后返回 126。最终在隔离的 Debian 12 环境中运行 CTest 和 CPack。两种配置均核对了 DEB、tar.gz 载荷字节、0755 执行权限、资源、许可文件及包含中文和空格的参数。验收 DEB 显式指定 `libc6 >= 2.36`、`libstdc++6 >= 12`、`libgcc-s1`。常规发布应在 Debian 或 Ubuntu 上运行原生工作流并复核自动依赖。

### 入口、模块和移动端

- Windows 外部项目分别验证了只包含 `<EntryPoint.h>` 的入口、19 个公共头文件独立编译、生成的插件导出宏、动态装卸、静态链接、缺少插件时失败。两种包的资产与许可文件匹配，缺失问候资源时示例返回 2。
- Android 两个模拟器的 [AndroidLifecycle](../Tests/E2E/AndroidLifecycle/Run.cmake) 均通过窗口提交、焦点、内存通知、后台恢复、进程回收后恢复、系统返回及主动退出。API 36 另测同进程 Activity 重建。ARM64 包的 ZIP 对齐与 ELF 段对齐符合 16 KiB，运行环境为 4 KiB 页。低于 API 26 的目标按预期被拒绝。
- Apple 预检使用 Clang、Darwin 头文件与临时框架声明，覆盖 10 组架构和配置、252 个 Mach-O 目标文件。检查了 CPU、平台、最低版本、应用入口和项目内部符号。CMake 配置与 plist 检查 10 组通过，另 3 个错误配置按预期被拒绝。没有生成可安装的 Apple 应用。
- Windows、Linux、Android 缺少凭据时强制签名检查按预期失败。签名检查拒绝无凭据构建不能证明正式签名可用。

## 剩余验收

1. 将同一份源码放在有完整 Xcode 的 Mac，按 [Apple 构建指南](Apple.md) 执行两种 macOS 工作流。检查 CTest，在工程目录外分别运行挂载镜像中的应用并验证资源、动态库、签名及返回值。
2. 执行两种 iOS 模拟器工作流，再按 [iOS 生命周期验收](../Tests/E2E/IOSLifecycle/README.md) 运行独立验收应用。用已配置的开发和 Ad Hoc 描述文件分别打包并在已注册设备上验收。
3. 按 [Android 验收指南](Android.md) 在 ARM64 真机运行生命周期测试。发布前另验 16 KiB 页环境、实际发布密钥与可安装性。
4. 在目标发行版运行两种原生 Linux 工作流。用标准安装工具核对桌面包的安装、升级与卸载。正式分发前在受信签名环境验证各端正式凭据。

```sh
cmake --workflow --preset macos-development
cmake --workflow --preset macos-shipping
cmake --workflow --preset ios-simulator-development
cmake --workflow --preset ios-simulator-shipping
```

本轮本地日志保存在 `Build/freeze-windows`、`Build/freeze-linux`、`Build/freeze-android`、`Build/freeze-apple`。复验源码与证据摘要存放在 `Build/acceptance`。这些目录均不纳入 Git。
