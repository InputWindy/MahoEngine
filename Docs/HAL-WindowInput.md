# Core HAL · 窗口与输入

[Window 和 Input 插件](WindowInput.md) 通过两组公共接口读取系统数据，2D、3D 项目共用。只链接 Core 时不会主动创建窗口、启动传感器或要求帧循环。分工见[协作准则](../AGENTS.md#五平台适配与插件职责)。

- [FWindowSystem](../Engine/Core/Public/Core/HAL/Window.h) 管理系统窗口、显示器、光标和随窗口投递的键鼠、触点、笔、文本及文件事件。Window 和 Input 约定一个接收方消费原生事件。
- [FInputDevices](../Engine/Core/Public/Core/HAL/Input.h) 独立读取手柄、加速度计、陀螺仪并请求振动。桌面应用可只打开设备读取器。移动端需要原有宿主。
- HAL 只采集或投递原生数据。窗口策略、输入历史、死区、动作映射和手势判定留给插件。输入框、组合文本排版和虚拟摇杆由上层绘制。

## 平台差异

| 能力 | Windows | Linux | macOS | Android | iOS |
|---|---|---|---|---|---|
| 系统事件与短借 | Win32，HWND 与 HINSTANCE | X11、eventfd，XID 与 Display | AppKit 主线程，NSWindow 与 NSView | App Glue，ANativeWindow | UIKit 主线程，UIWindow 与根 UIView |
| 显示和窗口 | 多屏、工作区、DPI、无边框全屏 | XRandR、工作区、EWMH 全屏请求 | NSScreen、工作区、无边框全屏 | 当前宿主视区、密度和系统栏安全区 | 当前场景视区、比例和安全区 |
| 系统文本 | IMM 组合和标量提交 | XIM，预编辑和定位取决于服务 | AppKit 文本客户与编辑快照 | InputConnection 和软键盘 | UIKit 编辑响应者和软键盘 |
| 鼠标 | 捕获、限制、原始位移 | X11 抓取和 XI2 原始位移 | 应用内捕获，GCMouse 原始位移 | 外接鼠标、滚轮、隐藏指针捕获 | 间接指针、悬停、滚动、指针锁定、GCMouse |
| 触点与笔 | WM_POINTER | XI2 触点和笔轴 | 触控板间接触点和数位笔事件 | 多点触摸、笔和橡皮擦 | 多点触摸、Apple Pencil |
| 手柄与振动 | XInput 双马达 | evdev 手柄，FF_RUMBLE | GameController 和 Core Haptics | InputDevice 和 Vibrator | GameController 和 Core Haptics |
| 运动 | Windows 设备传感器 | evdev 运动设备，要求轴解析度 | 主机运动采样返回 `not_supported` | SensorManager | Core Motion |
| 文件拖放 | 文件路径 | Xdnd 本地文件 URI | 文件 URL | 跨应用导入待定 | 跨应用导入待定 |

- `GetDisplays` 返回显示区域、工作区、缩放和主屏信息。桌面 `SetPosition` 使用显示区域的坐标系，`SetVisible` 控制显隐。`SetFullscreen` 不切换硬件分辨率。Linux 需要窗口管理器声明支持全屏，接受请求后仍以实际尺寸事件为准。显示环境变化后重新查询。
- 客户区坐标以左上角为原点，向右、向下为正。Windows 客户区使用 96 DPI 逻辑单位，Linux 使用 X11 像素，Apple 使用点，Android 按密度换算。滚轮向右、向上为正。原始位移为设备增量。`Pressure`、接触范围为负值表示不可用，笔倾角以度为单位，读取前检查 `HasTilt`。macOS 间接触点按触控板归一化位置映射到客户区，独立数位笔事件用系统光标定位。
- Linux 需要发行版提供 X11、XInput2 和 XRandR 开发包，Debian 安装 `libx11-dev`、`libxi-dev`、`libxrandr-dev`。支持 X11 和 XWayland。无显示服务时仍可零窗口运行，打开窗口源会得到 `no_such_device`。macOS 已有应用委托时拒绝接管。Windows 不覆盖外部原始鼠标注册。
- 移动端由系统决定窗口大小和显示模式。`GetDisplays` 返回当前宿主视区，工作区扣除系统安全边距。`Create`、`Destroy`、标题、尺寸、位置、显隐和桌面式全屏切换返回 `not_supported`。通过 `Created` 取得窗口标识。打开时已有窗口也会通知。HAL 不消费宿主的生命周期队列。
- Android 和 iOS 的隐藏指针捕获由系统异步决定。`SetCursorOptions` 成功只表示已发出请求，收到 `CaptureGained` 后才可依赖捕获。系统可拒绝或撤销，失焦时释放。若未获准，上层可用默认选项撤回请求。

## 调用与寿命

1. **打开与关闭。** 构造对象不创建系统窗口。进程同时打开一个事件源，可以管理多个桌面窗口。调用 `Open` 的线程负责其余操作和最终销毁，已打开期间 `Wake`、`Poll` 和 `RequestSurfaceStop` 支持其他线程调用。关闭前先撤销并收回所有[跨帧表面凭证](WindowSurface.md)。macOS 使用主线程，移动端使用应用入口线程。关闭前停止其他调用方，并在入口返回前完成关闭。错误线程或重入关闭会触发致命诊断。
2. **消息与等待。** `Pump(0ms, ec)` 处理当前可用的系统消息。`Pump(timeout, ec)` 最长等待新消息或显式唤醒，超时本身也算成功。负值无效，单次等待上限为 INT_MAX 毫秒。时限约束等待新消息的阶段，系统正在分派的模态操作可能更久。`Wake` 只唤醒等待。收到 `Quit` 后结束消费并按归属关闭。
3. **读取。** `Poll` 只取出已复制的数据，返回 false 表示当前无事件或源未打开。指定一个消费者，其他消费者由上层分发。原生缓冲存放至多 4096 条记录。溢出或原生状态丢失时返回 `Resync`，调用方应清除按住状态、触点和相对位移并重新查询窗口信息。优先保留窗口创建、销毁和关闭请求。若全部 4096 条均为互异的控制事件，新控制事件仍可挤掉最早一条，并报告 `Resync`。退出通知独立于样本容量。
4. **窗口。** `Create` 返回 0 表示失败。标题必须是无内嵌零字节的 UTF-8，初始和设置的客户区尺寸每边为 1 至 32767。支持不可调大小和初始隐藏窗口。`CloseRequested` 留给上层决定，未自动销毁窗口。失焦时释放光标限制，上层决定是否再次申请。可见光标矩形限制在 macOS 返回 `not_supported`。
5. **借用。** `WithWindow` 内只允许短期同步访问。禁止保存原生值、阻塞等待、重入窗口操作、同步替换宿主视图或绕过 HAL 调平台 API。访问函数不得抛出异常。iOS 在主线程重新检查当前视图和窗口标识，Android 在系统回收表面前等待在途借用结束。窗口销毁后旧标识失效，重建后必须按新标识借用。移动端窗口代次与 HAL 标识分别用于检测重建与查询当前窗口。
6. **输入。** `EKey` 使用 USB HID 键盘用法编号，无法识别时保留 `NativeKey`。`Text` 每次传递一个 Unicode 标量，`TextSource` 标明系统文本提交或硬件布局结果。后者不能代替输入法提交。失焦、捕获丢失或取消时，上层应清除对应状态。拖入路径按值交付，不保证文件以后仍存在。

HAL 不创建业务线程，不提供帧历史、输入映射、手势策略、窗口管理策略或文件导入。应用可不打开事件源。插件异步业务仍遵循 [R0](../AGENTS.md) 与 [Runtime/Async](Async.md)。

呈现后端使用单独的 [`AcquireSurface`](WindowSurface.md) 取得可移动凭证。`WithWindow` 仍只用于同步短借。活动表面的桌面销毁可能先返回 `operation_in_progress`，应继续驱动消息并在呈现方归还后重试。

## 自绘输入框

1. 聚焦时向 `SetTextInput` 传入 `FTextInputState`。每次开始编辑或切换控件分配新的非零 `Session`，同一次编辑保持不变。传入当前文本、选区、组合区、键盘类型和客户区光标矩形。偏移为 UTF-16 码元的半开区间，不能切开代理对。无组合区时起止均为 -1。只移动光标也可以更新矩形。结束时传空指针。
2. 只处理当前窗口、当前会话的编辑事件。`Composition` 描述临时组合，空串清除组合显示。Windows、Linux 主要以 `Text` 提交 Unicode 标量。`TextSource::KeyLayout` 仅表示硬件布局转换。系统输入法可能消费部分按键，编辑期间不得从按键重复推断已提交文本。
3. Apple 和 Android 的活动文本代理通过 `TextEdit` 回传完整文档、选区和标记区。直接替换快照，避免把组合串再追加一遍。`TextAction` 表示系统编辑动作，`TextCancelled` 表示编辑被终止。失焦、销毁或重同步时清理本地组合状态。`KeyboardChanged` 提供系统报告的遮挡区域，空矩形表示没有遮挡。键盘类型只作为请求，校验规则归 UI。
4. 系统代理只用于输入法交互。引擎负责控件、文本、选区和光标的绘制。请勿把编辑内容写入诊断日志。移动端接线和未覆盖范围见[移动端窗口与输入](HAL-MobileGaps.md)。

## 独立设备

- 每个进程同时只打开一个 `FInputDevices`。由打开线程串行操作和关闭，移动端用应用入口线程。`PollGamepads` 成功后替换整组快照，空数组表示没有已连接手柄。连接标识仅在当前连接有效。摇杆轴范围为 [-1,1]，向右和向上为正。扳机范围为 [0,1]。断开后丢弃旧标识。
- 默认不采样运动数据。`SetMotionEnabled(true)` 成功后调用 `ReadMotion`，检查两类读数各自的可用标志。加速度含重力，单位 m/s²，角速度为 rad/s。按设备原生轴读取。时间戳优先使用单调采样时间，无法取得时使用 HAL 读取时间，不能据此判断数据是否更新。关闭时释放设备。没有首份样本可稍后重试，缺设备、缺权限或不支持时检查 `ec`。
- `Vibrate` 的设备标识为 0 时请求主机振动，其他值来自手柄快照。两路强度均在 [0,1]，时长为 0 至 5000 毫秒。时长为 0 或两路强度同时为 0 时停止。Windows XInput 没有定时停振接口，调用方须在振动期间持续 `PollGamepads`，到期后的首次轮询或关闭会停振。Android 单振幅取较大值。Apple 默认执行器使用最大强度和高频占比。设备支持取决于硬件和系统。

## 验收记录 · 2026-12-24

| 环境 | 已验证 | 仍待验证或限制 |
|---|---|---|
| Windows x64 | Development 动态和 Shipping 静态各 37/37。Window、MobileWindow、Input、WindowsEvents 四项在每套配置各重复 20 次。覆盖窗口、全屏恢复、合成消息、输入法组合与会话切换、缓冲溢出和设备边界 | 真实多屏、候选点选、触摸笔、手柄和传感器待实机 |
| Linux x64 | Clang 和 Debian 12 共享标准库，QEMU 下两配置均通过无显示、Xvfb 窗口、移动状态模拟和无设备测试。Development 另验证模拟窗口管理器、XIM 会话、非 BMP 字符、指针、拖放和设备权限。Zig 两配置全量交叉编译通过 | 纯 Wayland 未接入。实体多屏、合成桌面、真实 XIM 预编辑与外设待验。Clang 配 GCC 12 头文件的全量构建受既有 Archive 不完整类型问题影响，此组合只验收 HAL。Zig Development 错误类别跨库比较限制见[原记录](EngineAcceptance.md) |
| Android | ARM64 两配置交叉编译链接，Development APK 打包和签名验证通过。API 36 x86_64 模拟器运行 Development，验证触摸、硬件键、软键盘点按、编辑和删除、切换会话、取消、模拟加速度和角速度、前后台重建、旧窗口拒借、退出码 0。另通过 AndroidLifecycle 设备端回归，含低内存、进程重建恢复和主动退出 | ARM64 真机、中文选词、多指与笔、鼠标捕获、手柄和振动待验 |
| macOS、iOS | Clang 使用简化声明检查 Objective-C++ ARC 语法，含 iOS 入口，26/26 通过 | 未用真实 Apple SDK 编译、链接或运行。Mac、iOS 模拟器和真机验收待具备 Xcode 后进行 |

桌面专项可运行 `ctest --preset windows-development -R '^Core[.]HAL[.](Window|MobileWindow|WindowsEvents|Input)$' --output-on-failure`。Shipping 使用对应预设。Linux 和 macOS 使用各自预设。Win32 专项仅在 Windows 构建。

移动端[测试应用](../Engine/Core/Tests/HAL/Device/CMakeLists.txt)使用独立构建目录。将 `MAHO_APPLICATION_DIR` 指向该目录的绝对路径。Android 模拟器指定 `ANDROID_ABI=x86_64`，构建 `WindowDevice_apk`。启动后滑动、按键、返回桌面、重新进入。在客户区左侧 110 个逻辑单位内抬手开启新会话。输入文字、删除、切换会话并返回，检查 `HALDevice` 日志中的长度、选区、会话号、窗口标识和 `MahoMain exit=0`。Android 夹具只为建立可触摸区域提交一帧。

## 迁移依据

核对 Maho2 固定版本 `73e19235` 的 [IPlatform](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Platform/Public/Platform/IPlatform.h)、[PlatformModule](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Platform/Private/PlatformModule.cpp) 和 [IInput](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Input/Public/Input/IInput.h)。该版本的真实窗口实现仅覆盖 Win32。保留其多消费者独立读取、拖动期间非阻塞读取及 `Tick` 接收输入样本的使用需求。原插件自建线程、直接调用 Win32 的做法不迁入上层。帧号、历史快照和读取游标归 Input。
