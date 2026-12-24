# 移动端窗口与输入

[HAL 窗口与输入](HAL-WindowInput.md) 复用原有 Android 和 iOS 入口。系统管理窗口，HAL 提供后端。输入框、文本排版、虚拟摇杆和动作映射留在插件层。Runtime 与移动端打包模板已恢复冻结。

[窗口呈现表面](WindowSurface.md)使用 Android 的启动、恢复和焦点状态，以及 iOS 场景的前台和活动状态。只改动两处原生入口的事件转交。iOS 进入后台时直接转发该通知，即使退出请求使生命周期快照停止更新，HAL 仍会等待呈现方归还凭证。

## 系统输入法

- Android 的 [MahoActivity](../Engine/Runtime/Private/Android/MahoActivity.java) 转交恢复、暂停、退出和编辑时的返回操作。[MahoInput](../Engine/Core/Private/HAL/Android/MahoInput.java) 在 UI 线程维护透明编辑代理，通过 [InputConnection](https://developer.android.com/reference/android/view/inputmethod/InputConnection) 与系统交互。应用线程不等待 UI 线程完成清理。关闭窗口源后，旧代理发出的通知不会进入下一个窗口源。
- iOS 的 [UIKit 适配](../Engine/Core/Private/HAL/Apple/IOSWindow.mm) 在主线程管理 [UITextInput](https://developer.apple.com/documentation/UIKit/UITextInput) 响应者、选区、标记文本和键盘遮挡区域。切换输入框时解除旧响应者。
- 输入“花园”时，拼音阶段只更新组合显示。移动端按 `TextEdit` 快照显示文本和标记区，确认后撤去标记，避免再追加一次已选汉字。失焦和取消时结束会话。Android 模拟器已验证英文软键盘和硬件键，中文候选操作仍待设备验证。

## 外接指针与运动输入

- Android 通过焦点视图请求[指针捕获](https://developer.android.com/develop/ui/views/touch-and-input/gestures/movement)，系统授予或收回后转交状态。暂停时结束编辑、释放捕获、暂停传感器和停止振动。Android 清单声明 `android.permission.VIBRATE`。
- iOS [打包模板](../cmake/Apple/iOS.plist.in) 声明[间接指针](https://developer.apple.com/documentation/bundleresources/information-property-list/uiapplicationsupportsindirectinputevents?language=objc)及 [NSMotionUsageDescription](https://developer.apple.com/documentation/bundleresources/information-property-list/nsmotionusagedescription)。根控制器只转交锁定偏好。HAL 负责悬停、滚动、锁定状态和鼠标位移。系统可[拒绝指针锁定](https://developer.apple.com/documentation/uikit/uipointerlockstate/islocked?language=objc)，收到 `CaptureGained` 后才能认为已锁定。
- 应用主动启用后才读取实时加速度和角速度，不收集运动历史。外接鼠标、手柄、触控笔和振动仍需要实机验收。

## 尚未接入的跨应用文件拖放

**使用场景**　从文件管理器拖入模型，后台导入任务稍后才开始读取。仅把系统回调里的地址写进 `Paths`，任务开始时可能已经失效。

- [Android 跨应用拖放](https://developer.android.com/develop/ui/views/touch-and-input/drag-drop/multi-window)可交付带临时读取权限的内容 URI。现有入口没有转交拖放授权。接收与释放授权涉及 Activity 和窗口视图。
- [iOS 文件表示](https://developer.apple.com/documentation/foundation/nsitemprovider/loadfilerepresentation%28fortypeidentifier%3Acompletionhandler%3A%29)可交付临时文件，完成回调返回后文件会被删除。需要核对接收视图、异步完成、取消和资源清理。只在 HAL 内接收是否足够，取决于文件应保留多久。
- C++20 的路径和文件流可以操作已有的本地文件，无法代替系统访问授权。HAL 负责原生访问期限，是否导入、导入到哪里和如何处理重名归使用方。现阶段没有改动 VFS 或新增导入系统。
- **待决定**　只在拖入时立即读取，还是允许跨帧、后台甚至重启后继续导入。后者还需要明确文件大小限制、存储位置、失败处理和清理责任。

后续如需更改已冻结入口、Java 宿主或打包规则，按 [R0](../AGENTS.md) 重新说明缺口和范围。当前没有开放跨应用文件导入。
