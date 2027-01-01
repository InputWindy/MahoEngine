# Engine 五端验收 · Phase 2.2

## HAL 网络操作重新冻结 · 2026-12-28

本轮加入 [HAL 网络操作](HAL-Network.md)、macOS 进程描述符继承约束和按应用选择的网络权限声明。Runtime 未变。Windows 两配置各通过 159/159 项。完整的 141 文件清单、跨平台验证层级和待验项见[网络同步验收](NetworkAcceptance.md#结果与冻结清单)。下文保留各次验收的历史清单。

## HAL 与 Window 重新冻结 · 2026-12-24

窗口呈现表面已纳入冻结基线。整个 Engine 和 [Window 插件](WindowInput.md) 均已恢复冻结，维护范围见[协作准则](../AGENTS.md)。Runtime 只在 `AndroidEntryPoint.cpp` 和 `IOSEntryPoint.mm` 转交已有的前后台与活动状态，接线完成后恢复冻结。Windows 两套配置各通过 42/42，重复测试及其他平台的实际验证范围见[窗口呈现表面](WindowSurface.md#验证)。

按下文相同的规范化方式，本次冻结清单覆盖 `Engine/` 共 135 个文件，清单 SHA-256 为 `5d2c10ab168184d53b28f336244403c3966dd45a6c8d57fe0f428ca819531c97`。下方的 133 和 104 文件清单仅供历史对照。

## HAL 原冻结基线 · 2026-12-24

窗口、系统文本和输入设备的五端适配已纳入冻结范围。移动端入口与打包的临时授权已结束。Windows Development 和 Shipping 各通过 37/37，四项 HAL 专项分别重复 20 次。Linux 和 Android 的验证范围、Apple 原生待验项与硬件限制见[窗口与输入验收记录](HAL-WindowInput.md)。重新冻结不代表待验平台已经通过实机验收。

移动端 HAL 测试应用的诊断只保留事件类型、窗口标识及编辑状态等信息，不输出按键编号、字符码点或触点坐标。按下文相同的规范化方式，提交 `86720ea` 时 `Engine/` 共 133 个文件，清单 SHA-256 为 `4d2d9c41a23c2008c6025088a62681ecf2c69fcb67489f871b8e62ecf5ed7f45`。下文 104 文件摘要保留为本次 HAL 扩展前的历史记录。

## Engine 原冻结基线 · 2026-12-24

`Engine/Core` 和 `Engine/Runtime` 已冻结。本轮将 `FEngineBase`、构建清单驱动的插件生命周期和 [Runtime/Async](Async.md) 一并纳入基线。模块 ABI 保持为 2。独立审查按 [AGENTS.md](../AGENTS.md) 的 R0、R1 核对了工作树，并在缺陷修复后复核。在文档规定的线程、借用和停机约束下，未发现仍阻止功能冻结的问题。

### 审查发现与回归

| 风险 | 处理及复验 |
|---|---|
| 提供方占用唯一工作线程，消费者无法清理邮箱或完成排队任务 | 修复前 `Runtime.AsyncOwners` 在 15 秒超时。默认后端按需使用线程池管理的临时线程协助当前实例，宿主轮询保持非阻塞。[归属测试](../Engine/Runtime/Tests/AsyncOwnerTests.cpp) 验证消费者先完成任务和消息析构，提供方仍能继续运行。 |
| 已提交的分块因后续复制或分配异常失去依赖，批量返回过早 | 抛出前收敛本批已发布的节点，批量 `Dispatch` 返回汇合句柄。覆盖第三次复制抛出、异常后继续提交、可复制大闭包的分块独立状态及整批等待。 |
| 任务借用临时存储，旧邮箱跨实例引用已失效的宿主 | 拒绝把供应区内普通值隐式绑定成读句柄，禁止借用临时容器。覆盖供应区复用、邮箱关闭后再次创建宿主。宿主用独立服务上下文检查未归还的借用。 |
| 停止、回滚或诊断时遗漏对象寿命 | 覆盖专用线程并发投递与停止、同索引跨图跟踪、[真实插件与入口回滚](../Tests/Integration/AsyncConsumer.cpp)以及[工厂抛出异常](../Tests/Integration/ModuleTests.cpp)。同时修正调度线程与 Android 属性读取回调的异常边界。 |

### 本轮实测

| 环境 | Development | Shipping |
|---|---|---|
| Windows x64，VS 2022，默认内存后端 | 动态，CTest 28/28 | 静态，CTest 28/28 |
| Windows x64，[替代内存后端](../Engine/Core/Tests/Memory/TestMalloc.cpp) | 动态，CTest 29/29 | 静态，CTest 29/29 |
| Windows x64，默认后端，异步与模块生命周期 5 项 | 每项连续 50 次通过 | 每项连续 50 次通过 |
| Windows x64，MSVC AddressSanitizer，异步与模块 7 项 | 每项连续 8 次通过 | 未运行 |

重复测试选用 `ctest --preset windows-development -R "Async|ModuleLifecycle" --repeat until-fail:50 -j 4 --output-on-failure`，静态配置使用 `windows-shipping`。AddressSanitizer 另覆盖两种模块实现，检查内存访问，未运行 ThreadSanitizer。

Linux x64 两种配置均交叉编译并链接了示例、异步与模块测试。Android ARM64 API 26 两种配置均交叉构建了示例和 Log。两端本轮均未运行这些产物。macOS、iOS 原生验收仍待 Mac 和 Xcode。本轮未复验安装包与签名，下文历史平台结果只对应各自基线。

冻结清单覆盖 `Engine/` 下全部 104 个文件。文本统一为 UTF-8 无 BOM 和 LF，按使用 `/` 的仓库相对路径逐字符升序排列。每行写小写 SHA-256、两个空格、路径和 LF。清单 SHA-256 为 `d2a054f17afa027a9febaae063dd928b0e733abb898d94ecd5ee52063fb17e47`。替代后端与 AddressSanitizer 隔离副本已逐文件核对一致。

本地证据在 `Build/EngineInputs-20261224.sha256`、`Build/freeze-engine-*.log`、`Build/check-before-cleanup-development.log`、`Build/alt-engine-*-1798043486/verify.log` 和 `Build/asan-engine-1798043397/asan.log`。构建目录不纳入 Git。

## Core 重新冻结基线 · 2026-12-23

Core 在 `c215189` 基础上完成 [R1 限定范围](../AGENTS.md#phase-22-已冻结的-core-能力与验收标准) 内的补齐和联调，现已重新冻结。冻结基线包括 `FMemory`、模块安全退出、服务借用和插件构建选择，模块 ABI 为 2。保持统一 `MahoMain`，未修改 Runtime。macOS 和 iOS 原生验收仍待 Mac 与 Xcode。

| 环境 | Development | Shipping |
|---|---|---|
| Windows x64，VS 2022 | 动态，默认后端 20/20，替代后端 21/21 | 静态，默认 20/20，替代 21/21 |
| Linux x64，Clang 18 交叉编译，QEMU Debian 中执行 CTest | 动态，默认 20/20，替代 21/21 | 静态，默认 20/20，替代 21/21 |
| Android API 36 模拟器，静态 | ARM64 APK 的 `MahoMain` 返回 0，四组 Core 专项通过 | ARM64 APK 调试签名副本返回 0，四组 Core 专项通过 |

- 两种后端共用分配、对齐、失败、跨线程和跨模块释放测试。替代后端由 `MAHO_MALLOC_SOURCE` 选取 [TestMalloc.cpp](../Engine/Core/Tests/Memory/TestMalloc.cpp)，额外检查入口前分配的指针、原始字节数与对齐值在退出时完整传回。
- 两种插件实现共用同一个消费者与契约测试。另在 Windows 验证重复逻辑名、实现不匹配、重复覆盖、同宿主重复配置、重复默认实现及缺少实现六种错误均被 CMake 拒绝。
- [生命周期测试](../Tests/Integration/LifecycleTests.cpp) 使用独立的 `LifecycleConsumer` 插件。正常退出、单模块卸载、启动失败回滚各自覆盖内部工作、服务借用、在途回调、未析构闭包。Windows 动态配置额外连续运行 40 次通过。停止失败另由子进程检查致命诊断。
- Android 在隔离副本中将现有测试目标编为设备可执行程序。每种配置覆盖 x86_64 和 ARM64 转译，各跑默认和替代后端，每组 5 项正常退出并确认 1 项预期中止。另通过 Development 的设备生命周期验收。模拟器为 4 KiB 页，真机、16 KiB 页和正式签名仍待验收。
- 本轮没有复验桌面安装包、发布签名或 Linux 原生构建。日志位于 `Build/core-windows`、`Build/core-linux`、`Build/core-android`。Windows 的 `CoreInputs.sha256` 对应本轮 122 个非文档构建输入。Android 汇总为 `validated-contracts.csv`。本地构建输出不纳入 Git。

## 原冻结基线记录 · 2026-12-23

下文保留 Core 限定解冻前的验收证据。原基线冻结范围为 `Engine/Core` 与 `Engine/Runtime`。原构建的安装包和 Apple 预检结论仅适用于该基线。

构建输入包括 Engine、Samples、Tests、cmake 下的非文档文件，以及根目录的 CMakeLists.txt、CMakePresets.json、LICENSE.Maho2.txt。共 111 个文件。按相对路径排序的 `EngineInputs.sha256` 清单摘要为 `f16ffbcb69b03281b5b3b10f9241d2bcaa425ce5e39d00a0eb65bae162ff6065`。

### 两种构建配置的实测结果

| 平台 | Development | Shipping | 未覆盖范围 |
|---|---|---|---|
| Windows x64 | 动态 Core，CTest 16/16。MSI 管理解包与 ZIP 解压后均成功运行 | 静态 Core，CTest 16/16。两种包均成功运行 | 未做系统级安装、升级、卸载和正式签名。Development 依赖 VC++ 运行库 |
| Linux x64 | 共享 Core，Debian 环境 CTest 16/16。DEB 与 tar.gz 解出运行成功 | 静态 Core，Debian 环境 CTest 16/16。两种包均成功运行 | 交叉编译，未运行完整原生编译工作流、dpkg 自动依赖扫描、系统级安装或 GPG 签名 |
| Android | ARM64 APK 调试签名验证通过。在 API 36 通过 ARM 转译启动，API 26 用 x86_64 启动 | 两个模拟器均使用单独的调试签名副本启动。发布目录保留未签名 APK | 未验证物理设备、16 KiB 内存页设备或正式发布签名 |
| macOS 13+ | ARM64 / x64 目标文件和配置预检通过 | 同左 | 需要真实 Apple SDK、Xcode 链接、CTest、APP 和 DMG 验证 |
| iOS 15.0+ | ARM64 真机、ARM64 / x64 模拟器目标文件和配置预检通过 | 同左 | 需要 Xcode 链接、模拟器运行、签名 IPA、已注册设备验收 |

桌面两端每种配置的 16 项包含诊断、五组 HAL、入口参数和退出码、两个移动生命周期状态测试、模块集成和两项资源测试。桌面生命周期测试不覆盖 UIKit、App Glue 或设备回调。

### 发现与复测

#### 桌面资源残留已修复

从外部测试项目将资源目录由包含 `nested/text.txt` 的目录切换到只含 `new.txt` 的目录。原构建目录仍能读到旧文件并返回 0，同次 ZIP 的程序因缺少必需资源返回 46。该返回码来自专用测试项目。

[桌面资源暂存](../cmake/StageDesktopAssets.cmake) 在复制前检查生成目录，遇到已移除或类型变化的条目，将它们移到应用构建目录的 `previous-assets-*` 下保留。源资源保持原样。只把应用随附资源放进生成的 `Assets`，持久数据写入 [HAL 应用目录](HAL-Paths.md)。

复测时构建目录和 ZIP 都只有新资源，两处按预期返回 46。Windows 和 Linux 均通过新增的 [E2E.DesktopAssetSwitch](../Tests/E2E/DesktopAssetSwitch.cmake)，覆盖切换、重复复制、空目录以及文件与目录互换。

#### Linux 运行库与包权限

首次用 Windows 上的 Zig 交叉工具链测试，Development 的五项 HAL 测试在比较错误类别时失败。可执行文件和 Core 共享库各有独立的 libc++ 错误类别实例。最终采用 Clang 18 和 Debian 12 sysroot 交叉编译，程序与动态模块共用 `libstdc++.so.6`。原 Zig 组合不在本轮通过范围内。

Windows CPack 创建的 Linux tar.gz 丢失可执行位，解压后返回 126。最终在隔离的 Debian 12 环境中运行 CTest 和 CPack。两种配置均核对了 DEB、tar.gz 载荷字节、0755 执行权限、资源、许可文件及包含中文和空格的参数。验收 DEB 显式指定 `libc6 >= 2.36`、`libstdc++6 >= 12`、`libgcc-s1`。常规发布应在 Debian 或 Ubuntu 上运行原生工作流并复核自动依赖。

#### 入口、模块和移动端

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

原冻结基线的本地日志保存在 `Build/freeze-windows`、`Build/freeze-linux`、`Build/freeze-android`、`Build/freeze-apple`。复验源码与证据摘要存放在 `Build/acceptance`。这些目录均不纳入 Git。
