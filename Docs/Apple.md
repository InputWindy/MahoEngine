# macOS 与 iOS 构建

在装有完整 Xcode、对应 SDK 和 CMake 3.25+ 的 macOS 构建机上，从仓库根目录执行。两个平台的宿主源码都随应用编译。项目通过 `MAHO_IMPLEMENT_ENGINE` 绑定 `FEngineBase` 派生类。macOS 动态构建将 Core 和 Runtime 一同嵌入 `Contents/Frameworks`。

## macOS

```sh
cmake --workflow --preset macos-development
cmake --workflow --preset macos-shipping
```

默认使用本机架构。若要单独指定 Intel 目标，在配置命令中添加 `-DCMAKE_OSX_ARCHITECTURES=x86_64`。Apple Silicon 用 `arm64`。最低系统版本为 macOS 13。Development 将动态 Core 随应用嵌入 `Contents/Frameworks`，Shipping 默认静态集成。资源位于 `Contents/Resources/Assets`。

没有指定签名身份时，Xcode 为应用做 ad hoc 签名，磁盘映像名为 `MinimalApp-adhoc.dmg`，只用于本地测试。要签署应用和 DMG，构建机的钥匙串应已包含 Developer ID Application 证书、私钥和相应访问权限。把签名身份放在配置步骤的环境变量中。

```sh
export MAHO_MACOS_SIGN_IDENTITY='Developer ID Application: Example (TEAMID)'
cmake --preset macos-shipping -DMAHO_REQUIRE_SIGNING=ON
cmake --build --preset macos-shipping
ctest --preset macos-shipping
cmake --build --preset macos-shipping-package
```

签名产物位于 `Packages/MacOS/<架构>/Shipping/MinimalApp.dmg`。构建会验证应用签名和映像完整性。向外部分发前还需遵循 [Apple 的公证要求](https://developer.apple.com/documentation/security/notarizing-macos-software-before-distribution)。本仓库不上传任何构建产物。

## iOS

[打包模板](../cmake/Apple/iOS.plist.in) 声明间接指针和运动输入用途。根控制器转交指针锁定偏好，输入法和设备处理在 [Core HAL](HAL-MobileGaps.md) 内完成。

真机和模拟器的最低部署版本均为 **iOS 15.0**。预设将 `CMAKE_OSX_DEPLOYMENT_TARGET` 设为 `15.0`，配置时可以提高版本。两个目标都使用 `MAHO_PLATFORM_IOS`，Core 和 Runtime 均静态集成。包内资源位于 `Assets`，Apple 两端均可通过 `CFBundleCopyResourceURL` 读取。

### 应用入口与事件

业务项目只需包含 `<EntryPoint.h>` 并实现统一的 C++ 入口。UIKit 占用主线程，启动时 Runtime 在 GCD 后台队列调用一次 `MahoMain`，即使尚未连接窗口也能执行初始化。应用可直接返回，也可自行安排常驻逻辑。当前只启用一个 [UIWindowScene](https://developer.apple.com/documentation/uikit/managing-your-app-s-life-cycle)，场景重连不会再次调用入口。

```cpp
#include <EntryPoint.h>

class FApplication final : public Maho::FEngineBase
{
    int OnRun() override;
};

MAHO_IMPLEMENT_ENGINE(FApplication)

int FApplication::OnRun()
{
#if MAHO_PLATFORM_IOS
    using namespace Maho::IOS;
    FEvent event{};
    while (!IsExitRequested() && WaitEvent(event))
    {
        if (event.Type == EEventType::StateRestored)
        {
            const auto bytes = GetRestoredState();
            // 校验版本与长度后还原界面状态。
        }
        if (event.Type == EEventType::LowMemory)
        {
            // 释放可重建的缓存。
        }
    }
#endif
    return 0;
}
```

其他翻译单元按需包含 [`<Runtime/Platform/IOSLifecycle.h>`](../Engine/Runtime/Public/Runtime/Platform/IOSLifecycle.h)。单个 `MahoMain` 线程消费事件。`PollEvent` 非阻塞，`WaitEvent` 支持毫秒超时，默认休眠到事件或停止请求到来。超时、停止且队列已空，或在其他线程调用时返回 false。

| 事件 | 应用应关注的变化 |
|---|---|
| `WindowCreated`、`WindowDestroyed` | 连接窗口时 `WindowGeneration` 递增。断开后释放相关资源，常驻逻辑可以继续等待重连。 |
| `WindowResized` | 根视图尺寸、安全区或缩放变化。宽高和四个安全区边距单位为点，乘以 `Scale` 得到对应像素数。 |
| `Foreground`、`Background` | 进入前台或后台。应用应尽早保存数据，后台减少工作，系统可能暂停进程。 |
| `Active`、`Inactive` | 进入或离开可交互状态。暂时失活时窗口可能仍然可见。 |
| `LowMemory` | [系统内存警告](https://developer.apple.com/documentation/uikit/responding-to-memory-warnings)，尽快释放非必要缓存。 |
| `SaveState`、`StateRestored` | 系统已采样当前快照，或有恢复数据可读。 |
| `ExitRequested`、`Terminating` | 应用请求停止，或系统通知即将终止。两者都会唤醒等待者并设置退出标志。 |
| `Resync` | 队列超过 128 条时旧事件会被合并。按附带的状态快照重新同步。 |

`event.State` 是事件发生时的状态，`GetState()` 返回当前值。处理延迟到达的事件时，先检查窗口代次和活跃状态。应用调用 `RequestExit()` 可唤醒常驻逻辑并协作停止。`MahoMain` 返回后会记录返回值，UIKit 继续管理进程。系统可能直接回收后台进程，不能依赖 [applicationWillTerminate](https://developer.apple.com/documentation/uikit/uiapplicationdelegate/applicationwillterminate(_:)) 做唯一一次存盘。

### 主线程与窗口

[UIKit 操作](https://developer.apple.com/documentation/uikit/) 通过 `RunOnMainThread` 同步提交，在主线程调用时直接执行。`WithWindow` 也在主线程同步执行，回调参数为借用的 UIWindow 和根 UIView。无窗口、调度期间窗口代次变化或应用停止时返回 false。回调应短小，不能等待应用线程或保存指针供稍后使用。原有入口示例见 [IOSStatus.mm](../Samples/MinimalApp/IOSStatus.mm)。新增上层功能须按 [R0](../AGENTS.md) 使用公共接口，由 HAL 处理平台差异。

### 轻量状态恢复

应用在状态变化时调用 `SetSavedState(bytes)` 发布副本。每份最多 64 KiB，超限返回 false 并保留旧值，空数据清除快照。UIKit 请求保存时，Runtime 用最近发布的数据生成 `NSUserActivity`。收到 `SaveState` 后才更新会错过这次采样。

在窗口连接时用 `GetRestoredState()` 读取独立副本。系统提供的[场景恢复数据](https://developer.apple.com/documentation/uikit/uiscenesession/staterestorationactivity)可能在解锁后才可用，此时另行发送 `StateRestored`。应用应校验版本，不要重复应用同一份数据。系统恢复仅用于短期状态，重要数据请写入[应用数据目录](HAL-Paths.md)。

### 模拟器构建

在装有 iOS Simulator 运行时的 Mac 上执行。默认使用 ARM64，Intel Mac 可在配置时传入 `-DCMAKE_OSX_ARCHITECTURES=x86_64`。两个工作流都只构建模拟器应用，使用本地签名，忽略真机描述文件与 `MAHO_IOS_BUNDLE_ID`。

```sh
cmake --workflow --preset ios-simulator-development
cmake --workflow --preset ios-simulator-shipping
```

产物位于 `Binaries/IOSSimulator/<架构>/<配置>/MinimalApp.app`。使用已启动的模拟器运行示例时，将下方的 `SIMULATOR_UUID` 替换为目标设备 ID。

```sh
xcrun simctl list devices booted
xcrun simctl install SIMULATOR_UUID Binaries/IOSSimulator/ARM64/Development/MinimalApp.app
xcrun simctl launch SIMULATOR_UUID org.maho.minimalapp
```

### 真机构建与签名

没有开发者凭据时，以下命令仅用于编译检查，生成的未签名应用无法直接安装到设备。

```sh
cmake --preset ios-development
cmake --build --preset ios-development
```

要生成已签名的 IPA，请预先在 Mac 上安装签名证书、私钥及匹配的描述文件。构建机或 CI 在**配置前**设置以下环境变量，切换签名身份后重新配置。

| 变量 | 值 |
|---|---|
| `MAHO_APPLE_TEAM_ID` | 开发团队标识 |
| `MAHO_IOS_BUNDLE_ID` | 描述文件允许的 app ID，例如 `com.example.minimalapp` |
| `MAHO_IOS_PROFILE` | 已安装描述文件的名称。Development 用开发描述文件，Shipping 用 Ad Hoc 描述文件 |
| `MAHO_IOS_SIGN_IDENTITY` | 可选。默认分别使用 Apple Development 和 Apple Distribution |

```sh
# Development 已配置团队但未设置描述文件名称时，使用 Xcode 自动签名。
cmake --workflow --preset ios-development

# 切换到匹配的 Ad Hoc 签名配置后执行。
cmake --workflow --preset ios-shipping
```

`Packages/IOS/ARM64/<配置>/MinimalApp.ipa` 只用于已注册的设备。打包阶段检查内嵌描述文件、签名和 ZIP 完整性，缺少设备列表时停止。应用的签名、设备授权和生命周期需要在 Mac 与目标真机上实际验证。仓库不存储私钥、证书、描述文件或账号密码。

## 验收

1. macOS 挂载磁盘映像，在工程目录之外运行应用包内的可执行文件。检查退出码和资源读取结果。
2. iOS 使用 Xcode 或 Apple Configurator 将 IPA 安装到已注册的真机。检查设备日志中的 `MahoMain returned 0`。
3. 桌面 CTest 的 `Runtime.IOSLifecycle` 可独立验证状态转换、队列、快照与停止唤醒。按 [iOS 生命周期验收](../Tests/E2E/IOSLifecycle/README.md) 构建专用应用，运行模拟器自动验收，再用真机核对旋转、安全区、场景重连与状态恢复。
