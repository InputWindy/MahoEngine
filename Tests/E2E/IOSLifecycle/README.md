# iOS 生命周期验收

使用安装了完整 Xcode 的 Mac。在 Maho 根目录运行命令。测试应用默认使用 `org.maho.ioslifecycle`，二进制和 IPA 只写入各自的独立构建目录。

## 模拟器自动验收

选择一个已启动且已解锁的 iPhone 模拟器，将下方的 `SIMULATOR_UUID` 替换为第一条命令显示的 UUID。脚本会安装或更新测试应用、重启它、打开系统设置，再返回测试应用。请勿在执行中操作模拟器。

```sh
xcrun simctl list devices booted
cmake --preset ios-simulator-development -B Build/ios-lifecycle-sim -DMAHO_APPLICATION_DIR=Tests/E2E/IOSLifecycle
cmake --build Build/ios-lifecycle-sim --config Development --target IOSLifecycle
cmake -DUDID=SIMULATOR_UUID "-DAPP=Build/ios-lifecycle-sim/Binaries/IOSLifecycle.app" -P Tests/E2E/IOSLifecycle/Run.cmake
```

脚本核对应用入口线程、UIKit 主队列、首次窗口、尺寸与安全区、快照发布、前后台往返和协作停止。测试应用直接调用 Scene Delegate 生成快照，当系统未提供恢复状态时再将其交回恢复回调并比对字节。内存警告通过调用 App Delegate 回调验证。真实系统内存压力与回收进程后的恢复仍需单独验证。成功时输出 `iOS lifecycle checks passed` 及测试容器中的日志路径。切换 Shipping 验收时改用 `ios-simulator-shipping`、`--config Shipping` 和独立的构建目录。

## 真机与交互验收

按 [Apple 构建指南](../../../Docs/Apple.md) 配置开发签名和匹配的测试应用标识。请给测试应用使用独立的 Bundle ID，以免覆盖其他项目。

```sh
cmake --preset ios-development -B Build/ios-lifecycle-device -DMAHO_APPLICATION_DIR=Tests/E2E/IOSLifecycle
cmake --build Build/ios-lifecycle-device --config Development --target maho_package
```

在已注册的 iPhone 或 iPad 上安装 `Build/ios-lifecycle-device/Packages/IOSLifecycle.ipa`。用 Xcode 或 macOS 的控制台按 `MahoLifecycle` 筛选日志。以下检查也可以在手动启动的模拟器应用上执行。

1. 首次启动确认 `ENTER` 只有一条，随后看到 `WindowCreated`、`Active` 和 `WINDOW main=1`。点击停止按钮之前，应用会持续等待事件。
2. 旋转屏幕或调整 iPad 窗口。核对 `WindowResized` 以及宽、高、缩放和上左下右安全区值。按主屏幕键或上滑返回主屏幕，再打开应用，观察 `Inactive`、`Background`、`Foreground`、`Active`。系统可能等到恢复运行后才允许工作线程处理后台事件。
3. 用 Xcode 或模拟器的内存警告模拟功能检查 `LowMemory`。若系统断开并重连场景，检查 `WindowDestroyed` 后新的 `WindowCreated` 代数递增，同一进程不会再次打印 `ENTER`。
4. 状态恢复由 UIKit 决定。将应用退到后台并观察 `SaveState`，在系统回收进程且保留场景后重新打开。若系统交还快照，应看到 `StateRestored` 和 `SNAPSHOT restored=1`，计数加一。用户主动划掉应用可能清除场景状态，因此不能用该操作保证恢复。
5. 点击 **Stop MahoMain**，检查 `LEAVE exit=1` 和 `MahoMain returned 0`。UIKit 进程应继续存在，应用逻辑已停止。再次测试前从 Xcode 结束本次测试进程并重新启动。
