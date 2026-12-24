# Window 与 Input 插件

Window 和 Input 是两个可独立选用的通用应用插件。桌面与移动应用、编辑器、工具和 2D、3D 引擎使用相同接口。宿主决定何时采样、发布输入帧并求值动作。仅安装插件不会创建窗口、打开设备、启动专用线程或强制帧循环。

| 逻辑模块 | 公共接口 | 默认构建目标 | 使用场景 |
|---|---|---|---|
| Window | [IWindow](../Plugins/App/Window/Public/Window/IWindow.h) | `MahoWindow` | 多窗口、系统事件、关闭请求、光标、文本输入和呈现表面 |
| Input | [IInputFrames](../Plugins/App/Input/Public/Input/IInputFrames.h)、[IInputService](../Plugins/App/Input/Public/Input/IInput.h) | `MahoInput` | 帧快照、多消费者、动作映射和离线回放 |

两者均可单独安装，无其他必需插件。项目只链接接口，按[模块与服务](Modules.md)选择实现。只做离线输入求值时，两行均可省略 Window。

```cmake
target_link_libraries(MyApp PRIVATE Maho::Window Maho::Input)
maho_link_plugins(MyApp Window Input)
```

## 一次采样，分别读取

桌面通过 `CreateWindow(desc, ec)` 创建窗口，返回非零 ID 表示成功。移动端直接 `Open(ec)`，在收到 `Created` 后使用系统窗口。主窗口默认为第一个窗口，可通过 `SetMainWindow` 指定。销毁主窗口后自动选择最早仍存在的窗口。应用可先用 `Open` 接收事件，再按实际需要创建桌面窗口。

下例在应用已打开窗口源后调用。`events` 由调用方持有，便于重复利用容量并处理输入法、拖放和关闭事件。帧号从 1 起严格递增，同一帧只由一个驱动方发布一次。

```cpp
#include <Input/IInputFrames.h>
#include <Window/IWindow.h>

bool Sample(std::uint64_t number, float dt, std::vector<Maho::HAL::FWindowEvent>& events)
{
    auto window = Maho::GetWindow();
    auto frames = Maho::GetInputFrames();
    auto input = Maho::GetInputService();
    std::error_code ec;
    if (!window || !frames || !input || !window->PollEvents(events, ec))
        return false;

    const auto main = window->GetMainWindow();
    const auto source = main.bHeadless ? 0 : main.Id;
    const bool locked = main.bHeadless ? main.bCursorLocked : main.bCaptured;
    if (!frames->PollEvents(number, events, source, main.Metrics, locked))
        return false;
    input->Tick(frames->GetKeySamples(), dt);
    return true;
}
```

- `Window` 是原生事件唯一接收方。`PollEvents` 交付按值持有的事件，每批同一窗口只保留最后一条尺寸变化。`GetWindows` 查询所有窗口状态。`CloseRequested` 只设置关闭意图，应用可用 `SetCloseRequested` 取消或用 `DestroyWindow` 销毁。`Quit` 不能撤销。`FilesDropped` 保留窗口标识，`DrainDroppedFiles` 另支持一次性取出累积路径。使用路径的应用应及时取出，移动端跨应用导入仍未提供。
- 输入帧按一个指定窗口筛选，保留全局退出、显示变化与重同步通知。切换窗口或表面代次会清除旧状态。失焦、捕获丢失和触点取消会释放对应状态。锁定时累计原始位移，解除锁定后的首个绝对坐标只建立基准。原始事件保留在 `Events`，同帧快速点击可同时置位按下与释放标志。
- 游戏、编辑器等每个读取方各自保留一个从零开始的 `std::uint64_t cursor`。调用 `frames->ReadInputFrames(cursor, out)` 获取游标后的有序副本。最多保留最近 16 帧。返回 `Overflow` 时有未读帧被覆盖，仍返回剩余快照，调用方应以最新状态重新同步。单纯跳号不会报告覆盖。重装模块后重新初始化游标。
- `GetKeySamples` 只提供键盘帧末状态，键码使用 `HAL::EKey` 的 USB 编号。需要精确区分一帧内多个边沿时读取 `Events`。鼠标、触点、笔、软键盘、手柄等无需转换成键盘输入。按需调用 [HAL 设备接口](HAL-WindowInput.md#独立设备)，可给 `PollEvents` 的最后一个参数传入 `FInputDeviceSamples{pads, motion}`。每帧完整复制，省略时表示本帧无该类样本。
- 无窗口回放可以直接给 `IInputFrames::PollEvents` 传入录制的事件和设备数据，也可跳过帧服务，直接 `Tick(samples, dt)`。需要验证窗口策略时用 `FWindowDesc::bHeadless`，它与已打开的原生窗口源互斥。无窗上下文保留尺寸和锁定意图，`HasWindow()` 返回 false，不生成虚构事件。

## 动作与映射

用 `RegisterAction` 声明非零动作 ID 和数字、单轴、双轴或三轴值形态。`AddMappingContext` 提交映射，`SetContextPriority` 与 `RemoveMappingContext` 调整生效范围。高优先级先求值，同优先级按注册顺序。开启 `bConsumeInput` 后，该上下文映射的键会暂停后续上下文中对应的触发器，空样本帧同样生效。

每个映射先应用基础缩放，再按声明顺序执行取反、交换 XY、缩放、径向死区、限幅等修饰器。触发器支持 `Down`、`Pressed`、`Released`、`Hold`、`Tap` 和 `Pulse`。空触发器列表默认为 `Down`。多个输入贡献到同一动作时，各分量采用绝对值最大的贡献。帧事件按动作注册顺序交付。

`FRawKeySample` 的键码由宿主约定，同一键码取第一个样本。将手柄摇杆等映射为动作时，给它分配独立键码和 `FInputValue{X,Y,Z}`，明确提供 `bDown`。零向量且 `bDown=true` 会按数字键按下处理。`Tick` 使用宿主提供的时间步，非正或非有限时间步只处理边沿。详见[动作测试](../Tests/Integration/InputTests.cpp)。

## 跨帧呈现

`IWindow::AcquireSurface` 把指定窗口的可移动呈现凭证交给一个使用方。桌面窗口带凭证销毁时先撤销，返回 `operation_in_progress`，待归还后重试。移动端由宿主驱动撤销。窗口独立使用、强制失效、后台处理及停机顺序见[窗口呈现表面](WindowSurface.md)。接口变更后宿主、插件和替代实现须一起重新构建。

## 线程和寿命

- 在模块启动线程串行驱动 Window，只有主窗口缓存查询可跨线程。引擎下优先通过 [FThreadedServer](Async.md) 持续分派消息，HAL 要求应用线程时回到入口线程驱动。独立 Core 宿主不具备 Async 时直接在安装线程分派。专用模式下 `PollEvents` 不等待模态拖动。显式窗口命令及 `WithWindow` 为同步操作，可能等待消息线程。系统模态分派尚未结束时，停机可保持 `Pending`。
- `SetCursorLocked` 的请求跨失焦保留。`bCaptured` 表示已确认捕获。重新聚焦后尝试恢复，移动端由系统决定是否授予。`SetTextInput` 接收当前会话、UTF-16 文本和选区，空指针结束会话。自绘控件只应用当前会话的编辑结果。参见[系统输入法与原生窗口短借](HAL-WindowInput.md)。
- 通过 `WithWindow` 同步短借原生窗口，不能保存句柄、跨线程转交、等待、重入或直接调用平台 API。停止后不接受新命令，已有借用仍可读取主窗口缓存。消息泵在所属线程关闭，管理器确认在途工作及借用结束后再销毁模块。
- Input 的动作配置、`Tick` 和动作查询由同一线程串行进行。帧服务只有一个写入方，其他线程可各持借用并发读取独立副本。`GetKeySamples` 的视图在下一次成功发布时失效。`GetActionState` 的指针可能随重新注册或清空失效，`GetFrameEvents` 的视图只保留至下一次求值或清空。所有视图都受原始借用期约束。停止期间已有 Input 借用仍有效。

## 迁移依据和验证方法

沿用 Maho2 固定版本 [Platform](https://github.com/InputWindy/Maho2/tree/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Platform) 的窗口管理、相对位移和 16 帧历史，以及 [Input](https://github.com/InputWindy/Maho2/tree/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Input) 的映射规则，保留 [MIT 归属](../LICENSE.Maho2.txt)。使用独立的三个浮点输入分量，避免要求项目安装 Math。迁移中修复了释放帧经正下限限幅后产生非零值、消费键缺样时漏出释放动作、有限大值平方溢出三种情况。

- 桌面测试覆盖 [Window 单独使用](../Tests/Integration/WindowTests.cpp)、[表面撤销与退出](../Tests/Integration/WindowSurfaceTests.cpp)、[动作](../Tests/Integration/InputTests.cpp)、[帧、回放与回滚](../Tests/Integration/InputFramesTests.cpp)和[引擎联动](../Tests/Integration/WindowInputTests.cpp)。可运行 `ctest --preset windows-development -R '^Integration[.](Window|WindowSurface|WindowInput|Input|InputFrames)$' --output-on-failure`，Shipping 换用对应预设。
- [移动端联动测试](../Tests/E2E/WindowInput/Main.cpp)通过独立构建目录和 `MAHO_APPLICATION_DIR=Tests/E2E/WindowInput` 选用。Android 模拟器指定 `ANDROID_ABI=x86_64` 并构建 `WindowInputDevice_apk`。成功时日志包含 `WindowInputDevice hosted frame passed` 和 `MahoMain exit=0`。测试验证宿主窗口、短借、呈现凭证、设备读取及输入帧流转，硬件覆盖见 [HAL 验收](HAL-WindowInput.md)。

## 当前冻结基线 · 2026-12-24

Window 已将[呈现表面](WindowSurface.md)纳入冻结范围。Input 继续沿用原清单。接口、逻辑模块名、默认实现、依赖和构建接入均已冻结，项目仍可按同一契约替换实现。维护范围见[协作准则](../AGENTS.md)，底层适配见 [Engine 冻结记录](EngineAcceptance.md)。

| 目录 | 文件数 | 清单 SHA-256 |
|---|---:|---|
| `Plugins/Window/` | 4 | `54caf21ff7faab2bb1ea9574705d443a879f95dd51620d7858fcd9e8362d3832` |
| `Plugins/Input/` | 5 | `b6d5528752cda5c90feee8d84df1e8e6a13b2f63e836b062d105a4c92b6ac289` |

每份清单覆盖对应目录的全部文件。文本统一为 UTF-8 无 BOM 和 LF，按使用 `/` 的仓库相对路径逐字符升序排列。每行写文件的小写 SHA-256、两个空格、路径和 LF。（上表为 2026-12-24 冻结时的原路径记录，现已整体移入 `Plugins/App/Window/` 与 `Plugins/App/Input/`，文件内容不变。）

本次 Windows 两套配置各通过 42/42，专项和其他平台见[呈现表面验收](WindowSurface.md#验证)。提交 `86720ea` 的 Window 原清单为 4 个文件，SHA-256 为 `0a7cbc606dff1f3240b727a5261ccc1da1128577bf3eea50fc3ef8a94ba495f4`。

## 原迁移验收 · 86720ea · 2026-12-24

| 目标 | 结果 | 范围 |
|---|---|---|
| Windows x64 | Development 动态、Shipping 静态各 41/41。每套配置新增的四项集成测试各重复 20 次通过 | 隐藏窗口、主窗口切换、无窗回放、独立读取游标、服务冲突回滚、持借用卸载、保留活动窗口退出 |
| Linux x64 | Clang 与 Debian 12 共享标准库，QEMU/Xvfb 下每配置四项集成测试通过。无 DISPLAY 时两项窗口测试均验证设备不可用。Zig 两配置全量交叉编译通过 | 纯 Wayland 和真实桌面交互未验收 |
| Android | ARM64 两配置插件静态库交叉编译通过。API 36 x86_64 模拟器的 Development 应用完成系统窗口接入、短借、设备轮询及帧读取，退出码为 0 | ARM64 真机与输入硬件尚待验收 |
| macOS 和 iOS | Clang 跨目标 C++ 语法检查 42/42，其中 macOS 24 项，iOS 18 项 | 使用通用 Darwin 头和现有构建声明，尚未用 Apple SDK 或 Xcode 编译、链接或运行 |

动作测试覆盖菜单接管按键期间的空采样帧、死区和大数阈值。回滚测试由宿主先注册帧服务，预期 Input 第二个服务登记失败。测试确认第一项登记已撤销、宿主借用仍有效，解除冲突后能够重新安装。
