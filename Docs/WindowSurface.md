# HAL 与 Window 的呈现表面

[HAL 窗口接口](../Engine/Core/Public/Core/HAL/Window.h) 管理原生目标和有效期。[Window 插件](../Plugins/App/Window/Public/Window/IWindow.h) 负责在窗口所属线程接入。设备、图形 API 表面对象、交换链、GPU 同步和呈现归 RHI 私有后端。只有经批准的图形 API 可以消费原生目标，其他上层代码遵守 [R0](../AGENTS.md)。离屏渲染可完全省略 Window。

**2026-12-24 已重新冻结。** 本文所述接口和平台实现归入 [Engine](EngineAcceptance.md) 与 [Window](WindowInput.md) 基线。冻结不代表已经验证真实 GPU 呈现。后续接入见 [RHI 与 RDG 迁移交接](RenderingHandoff.md)。

## 如何使用

1. 在窗口驱动线程持有 `IWindow` 服务借用，向 `AcquireSurface(id, out, ec)` 传入空的 `HAL::FWindowSurface`。独立 Core 宿主在打开事件源的线程调用同名方法。无窗上下文拒绝申请。每个窗口只有一个呈现方，重复申请或覆盖非空输出得到 `device_or_resource_busy`。隐藏窗口可取得凭证，在可呈现前不会给出原生值。
2. 取得的凭证由 Core 管理，可以跨多帧、移动到 RHI 提交线程、独立于服务借用存在。不得保留服务指针。使用期内允许并发只读查询，移动、覆盖、`Reset()` 和析构前须先结束其他使用。移动赋值会归还原凭证。
3. 从 `GetState()` 取得按值快照。`Window` 和 `Metrics.Generation` 标识本次目标，`PixelWidth/PixelHeight` 是客户区像素尺寸。用 `CanPresent()` 判断当下可用性。`TryGetNative(out)` 会再检查一次，失败时清空输出。系统仍有可能在图形调用中途令目标失效，须处理图形 API 的失败结果。任何原生值都不能脱离该凭证使用。
4. 空闲时仍须响应撤销。`WaitForChange(revision, timeout)` 发现版本改变或撤销立即返回 true，随后重新取快照。空凭证、负时长或超时返回 false，最长等待 INT_MAX 毫秒。连续变化可合并，`Revision` 仅在本凭证内用于比较。窗口事件是否被轮询、合并或丢失均不影响这一通知。
5. 撤销时立即停止新提交。呈现方结束在途访问、解除图形资源对窗口的依赖，最后 `Reset()`。禁止靠超时确认完成，禁止要求再处理一帧、再取得窗口服务或等待 UI 线程回调后才归还。`WithWindow` 的同步短借仍然不能延长或转交。

| 状态 | 呈现方动作 |
|---|---|
| `Visible` 为假、`Minimized` 为真或任一像素边长为零 | 暂停呈现，恢复后依据最新像素尺寸检查交换链 |
| `Active` 为假或 `Background` 为真 | 停止新提交。移动端应用活动与键盘焦点分开报告，桌面失焦仍可呈现 |
| `Revoking` | 结束本次使用并归还凭证。不得继续用旧值发起新工作 |
| `Lost` | 系统已撤销目标或正在强制回收。停止访问原生对象，按后端失效规则清理。等待新窗口时使用新的 ID 和代次 |

## 关闭与退出

桌面 `DestroyWindow` 或 `FWindowSystem::Destroy` 如果遇到在用目标，先封闭该窗口并返回 `operation_in_progress`。其他窗口不受影响。继续处理消息，使用方归还后重试销毁。此时不能重新借出同一个待销毁目标。`CloseRequested` 仍可由应用取消，已经发起的撤销不可取消。

独立 HAL 宿主关闭前调用 `RequestSurfaceStop()` 封闭整个事件源的呈现入口。返回 false 时继续泵消息并重试。返回 true 且所有并发调用已结束后，在所属线程 `Close()`。带未归还凭证直接关闭或析构会触发致命诊断。移动端由系统创建和撤销原生窗口，`DestroyWindow` 返回 `not_supported`。

Window 模块在 `RequestStop` 发起撤销，不同步等待。`PollStop` 在凭证未归还或专用线程尚未收尾时保持 `Pending`。专用消息线程在归还前继续分派消息。独立宿主使用同步分派时，应在发起卸载前、仍能正常泵消息时清理需要窗口线程参与的图形资源。禁止让窗口线程和渲染线程相互阻塞。使用 Window 的呈现插件须在模块描述符中声明必需依赖，确保逆序停止，启动失败回滚也遵守相同规则。

## 各平台目标

| 平台 | `TryGetNative` 交付值 | 约束 |
|---|---|---|
| Windows | `Window` 为 HWND，`Instance` 为 HINSTANCE | 只在图形后端使用。交换链操作可能需要原生消息分派，保持窗口泵可运行 |
| Linux X11 / XWayland | `Window` 为 XID 经 uintptr_t 转换的值，`Instance` 为 Display 指针 | HAL 在首次 Xlib 使用前调用 XInitThreads，失败时拒绝呈现借用。不可关闭连接、争抢事件或替换全局 Xlib 错误处理器。纯 Wayland 未接入 |
| Android | `Window` 为 ANativeWindow 指针 | 系统收回窗口前封闭借用，等待同步访问与呈现方归还。重建时即便地址相同也按新代次处理 |
| macOS | 只交付 `Layer` 中的 CAMetalLayer | AppKit 主线程负责挂接、几何尺寸、缩放和拆除。保留原内容视图、输入响应链及窗口所有权 |
| iOS | 只交付 `Layer` 中的 CAMetalLayer | UIKit 主线程管理图层。失活时暂停提交，进入后台撤销本次呈现并等待归还。前台恢复可对仍连接的窗口重新申请。场景断开时旧代次失效 |

Apple 图层按需创建。RHI 可以配置图形设备、格式及获取 drawable，不操作宿主视图、图层挂接或布局。窗口的显示连接、视图、原生窗口和图层均由平台侧保活，调用方不得销毁。平台约束参见 [Vulkan WSI](https://docs.vulkan.org/spec/latest/chapters/VK_KHR_surface/wsi.html)、[Android NativeActivity 回调](https://developer.android.com/ndk/reference/struct/a-native-activity-callbacks#onnativewindowdestroyed)、[CAMetalLayer](https://developer.apple.com/documentation/quartzcore/cametallayer) 及 [Metal 后台规则](https://developer.apple.com/documentation/metal/preparing-your-metal-app-to-run-in-the-background)。

## 验证

桌面可运行 `ctest --preset windows-development -R '^(Core[.]HAL[.](MobileWindow|WindowsEvents)|Integration[.](WindowSurface|WindowInput))$' --output-on-failure`。Shipping 使用对应预设。测试覆盖多窗口、跨线程移交、独占、显隐、像素尺寸、丢失、撤销重试、同步和专用线程停机，以及模拟系统回收、同地址重建和退出与后台重叠。

移动端使用 [HAL 设备应用](../Engine/Core/Tests/HAL/Device/Main.cpp) 的独立读者观察 `surface ready`、`surface paused` 和 `surface retired`。退到后台、恢复后再退出，核对旧代次拒借及 `MahoMain exit=0`。另用 [Window 与 Input 设备应用](../Tests/E2E/WindowInput/Main.cpp) 核对插件接入。这些用例验证原生目标和生命周期，不创建实际图形设备或交换链。

### 本轮结果 · 2026-12-24

| 平台 | 实际执行 | 待验项 |
|---|---|---|
| Windows x64 | Development 动态、Shipping 静态分别通过 42/42。以上四项在两套配置下各连续通过 20 次 | 真实图形后端的交换链与窗口消息协作 |
| Linux x64 | QEMU 下两套配置合计每轮 26 项检查，连续三轮全部通过。覆盖无 DISPLAY、Xvfb 多窗口、窗口管理器状态、外部销毁、重建与 X11 错误隔离 | 实际桌面与 XWayland。纯 Wayland 未接入 |
| Android | ARM64 两套配置编译 Window、Input 并链接 MinimalApp。API 36 x86_64 模拟器上两个 Development 设备应用均退出 0，验证前后台切换、旧窗口失效和新窗口接入 | ARM64 真机和实际图形呈现 |
| macOS、iOS | Clang 跨目标检查，使用通用 Darwin 头的 C++ 语法检查 20/20，使用简化系统声明的 Objective-C++ ARC 语法检查 16/16 | 缺 Apple SDK 与 Xcode，未原生编译、链接或运行。仍须实测图层布局、窗口强制关闭、场景断开和后台撤销 |
