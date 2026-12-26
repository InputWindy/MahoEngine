# RDG 使用指南

[FRDGBuilder](Public/RDG/IRDG.h) 代表一张可执行的图。驱动线程在同一个 Builder 上申请资源、声明 Pass、指定可选输出并执行。一次性程序可以只运行一张图。游戏可以在同一应用帧内连续提交多张图。RDG 不要求窗口、呈现或游戏循环。

## 构建与执行

使用前按项目清单安装 RHI 和 RDG，初始化设备，再调用一次 `RDG->Initialize(WorkerPool())` 并检查结果。服务借用须覆盖整个访问期。下面的例子接收已初始化的服务，`AddBakePasses`、`AddScenePasses` 和 `AddUiPasses` 是项目自己的声明函数，都接收 `FRDGBuilder&` 并返回成功与否。

```cpp
// 一次性程序。项目无须调用 TaskSystem().Advance()。
bool Bake(Maho::IRDGService& RDG)
{
    Maho::FRDGBuilder GraphBuilder(RDG);
    if (!GraphBuilder || !AddBakePasses(GraphBuilder)) return false;
    if (!GraphBuilder.Execute()) return false;
    return RDG.WaitForSubmissions();
}
```

```cpp
// 项目已调用一次 Tasks.Advance(ApplicationFrame)。
// 这里两张图的输出彼此独立。只有需要呈现的图才声明交换链输出。
bool Render(Maho::IRDGService& RDG, Maho::FTaskSystem& Tasks)
{
    Maho::FRDGBuilder Scene(RDG, Tasks);
    if (!Scene || !AddScenePasses(Scene) || !Scene.Execute()) return false;

    Maho::FRDGBuilder Ui(RDG, Tasks);
    return Ui && AddUiPasses(Ui) && Ui.Execute();
}
```

若 UI 需要采样场景颜色，通常让两组 Pass 接收同一个 Builder，在图内传递颜色纹理，最后只调用一次 `Execute()`。这样 RDG 能一起安排依赖、资源复用、跨队列等待和输出。只有调用方决定图的边界。Feature 在 `OnRecord` 中通过 `Context.Builder` 声明，不负责执行或取消整张图。

| 调用 | 约定 |
|---|---|
| `FRDGBuilder(RDG)` | 使用 Runtime 分配给 RDG 的独立任务系统。RDG 只推进自己的任务记录。没有已注册的 Async 上下文时，构造得到无效 Builder |
| `FRDGBuilder(RDG, Tasks)` | 接入已推进的任务系统。需要与 CPU 生产者、消费者建立依赖时使用。声明中不可推进 Tasks，须保活到全部提交收回 |
| `GetGraphId()` | 同一个服务实例内从 1 递增，取消也消耗编号。重新初始化服务不会复用旧编号。失效后返回 0 |
| `GetSlot()` | 本图实际占用的设备槽。每开一张图轮转一次。失效后返回 `SIZE_MAX`。不要用应用帧号或任务槽推算 |
| `Execute()` | 关闭 Builder。成功表示编译并安排了提交。失败或取消时不提交部分图。前一张图执行后可立即开始下一张，已提交的图仍可并行录制 |
| `Abort()` | 放弃声明，释放捕获和已取得的交换链图像。可重复调用。未执行就离开作用域会自动取消 |

同一服务同时只允许一个处于声明期的 Builder。移动会转移执行权，关闭和停机使旧 Builder 失效。回调和捕获对象析构期间禁止重入建图、等待、执行或关闭服务。驱动线程在等待任务时也可能执行回调。

## 资源和同步

- `CreateTransientTexture`、`CreateTransientBuffer` 创建图内逻辑资源。带初值的 CPU 可写临时缓冲立即复制输入字节。只给存活资源分配物理存储。图句柄限本图使用，跨图时须重新导入持久资源。
- `ImportRenderTarget` 取得当前槽的具名目标。每个槽有独立实例。同图首次导入后固定版本。需要驱动侧读回时，在执行前保留 `GetSlot()`，待结果就绪后用该槽查询目标。后续图复用该槽时可能覆盖结果。
- 通过 `ImportExternalTexture`、`ImportExternalBuffer` 重新导入同一物理对象时，由调用方保活并传入真实初态。对同一图形队列，下一图可按前一图的结束状态声明转换。**跨图不会自动为外部资源推导跨队列同步。** 有此类依赖时，把相关 Pass 放进同一张图，或由资源所有者先保证 GPU 访问与内存可见性。CPU 提交顺序本身无法提供这一保证。
- `AddPass` 的声明回调在驱动线程运行。录制回调只能用 `FRDGPassContext` 解析该 Pass 声明过的句柄。没有可见输出的必要副作用须标记 `NeverCull`。录制代码应按值捕获所需数据，避免借用声明期局部对象。
- `ReadCpu`、`WriteCpu` 等访问声明仅在选定的任务系统内生效。`DependsOnCpuTask` 只接受显式传入的 Tasks 所生成的有效句柄。切换任务系统会先收回前一系统的 CPU 提交任务。通常连续使用同一种构造方式即可。
- 默认离屏。需要显示时，选择 `SetPresentSource` 的拷贝路径或 `ImportSwapchainTexture` 的直绘路径。两者互斥。只有需要改写槽内持久资源时才显式 `WaitForSlot()`。纯声明、录制及常规提交无需全设备空闲。
- `WaitForSubmissions()` 汇总自上次收回以来的异步录制和提交失败，包含已轮转的槽。它只等待 CPU 任务。`GetLastSubmitTaskHandle()` 仅对显式传入 Tasks 的图有效。`LastSubmitSucceeded()` 只表示最近打开的图的结果。读回、呈现状态及 GPU 完成按 [RHI 契约](../RHI/README.md) 单独确认。即使后续建图失败，退出时仍须收回已提交的工作。

## 诊断和测试

`FRDGGraphOptions` 逐图控制异步计算和 GPU 计时。`GetLastCompiledGraphSnapshot()` 返回最近一次成功编译并安排提交的图。`GetLastGraphGpuTimings()` 在槽复用时发布计时，结果的 `GraphId` 可能早于快照。Inspect 的 `/render/rdg` 分别报告 `graph.graphId` 和 `gpuTimings[].graphId`。应用帧统计只采样最近可用结果，不会重复计入同一份计时。

- [RDGGraphStress](../../../Tests/Integration/RDGGraphStress.cpp) 覆盖无应用帧的 GPU 拷贝、同帧多图、跨图缓冲交接、任务归属、取消和重入。
- [RHIRDGTests](../../../Tests/Integration/RHIRDGTests.cpp) 覆盖实际窗口多图呈现、导入失败恢复、CPU 依赖与 GPU 读回。
- [RenderFrameworkPrunedTests](../../../Tests/Integration/RenderFrameworkPrunedTests.cpp) 和 [UIRenderFeatureTests](../../../Tests/Integration/UIRenderFeatureTests.cpp) 覆盖同一应用帧内多次绘制及取消后重试。
