# Android · Phase 2.1

Android 最低支持 **API 26**。应用包含 `<EntryPoint.h>`，用 `MAHO_IMPLEMENT_ENGINE` 绑定 `FEngineBase` 派生类。Runtime 使用 [NativeActivity](https://developer.android.com/reference/android/app/NativeActivity) 和 NDK 自带的 `android_native_app_glue`。CMake 把应用、入口、Core 和 C++ 运行库链接到同一个共享库。项目侧无需 Java 代码、Gradle 或单独的 Runtime 动态库。

Runtime 内部的 [MahoActivity.java](../Engine/Runtime/Private/Android/MahoActivity.java) 继承 NativeActivity，适配[系统返回](https://developer.android.com/guide/navigation/custom-back/predictive-back-gesture)和[内存回收通知](https://developer.android.com/reference/android/content/ComponentCallbacks2)。Activity 向 [HAL 输入适配](../Engine/Core/Private/HAL/Android/MahoInput.java) 转交前后台与退出通知。打包脚本编译两处 Java 源码及内部类，清单声明振动权限。原生生命周期、窗口及状态保存继续由 App Glue 处理。详见[移动端窗口与输入](HAL-MobileGaps.md)。

## 准备

- 安装 CMake 3.25 或更高版本、Ninja 和 JDK 17。将 `JAVA_HOME` 指向 JDK。系统找不到 Ninja 时会搜索 Android SDK 随 CMake 附带的版本。
- 将 `ANDROID_HOME` 指向 SDK。默认需要 NDK 27.2.12479018、SDK Platform 36、Build Tools 36.1.0。可用 `ANDROID_NDK_HOME` 选择其他 NDK。
- 默认 ABI 为 `arm64-v8a`。`ANDROID_PLATFORM=android-26` 同时决定 NDK 编译目标和清单的最低 API，低于 26 时配置失败。
- `MAHO_ANDROID_COMPILE_SDK` 和 `MAHO_ANDROID_TARGET_SDK` 默认都为 36。编译 SDK 至少为 33，且需满足编译 SDK ≥ 目标 SDK ≥ 最低 API。`MAHO_ANDROID_BUILD_TOOLS` 和 `MAHO_ANDROID_VERSION_CODE` 分别指定构建工具版本和 Android 版本号。

在仓库根目录执行所需的工作流。

```sh
cmake --workflow --preset android-development
cmake --workflow --preset android-shipping
```

产物在 `Packages/Android/ARM64/<配置>/`。CMake 调用 javac 和 D8 生成 `classes.dex`，通过 AAPT2 合并清单和随包资源，用 JDK 的 jar 加入 DEX 和未压缩的原生库，随后执行 16 KiB 对齐、签名和验证。

## 签名

Development 自动生成仅用于本地调试的密钥，保存在忽略的构建目录。清空构建目录会更换签名。不要用该密钥分发正式版本。

Shipping 通过构建进程的环境变量读取发布凭据。请在 CI 密钥管理器或本地受信环境中设置，避免写入 Git、命令行或 CMake 缓存。

| 环境变量 | 用途 |
|---|---|
| `MAHO_ANDROID_KEYSTORE` | 发布密钥库绝对路径 |
| `MAHO_ANDROID_KEY_ALIAS` | 签名密钥别名 |
| `MAHO_ANDROID_STORE_PASS` | 密钥库口令 |
| `MAHO_ANDROID_KEY_PASS` | 可选，缺省沿用密钥库口令 |

没有发布密钥时默认生成 `*-unsigned.apk`，仅供检查，无法安装。需要强制有效签名的发布流程使用以下命令。

```sh
cmake --preset android-shipping -DMAHO_REQUIRE_SIGNING=ON
cmake --build --preset android-shipping-package
```

## 常驻应用

每个 Activity 首次收到 `Resume` 时，Runtime 在独立的 C++ 线程上运行一次 `MahoMain`。App Glue 线程持续处理系统命令和输入队列。应用自己决定主循环与渲染节奏，短任务可以直接返回。下例只等待事件，空闲时线程休眠。

```cpp
#include <EntryPoint.h>

class FApplication final : public Maho::FEngineBase
{
    int OnRun() override;
};

MAHO_IMPLEMENT_ENGINE(FApplication)

int FApplication::OnRun()
{
#if MAHO_PLATFORM_ANDROID
    using namespace Maho::Android;
    FEvent event{};
    while (!IsExitRequested() && WaitEvent(event))
    {
        if (event.Type == EEventType::LowMemory)
        {
            // 释放可重建的缓存。
        }
    }
    // 在这里释放本次 Activity 的资源。
#endif
    return 0;
}
```

`OnParseCommandLine` 收到的 `argc` 为 1，`argv[0]` 为应用 ID。以下接口仅限在本次应用入口线程内使用。其他翻译单元可按需包含 [`<Runtime/Platform/AndroidLifecycle.h>`](../Engine/Runtime/Public/Runtime/Platform/AndroidLifecycle.h)。APK 资源通过 `Maho::GetAndroidAssetManager()` 借用，返回前关闭应用打开的 `AAsset`。

| 应用需求 | 接口和约定 |
|---|---|
| 获取事件 | `PollEvent` 非阻塞。`WaitEvent` 接受可选的毫秒超时，退出时也会唤醒。返回 false 表示超时或退出且队列已空。 |
| 同步状态 | `event.State` 记录事件发生时的状态，`GetState()` 读取当前状态。队列最多积压 128 条。收到 `Resync` 时按快照重建本地状态。 |
| 前后台和焦点 | `Start/Stop` 表示可见性变化，`Resume/Pause` 表示恢复与暂停，`FocusGained/FocusLost` 单独报告焦点。前后台往返不会重新调用同一实例的入口。 |
| 窗口 | 监听 `WindowCreated/WindowDestroyed`、`WindowResized` 和 `RedrawNeeded`。`WindowGeneration` 随窗口创建递增。`ConfigurationChanged` 报告原地配置变化。 |
| 内存压力 | 收到 `LowMemory` 后释放可重建的数据。仅界面隐藏不会触发此事件。 |
| 主动退出 | 调用 `RequestExit()` 或直接从入口返回。前者设置退出标志并排入 `ExitRequested`。返回值记录到 logcat。 |
| 系统销毁 | 收到 `Destroy` 时退出标志也会置位。无论事件消费进度如何，`IsExitRequested()` 都可检测。应用应及时结束循环、回收资源并返回，Runtime 会等待应用线程结束。 |

**窗口只在 `WithWindow` 的同步回调期间有效。** 无可用窗口或正在退出时返回 false。窗口撤销会阻止新借用，并等待当前回调完成。回调必须短小，禁止保存指针、递归借用或等待生命周期事件。连续绘制的应用可在前台用 `PollEvent` 处理事件，在暂停或没有窗口时用 `WaitEvent` 休眠。绘制示例见 [AndroidLifecycle/Main.cpp](../Tests/E2E/AndroidLifecycle/Main.cpp)。

**退出需要应用配合。** 系统返回可先关闭软键盘或取消当前编辑会话。无编辑会话时返回会结束 Activity。不要在 `MahoMain` 中无限等待外部工作，否则正常销毁也会被阻塞。快速重开时不同 Activity 的入口可能短暂重叠，实例资源应由各自入口持有。系统直接回收进程时可能没有销毁回调。

## 保存与恢复

1. 入口用 `GetRestoredState()` 读取系统交还的字节，首次启动通常为空。该只读视图在本次入口返回前有效。应用负责校验格式和版本。
2. 状态变化后调用 `SetSavedState(bytes)` 发布一份副本。Maho 限制每份快照最多 64 KiB，超限返回 false 并保留旧快照，传入空数据可清除。
3. 系统要求保存时，App Glue 立即复制最近发布的快照。`SaveState` 事件用于通知本次保存请求已处理。等到收到事件才发布会错过本次保存。
4. Activity 重建或后台进程被回收后，系统如有保留快照，新入口能读取它。需要长期保留的内容请写入[应用数据目录](HAL-Paths.md)。

## 实际玩法与离屏绘制

[AndroidGameplay](../Tests/E2E/AndroidGameplay/CMakeLists.txt) 将同一份桌面集成用例打进设备进程，使用框架正常入口和静态插件装配。每个用例用独立构建目录。Motion 覆盖物理和导航，Media 覆盖无声混音及 Lua，Assets 覆盖 VFS 和跨世界流送，Forward 运行 Mobile 前向路径并逐像素核对地表位移、深度和颜色。

在源码根用 PowerShell 执行。先按上文配置 SDK、JDK、NDK，设置 `$serial` 为专用测试设备的 adb 标识。以下示例面向 x86_64 模拟器。ARM64 设备改用 `arm64-v8a`。Forward 需要已授权的 VMA 头文件和该 ABI 的 shaderc。下面第一条构建指令从 NDK 27.2 自带的源码离线生成 shaderc，可以在多个项目间复用。仅做前三项时可以跳过。ndk-build 要求路径不含空格。

```powershell
$abi = 'x86_64'
$root = Join-Path (Get-Location) 'Build/android-check'
cmake "-DABI=$abi" "-DOUTPUT=$root/shaderc" -P cmake/Android/Shaderc.cmake
if ($LASTEXITCODE) { throw 'shaderc' }
foreach ($case in 'Motion','Media','Assets','Forward') {
    $build = "$root/$abi-$case"
    cmake --preset android-development -B $build "-DANDROID_ABI=$abi" `
        "-DMAHO_APPLICATION_DIR=$PWD/Tests/E2E/AndroidGameplay" "-DMAHO_DEVICE_CASE=$case" `
        "-DMAHO_ANDROID_SHADERC_ROOT=$root/shaderc" -DMAHO_OUTPUT_IN_BUILD_TREE=ON
    if ($LASTEXITCODE) { throw "Configure $case" }
    cmake --build $build --target maho_package
    if ($LASTEXITCODE) { throw "Package $case" }
    cmake "-DSERIAL=$serial" "-DAPK=$build/Packages/Device$case.apk" `
        -P Tests/E2E/AndroidGameplay/Run.cmake
    if ($LASTEXITCODE) { throw "Run $case" }
}
```

[运行脚本](../Tests/E2E/AndroidGameplay/Run.cmake) 在指定设备上安装或更新对应的测试包，停止该包的旧进程并启动新进程。通过本轮标记、ActivityManager 的包名和进程号核对 `MahoMain` 退出值。设备若过滤系统日志，脚本不能确认成功。Shipping 交叉构建用 `android-shipping`，未签名包只检查封装。设备条件和实测结果见[跨品类验收](GameReadiness.md)。

重复安装同包名的 Development 包时，应保留调试签名和生成它的构建目录。签名不匹配时 Android 会拒绝覆盖，脚本不会自动卸载已有应用。换构建目录时可用新的专用测试设备，或继续使用原签名。

## 验证

在已解锁的 ARM64 测试设备安装 Development 示例。将 `SERIAL` 替换为 `adb devices` 列出的目标序列号。

```sh
adb -s SERIAL install -r Packages/Android/ARM64/Development/MinimalApp.apk
adb -s SERIAL shell am start -n org.maho.minimalapp/org.maho.runtime.MahoActivity
adb -s SERIAL logcat -d -s Maho:I
```

最小示例读取资源后输出 `MahoMain exit=0` 并关闭 Activity。桌面端的 `Runtime.AndroidLifecycle` 单元测试覆盖状态转换、等待唤醒、窗口撤销、队列溢出和快照所有权。

### 设备端生命周期验收

以下脚本使用独立测试包 `org.maho.lifecycle`，会安装或更新该包，切换前后台，发送返回键和内存压力事件，并结束该测试包的后台进程以验证恢复。请在专用、已解锁的测试设备上执行，测试期间保持屏幕点亮。使用 x86_64 模拟器时，在配置命令末尾增加 `-DANDROID_ABI=x86_64`。

```sh
cmake --preset android-development -B Build/android-lifecycle -DMAHO_APPLICATION_DIR=Tests/E2E/AndroidLifecycle
cmake --build Build/android-lifecycle --target maho_package
cmake -DSERIAL=SERIAL "-DAPK=Build/android-lifecycle/Packages/AndroidLifecycle.apk" -P Tests/E2E/AndroidLifecycle/Run.cmake
```

成功时打印 `Android lifecycle checks passed`。脚本检查首帧提交、焦点和内存事件、前后台往返、窗口重建、进程重建后的状态恢复、系统返回和主动退出。签名冲突时请检查设备上的测试包是否来自另一个构建目录。

示例每次进入 `MahoMain` 都将快照中的单字节计数加一。冷启动首个入口应为 `restored=0 count=1`。系统可能在首次获焦前多次重建 Activity。脚本逐次核对旧入口正常退出和新入口恢复的计数，只由最后一个入口证明窗口提交和获焦。普通前后台往返须保留原进程和入口。回收进程后 PID 须变化，恢复计数须在最后一次入口的基础上再加一，超过 255 时回到 0。

要单独验证同进程 Activity 重建，可重新启动测试应用并在设备设置中调整字体大小，再切回应用。用 `adb -s SERIAL logcat -d -s MahoLifecycle:I Maho:I` 查看同一进程中旧入口的 `LEAVE exit=1 destroyed=1` 和新入口的 `ENTER restored=1`，核对计数递增。验证后恢复原字体设置。

详见 [NDK 原生应用说明](https://developer.android.com/ndk/guides/concepts)、[zipalign](https://developer.android.com/tools/zipalign) 和 [apksigner](https://developer.android.com/tools/apksigner)。
