# Maho 迁移交接 · 从窗口表面到 RHI 与 RDG

> 历史交接记录。本文描述图形后端接入前的状态。开发新项目请从[渲染框架](../Plugins/Graphics/RenderFramework/README.md)、[管线选择](../Plugins/Graphics/Features/README.md)和[图形验收](GraphicsAcceptance.md)开始。

**2026-12-24 交接。建议先确认首个图形后端、依赖许可和迁移边界。** HAL 和 Window 已重新冻结。Maho 已能安全交出原生呈现目标，尚未迁入 RHI、RDG 或可验证出图的渲染管线。

目标是一套供 2D 和 3D 引擎共用的底座。精灵、声明式 UI、移动端前向渲染和 PC GPU Driven 都向同一套渲染依赖图（RDG）声明工作。具体管线选择、场景组织及最终合成由使用方决定。一次性工具、离屏任务和零插件程序仍能独立运行。

[冻结状态](#接手时先核对) · [职责分工](#maho-已确定的分工) · [源码分析](#maho2-固定版本的源码分析) · [四类绘制](#四类绘制需求与证据) · [下阶段待办](#下阶段待办) · [复验](#复验与交付边界)

## 接手时先核对

- 实际 Git 根目录是仓库根 `Maho/`。窗口呈现表面扩展（包括 [WindowSurface.h](../Engine/Core/Private/HAL/WindowSurface.h)、[WindowSurface.cpp](../Engine/Core/Private/HAL/WindowSurface.cpp) 与[集成测试](../Tests/Integration/WindowSurfaceTests.cpp)）已并入基线。接手前用 `git status --short` 核对工作区状态。
- 先读上层工作区规则和 [Maho/AGENTS.md](../AGENTS.md)，再读 [模块与服务](Modules.md)、[Runtime/Async](Async.md)、[窗口呈现表面](WindowSurface.md)。后续以工作区最新契约和开发者明确指示为准。
- 当前没有临时解冻项。冻结期间允许验收、测试、缺陷修复和文档维护。扩展冻结接口前须明确解冻。标准库及 Maho 公共能力不足时按 R0-1 报告具体缺口和影响。自研系统按 R0-2 先获批准，再进入设计或实现。开发者逐项指定迁移内容。

| 当前冻结范围 | 已具备的能力 | 清单与验收 |
|---|---|---|
| Engine/Core、Engine/Runtime | 零插件、HAL、内存、模块 ABI 2、模块级服务借用、逆序停止与启动回滚、统一入口及异步执行 | [Engine 共 135 个文件](EngineAcceptance.md) |
| Plugins/Common | Paths、Log、Config、VFS、Name、Reflect、Archive、Transaction | [八个插件](CommonAcceptance.md)及[实际依赖表](../Plugins/Common/README.md) |
| Plugins/App/Window、Plugins/App/Input | 窗口、事件、表面凭证、输入帧、映射和回放，均可独立选用 | [Window 4 个文件、Input 5 个文件](WindowInput.md) |

[上游 Common 清单](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Common/CMakeLists.txt)还有 Diag 和 FileWatch，均未纳入本次基线。单目录变化可用 [FDirectoryWatcher](HAL.md#文件变化监听)。上游 Platform 的系统适配已归 HAL，应用层职责拆给 Window 和 Input。任务框架已内嵌 Runtime，无独立 Task 插件。

## Maho 已确定的分工

| 层 | 负责什么 | 接手时要守住的边界 |
|---|---|---|
| [HAL](../Engine/Core/Public/Core/HAL/Window.h) | 窗口、原生连接、视图、Apple 图层、像素尺寸、代次和撤销通知 | Windows 提供 HWND 和 HINSTANCE，Linux 提供 XID 和 Display，Android 提供 ANativeWindow，macOS 和 iOS 只交付 CAMetalLayer。HAL 不等待特定 GPU Fence |
| [Window](../Plugins/App/Window/Public/Window/IWindow.h) | 由使用方在窗口驱动线程调用 `AcquireSurface` 取得凭证 | 每个原生窗口同时只有一个呈现方。`WithWindow` 仅限同步短借。无窗上下文拒绝申请 |
| RHI（待迁） | 图形 API 的表面对象、设备、资源、命令、交换链、同步、提交和呈现 | 仅私有后端可直用开发者批准的图形 API。不得接管窗口、宿主视图或事件。公共头不引入平台 SDK，第三方依赖另行审批 |
| RDG 与绘制方（待迁） | 图声明资源读写，组织 Pass 和提交。绘制方选择场景、内容、绘制顺序及最终输出 | 同一套图接口应能表达离屏和有窗绘制。是否拆成独立模块、是否同时呈现多个窗口均待确认 |

**取得与移交。** 借用 `IWindow` 后，向 `AcquireSurface(id, out, ec)` 传入空的 `HAL::FWindowSurface`。成功后可将呈现凭证移到提交线程并归还服务借用。每次使用前检查 `GetState().CanPresent()` 和 `TryGetNative`，处理原生调用中途失败。隐藏、最小化、零像素或应用失活时暂停新提交。空闲也要通过 `WaitForChange` 等方式响应撤销。

**撤销与归还。** 收到 `Revoking` 时停止新提交，结束在途访问，解除图形资源对窗口的引用后 `Reset()`。`Lost` 表示原生目标已失效或正被强制回收，禁止继续访问。桌面销毁返回 `operation_in_progress` 时继续分派消息，归还后重试。Android 窗口重建按新代次处理，iOS 进入后台时撤销凭证，返回前台后可对仍连接的窗口重新申请。归还不得依赖下一帧、重新借服务或 UI 线程回调。同步分派的独立宿主要在仍能泵消息时处理依赖窗口线程的图形清理。

## Maho2 固定版本的源码分析

参照 [InputWindy/Maho2 的固定提交](https://github.com/InputWindy/Maho2/tree/73e19235e3582d60f33721dd2b0cdc250f52cec6)。若需离线检索，先克隆上游仓库并按该固定提交的对象读取（切勿直接依赖其他提交的工作树），或直接查阅下文固定版本链接。移植保留 [MIT 归属](../LICENSE.Maho2.txt)。

```powershell
$upstream = '<PATH_TO_MAHO2_CLONE>'
$revision = '73e19235e3582d60f33721dd2b0cdc250f52cec6'
git -C $upstream ls-tree --name-only $revision
git -C $upstream show "${revision}:Plugins/Render/Private/RDGBuilder.cpp"
git -C $upstream grep -n -E 'BuildFrame\(|SetPresentSource\(|InitializeForPlatform\(' $revision -- '*.cpp' '*.h'
```

### RHI 的可复用部分与平台限制

- **服务与设备分开启动。** [VulkanRHIModule.cpp](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/RHI/Private/VulkanRHIModule.cpp#L404-L448) 的 `Startup` 启动 `FThreadedServer("RHI")` 并注册 `IRHI`。[InitializeForPlatform](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/RHI/Private/VulkanRHIModule.cpp#L504-L545) 后续读取 Platform 的裸句柄和尺寸，再通过 `Server.Invoke` 初始化设备。[模块描述符](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/RHI/Private/VulkanRHIModule.cpp#L1969) 声明 Platform、Config、Log 为必需模块。Maho 要按有窗与离屏的实际需求重审依赖，用表面凭证替换裸句柄传递。
- **接口可作为复用起点。** [IRHICommandList](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/RHI/Public/RHI/IRHI.h#L771-L886) 有附件、裁剪、资源绑定、直接与间接绘制、计算和屏障。[帧槽与提交](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/RHI/Public/RHI/IRHI.h#L1299-L1337) 支持录制多份命令列表和可选呈现。[完成代次](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/RHI/Public/RHI/IRHI.h#L1390-L1401) 和 [FRHIDeferredDestroyQueue::Flush](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/RHI/Public/RHI/RHIDeferredDestroy.h#L168-L188) 展示何时回收资源。CPU 录制任务结束不能证明 GPU 已完成。
- **后端有明确限制。** [设备筛选](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/RHI/Private/VulkanContext.cpp#L437-L452) 要求 Vulkan 1.3、动态渲染和 Synchronization2。[HighEnd](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/RHI/Private/VulkanContext.cpp#L346-L352) 额外检查 Bindless 和缓冲区设备地址。[CreateSurface](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/RHI/Private/VulkanContext.cpp#L516-L542) 只有 Win32 有窗实现，另有无窗分支。五端 HAL 已适配不等于五端图形后端可用。
- **仍有 Vulkan 耦合。** [图形管线描述](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/RHI/Public/RHI/IRHI.h#L620-L623) 与 [计算管线描述](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/RHI/Public/RHI/IRHI.h#L691-L694) 直接要求 SPIR-V，`GetNativeVulkanHandles` 暴露后端专用语义。[RHI 构建](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/RHI/CMakeLists.txt#L11-L37) 依赖 Vulkan，私有实现使用 [VMA](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/RHI/Private/VulkanContext.cpp#L9-L13)。首个图形 API 待明确批准，VMA 等第三方库需要单独批准。

### RDG 在 Render 内的实际调用链

固定提交没有 `Plugins/RDG`。[IRender.h](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Render/Public/Render/IRender.h#L88-L267) 同时声明图资源句柄、`IRDGPassBuilder`、`IRDGBuilder` 及呈现源。上游 Render 插件还包含顶点工厂、蒙皮、管线对象、着色器编译和具名目标管理，移植图机制时需逐项核对。

1. [FRenderModule::BuildFrame](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Render/Private/RenderModule.cpp#L1433-L1511) 安排 `BeginFrameSlot`，取得该帧槽的具名目标，再调用 `Builder.BeginFrame`。按 [Setup → Scene3D → PostProcess → UI](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Render/Private/RenderModule.cpp#L75-L80) 顺序把同一个 Builder 传给每个 Feature 的 `SetupPasses`。这个顺序是上游的管线策略，不能据此要求 2D 项目必须有 3D 场景。
2. [FRDGBuilder::AddPass](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Render/Private/RDGBuilder.cpp#L728-L858) 在提交线程执行声明阶段。对每个资源的 `LedgerToken` 登记读写，按状态生成屏障。执行闭包在依赖满足后用 `AcquireCommandList(Slot, WorkerPool->GetCurrentParallelSlot())` 取得命令列表。无依赖的录制任务可并行。**CPU 任务依赖、GPU 资源屏障和 GPU 完成确认是三个独立问题。**
3. [AddPresentPass](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Render/Private/RenderModule.cpp#L1344-L1430) 汇集有效命令列表，按添加顺序调用 `SubmitFrameAndPresent`。上游每帧只有一个[可选呈现源](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Render/Private/RDGBuilder.cpp#L961-L975)，未指定时仅提交。多窗口凭证和多窗口同帧呈现是两项不同能力。
4. [实际的后处理 Feature](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/GameEngine/WorldFX/PostProcess/Private/PostProcessModule.cpp#L2204-L2219) 调用 `RDG.AddPass("PostProcess.Chain", …)`。当前提交根目录没有 `Projects/`。在该版本的 C++ 头和源文件中检索 `InitializeForPlatform(`、`BuildFrame(`、`SetPresentSource(` 仅见声明或实现，未找到宿主初始化、驱动帧和指定最终合成源的完整调用链。不能把这些接口当作运行验收。

**迁移前需要复核的三处差异**

- [Render 运行时声明](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Render/Private/RenderModule.cpp#L1531) 要求 RHI、Platform、Log。[构建清单](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Render/CMakeLists.txt#L22-L74) 还涉及 Math、Animation 接口、Config 接口、Vulkan SDK 和 Windows 的 shaderc 静态库。构建依赖、硬性模块依赖和可选借用要分开核对。移植 RDG 不自动引入整套 Render 依赖。
- [上游预算](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Render/Private/RDGBuilder.h#L65-L99) 每帧最多 64 个 Pass，每个 Pass 的图像和缓冲区屏障各 24 条。超过上限时，`AddPass` 返回无效句柄，[屏障生成](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Render/Private/RDGBuilder.cpp#L21-L114) 记录错误后跳过超额项。同状态图像跳过屏障，缓冲区对 `StorageReadWrite` 另有处理。应验证同状态连续写、写后读、过期句柄和超限后的行为，避免不完整的帧继续提交。
- 上游 `BuildFrame` 接收宿主的 `FTaskSystem&`，Render 模块另行[登记 Feature 指针](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Render/Private/RenderModule.cpp#L556-L606)。Maho 的项目及各插件实例共享物理线程池，任务图和访问记录各自独立。先明确由哪个实例驱动图、谁负责在途闭包及资源，再确定接口。不同图之间不能复用任务句柄，也不能假定读写声明自动跨图排序。

### 四类绘制需求与证据

下表末列为后续验收建议，未在 Maho 中运行。

| 使用场景 | Maho2 该版本能直接核对的内容 | 建议验证 |
|---|---|---|
| 2D 精灵 | [VFX 的 BuildRenderBatch](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/VFX/Private/VFXModule.cpp#L984-L1005) 导出粒子广告牌和排序结果。可参考批次数据，未找到完整的独立 2D 精灵 RDG 绘制 | 纹理采样、透明混合、层序、裁剪及离屏结果。无需启用 3D 场景 |
| 声明式 UI | [SnapshotViewsForScope](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/UI/Private/UIModule.cpp#L333-L355) 复制可见视图树，[IUIFeatureService](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/UI/Public/UI/IUI.h#L2066-L2076) 定义渲染侧控制接口。未找到对应的项目侧 UIFeature 实现 | UI 单独绘制，也能叠加在精灵或 3D 结果上。验证裁剪、像素缩放和合成顺序 |
| 移动端 3D 前向 | [ShouldCompileMaterialPermutation](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Material/Public/Material/MaterialShaderABI.h#L468-L480) 对 `MobileForward` 明确返回 false。该名称是预留项 | 直接绘制、颜色与深度附件、旋转与前后台恢复。验证不依赖 PC 的间接计数和 Bindless |
| PC GPU Driven | [注册 Feature](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/GPUDriven/Private/GPUDrivenModule.cpp#L690-L698)，[剔除 Pass](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/GPUDriven/Private/GPUDrivenModule.cpp#L6480-L6504) 写入命令与计数，[绘制 Pass](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/GPUDriven/Private/GPUDrivenModule.cpp#L3185-L3192) 以 `IndirectRead` 读取，再执行 [DrawIndexedIndirectCount](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/GPUDriven/Private/GPUDrivenModule.cpp#L3401-L3404) | 核对计算写入到间接读的屏障及实际绘制数。[多重间接绘制和计数](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/GPUDriven/Private/GPUDrivenModule.cpp#L976-L981) 与[可见性缓冲的额外条件](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/GPUDriven/Private/GPUDrivenModule.cpp#L7104-L7118) 分开验证 |

## 下阶段待办

以下是建议的讨论和验证顺序，开发者尚未指定首个后端或授权新系统。

- [ ] **先定范围。** 确认首个目标平台及允许的图形 API、着色器输入与构建方式、VMA 和 shaderc 等依赖的许可。确认 RDG 继续作为 Render 的一部分还是单独迁移，以及首轮需要离屏、单窗口或多窗口的哪几种输出。
- [ ] **核对公共契约。** 对照上游 `IRHI`、`IRHICommandList`、`IRDGBuilder` 及四类真实需求，列出通用能力、可选能力和不支持时的行为。保留可复用的调用方式，明确资源归属、错误传播、帧槽复用和设备失效语义。
- [ ] **验证 RHI 接入。** 获批后先验证设备初始化、离屏提交和结果读回，再核对窗口呈现、调整尺寸、最小化、强制丢失和重新创建。检查显存资源回收以及窗口凭证释放顺序，覆盖启动失败回滚和有在途工作时退出。
- [ ] **验证统一 RDG。** 对照具名、外部、临时资源和读写声明，核查每帧初始化、并行录制与有序提交。用空图、无呈现源、复用帧槽、过期资源、屏障超限、录制失败和跨插件撤销测试边界。最终按上表验证四类绘制可共用同一套图协议。
- [ ] **分平台验收。** 记录图形 API、设备、驱动、构建配置和实际结果。窗口测试通过不能代替图形测试。Apple 仍需 Mac、Xcode 与相应设备。Linux 当前使用 X11 接口，XWayland 仍待实测，纯 Wayland 暂未接入。

### 实现时可直接对照的 Maho 规则

- 应用用 `maho_link_plugins` 声明完整清单，选择唯一实现。消费者只依赖接口。实际使用窗口呈现的插件须声明 Window 依赖以保证逆序停机。纯离屏需求不强制加载 Window。上游 `GetRHI()` 返回裸指针。迁移时，插件通过自身 `Context.Services` 发布服务，消费者用可移动借用覆盖整个访问期。
- 通过 `context.Services.Acquire<IAsyncRuntime>()` 取得借用，判空后用 `ForModule(MAHO_LOGICAL_MODULE_NAME)` 获取自己的上下文。用 `TaskSystem()` 驱动本图，用 `WorkerPool()` 查询并行槽。专用线程用 `FThreadedServer`，外部异步回调用 `TMailbox` 投递数据。参见 [AsyncConsumer](../Tests/Integration/AsyncConsumer.cpp)。
- `RequestStop` 幂等封闭入口，`PollStop` 非阻塞检查任务、回调、捕获和外部引用。启动失败也要安全停止，只有成功启动才会收到 `Shutdown`。不要照搬上游在 `Shutdown` 才向线程提交清理工作的顺序。参见 [WindowPump](../Plugins/App/Window/Private/WindowPump.h)、[生命周期测试](../Tests/Integration/LifecycleTests.cpp)和[表面测试](../Tests/Integration/WindowSurfaceTests.cpp)。

### 后续通用底座线索

场景、ECS、Audio 也要兼顾 2D 与 3D。开发者提出用维度模板和特化表达差异，具体适用范围待各模块讨论。[IECSService::CreateRegistry](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/ECS/Public/ECS/IECS.h#L337-L349) 创建独立数据容器，[WorldPartition](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/WorldPartition/Public/WorldPartition/IWorldPartition.h#L53-L74) 负责网格和分区决策，[Audio 的监听者](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Audio/Public/Audio/IAudio.h#L67-L81) 使用三维向量。应分别核对通用数据容器、空间语义与维度相关参数。资产异步路径可参考 [AssetIO 和完成邮箱](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Asset/Private/AssetModule.cpp#L823-L825) 以及 [PumpCompleted](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Asset/Private/AssetModule.cpp#L1492-L1511)。这些线索不构成本轮依赖或迁移排期。

## 复验与交付边界

从 Maho 仓库根目录分别执行以下命令，任一步失败均先检查输出。

```powershell
cmake --preset windows-development
cmake --build --preset windows-development
ctest --preset windows-development --output-on-failure
cmake --preset windows-shipping
cmake --build --preset windows-shipping
ctest --preset windows-shipping --output-on-failure
```

2026-12-24 冻结复验通过 Windows Development 动态和 Shipping 静态各 42/42。之前的四项专项在两套配置下各连续通过 20 次。Linux QEMU/Xvfb 两配置合计每轮 26 项，连续三轮通过。Android ARM64 两配置编译及 x86_64 模拟器两个应用验证通过。macOS、iOS 仅完成跨目标语法检查，Objective-C++ 使用简化声明。详见[各平台验证范围](WindowSurface.md#验证)。尚无真实 GPU 出图验收结果。
