# RDG 使用指南

[FRDGBuilder](Public/RDG/IRDG.h) 表示一张图。构造、申请逻辑资源、登记 Pass 和声明输出只产生 CPU 数据。多张图可以在不同线程同时构建，同一个 Builder 只交给一个线程修改。构建完成后由驱动线程决定执行顺序，调用 `Execute(Tasks)` 时才接入任务系统。

先在 RHI 初始化参数中设置 `ParallelWorkerSlots = Pool.GetParallelSlotCount()`，再调用 `RDG.Initialize(Pool)`。容量要包含可能参与录制的驱动线程。设备的 `GetParallelWorkerSlots()` 不足时，RDG 会拒绝初始化。传给 `Execute` 的任务系统必须使用这个物理线程池。

## 声明参数与录制

推荐用[通用 Shader 参数](../../../Docs/ShaderParameters.md)声明计算和光栅 Pass。编译产物决定实际参与读写的字段。图注册时检查资源、快照和管线归属，自动绑定着色器和附件，回调只处理派发或绘制。复制、清除及特殊命令仍可使用显式声明和受限命令接口。

用 `MAHO_RENDER_TARGET_BINDING_SLOTS()` 声明一组颜色、深度和模板附件。`PrepareGraphicsPipeline` 只接收着色器和 `FRHIGraphicsPipelineState`。`AddPass` 从槽位推导兼容布局，驱动线程在 `Execute` 裁剪后为存活的类型化光栅 Pass 准备实际管线。动态材质使用 `AddPass(Name, Slots, SetupFn)`，在声明回调中按 RDG 给出的布局选择材质管线。两条路径都由 RDG 管理附件的读写声明和渲染范围。

## 谁能执行图

- 驱动方持有 `FRDGBuilder`，负责执行或取消。可以把 `Graph.View()` 传给只需声明资源、快照、Pass 和输出的函数。
- RenderFramework 在 `FRenderFrameContext` 中向 Feature 借出 `FRDGGraphView&` 和 `IRDGPipelineCache&`。后者仅可请求图形或计算管线，缓存拥有句柄。两者限本次声明期间使用。不要保留上下文、从中接管图或在录制中调用服务。
- 录制回调的 `CommandList` 是 `IRHIPassCommands&`。可绑定、绘制、派发和复制，命令列表启停、时间戳、资源转换、别名屏障和提交由 RDG 处理。只可在本次录制中使用已声明的图资源，禁止捕获图外物理句柄绕开声明。视图限制公开操作，C++ 不会检查闭包中额外捕获的对象。

## 两条流水线如何协作

假设主视图要采样一次场景捕获。先在已初始化的 RDG 上创建共享目标。两个声明函数都在自己的 Builder 上调用 `ImportRenderTarget("Capture")`，一个声明写入，另一个声明采样。它们可以先后声明，也可以各自交给项目的任务，驱动线程在两份声明完成后再执行。

```cpp
// RDG 已在设备初始化后调用 Initialize(WorkerPool())，服务借用覆盖整个使用期。
// 一次性工具只需推进一次。游戏由项目每个应用帧统一推进一次。
Tasks.Advance(1);
if (!RDG.CreateOrResizeRenderTarget("Capture", Desc, Maho::ERDGTargetStorage::Shared))
    return false;

Maho::FRDGBuilder Main(RDG);
Maho::FRDGBuilder Capture(RDG);
if (!Main || !Capture || !DeclareMain(Main) || !DeclareCapture(Capture))
    return false;

const auto Producer = Capture.Execute(Tasks);
if (!Producer) return false;
const auto Consumer = Main.Execute(Tasks);
// 一次性工具在此收回任务。连续渲染时可以继续执行其他图，稍后再收回。
const bool Submitted = RDG.WaitForSubmissions();
return Consumer && Submitted;
```

如果 UI、精灵、场景和反射探针在同一张图中，直接把同一个 Builder 传给各声明函数，图内句柄可直接传递。互不依赖的分支无需人为添加等待。需要分别构建或更新频率不同的流水线可以使用独立图，通过持久资源交接。更新频率和采样哪一版由上层决定。若要在更新探针时继续采样上一版，应显式保留两个不同的物理目标。

## CPU 任务和 GPU 顺序

1. `AddPass` 的 setup 当场在声明线程运行。声明完整读写、目标状态和可用队列。没有可见输出但有必要副作用的 Pass 标为 `NeverCull`。一个 Pass 对同一资源的多次访问合并，状态变化要拆成多个 Pass。访问方向、资源用途、格式和选定队列必须兼容。例如普通着色器读缓冲要求 `Storage` 用途，常量缓冲应声明 `UniformRead`。非法访问使构图失败，即使该 Pass 最终会被裁剪。
2. `Execute` 消费 Builder。驱动线程裁剪、推导读写和状态转换依赖、分配临时资源并规划批次。每个录制任务在提交数组中有固定位置。互相依赖的两个 GPU Pass 也可以同时在 CPU 上录制。录制回调仅可从自己的 `FRDGPassContext` 解析已声明句柄。
3. 驱动线程收回同槽上次的 CPU 提交，派发 `RDG.AdmitSlot` 等待设备槽。裁剪、存活管线准备和分配规划可先执行。仅在需要 `OnSlotReady` 或直绘时，驱动线程才在放置完成后、推导屏障前等待本槽并执行回调和取图。编译失败可能不进入回调。冷态的设备调用仍可能与槽准入在同一后端线程上排队。非空的存活 Pass 列表只调用一次 `FTaskSystem::ParallelFor`。每块等待槽就绪，然后顺序录制分给自己的 Pass。不同块及不同图可以并行，驱动线程等待时也可参与。提交任务依赖录制的唯一完成句柄、必要的计时读取和上次提交。空图跳过录制，提交任务直接依赖槽就绪。
4. RDG 按计划提交，录制结束顺序不改变批次顺序。同队列用命令顺序和内存屏障，异队列在图内指定前驱批次，跨图用 [RHI 队列完成点](../RHI/README.md)。呈现路径单独处理窗口取图、最后一次写入和交还。实际 GPU 重叠取决于设备、队列和资源争用。

例如，Pass A 向临时缓冲写入数据，Pass B 将它复制到输出。只要两个回调读取的 CPU 输入已就绪，就可以同时把 `FillBuffer` 和 `CopyBuffer` 录到各自的命令列表。B 录制时只需要缓冲句柄和复制范围，GPU 执行复制时才读取内容。若复制范围由另一个 CPU 任务计算，声明方须先等该数据就绪并冻结范围，再把它交给 B。

## 跨图等待范围

跨图等待按消费顺序插入。同一队列上，先提交无需等待的前缀，遇到来自另一队列的更新完成点才开始新批次。比较的是提交顺序和批次顺序，逆序执行的图仍可正确合并。等待本图的远端批次已经覆盖远端队列更早的图。图内保持声明顺序，不把后面的无关 Pass 重排到等待之前。当前仍按物理资源整体跟踪。

`FRDGCompileStats::CrossGraphWaitBatchCount` 统计规划时需要外部完成点的批次数。独立的未决读者分别保留等待，同一提交内重复使用归并。只有确定没有执行的失败读者可在提交时跳过。设备提交抛异常、报告失败、部分完成或呈现失败且提交结果不可复用时，RDG 停止后续提交和读回。汇总错误不会恢复状态。排空并重新建立有效的设备和 RDG 后才可继续。独立的窗口尺寸变化按已接纳提交的 `Presentation` 处理。

## 声明时关联提交结果

需要跨图历史的提供方可在声明时调用 `Graph.SubmissionTicket()`。复制返回值只共享本图原有的提交记录，不持有图、Pass 或外部历史对象，不能执行、取消或等待图。空票据与取消后的票据均返回 `Invalid`，后者仍有身份。用票据相等判断是否来自同一提交，槽号和任务号可能复用。

| 查询 | 语义 |
|---|---|
| `GetStatus() == Pending` | 尚在声明或异步提交中。`IsScheduled()` 区分两者。 |
| `Invalid` | 没有票据，或本图在调度前取消、被拒绝。 |
| `Accepted` | 提交已接纳。GPU 完成和呈现结果需另查。 |
| `Failed` | 调度后失败。用 `GetFailure()` 和 `GetSubmitResult()` 判断失败位置及可能写入的范围。 |

`FRDGExecution` 沿用这份结果并额外提供 CPU 任务句柄。票据存续期间须保留 RDG 服务借用。不同历史所有者按各自的写入、失效与退出规则处理，参见[跨图状态确认](../../../Docs/RenderHistory.md)。

## 录制只读 CPU 快照

`AddPass` 的声明函数可以整理数据。它必须返回非空的 `FRDGExecuteFn`。录制函数须能以 const 方式调用且返回 `void`，返回 `bool` 的录制函数无法编译。setup 返回 `{}` 表示构图失败。只需要状态转换时显式返回 `[](const FRDGPassContext&) {}`。录制抛出异常会使整图提交失败。录制期间只能读取已冻结的输入，使用私有临时变量和自己的命令列表。禁止在回调间传递 CPU 结果、写回游戏对象、调度下游工作或等待其他录制任务。分块大小、线程和回调顺序都没有保证。需要 CPU 计算时，在图外用项目的任务系统先组织它们。多个生产者可以并行，等待最后一个必要的生产者即可。

小数据按值捕获，单个 Pass 的大数据可以移动到闭包中。跨图共享时，调用方可按值捕获 `std::shared_ptr<const T>`。同一张图的多个 Pass 共用只读数据时可以用 `AllocObject<T>`。

### 图内共享快照

`Graph.AllocObject<T>(args...)` 在声明线程上原地构造一个对象，返回地址稳定的 `const T*`。如同 [冻结输入测试](../../../Tests/Integration/RHIRDGTests.cpp)，只把指针按值捕获到各个录制回调中。下面的 `Output` 是本图已经导入的目标缓冲，`Values` 是生产者已填好的数组。

```cpp
const auto* Packet = Graph.AllocObject<std::array<std::uint32_t, 32>>(Values);
if (!Packet) return false;
for (std::size_t Index = 0; Index < Packet->size(); ++Index)
{
    if (!Graph.AddPass("Fill", [Output, Packet, Index](IRDGPassBuilder& Pass) -> FRDGExecuteFn
    {
        if (!Pass.WriteBuffer(Output, ERHIBufferState::TransferDst)) return {};
        return [Output, Packet, Index](const FRDGPassContext& Context)
        {
            const auto Word = (*Packet)[Index];
            Context.CommandList.FillBuffer(Context.GetRHIBuffer(Output), Index * sizeof(Word),
                                           sizeof(Word), Word);
        };
    })) return false;
}
```

- 构造参数可以移动。对象本身无需支持复制或移动，须可无异常析构。支持超额对齐和非平凡析构。可在声明 Pass 前或在 setup 内分配。不要在构造或析构时重入 RDG。
- 构造、分配或登记失败会返回空指针并使本图构建失败，已有对象仍会统一清理。失效或已有错误的 Builder 不再构造对象。移动 Builder 会转移它的图和对象，移动赋值还会先取消目标的旧图。
- 只能在本图内借用指针。交给 `Execute` 后，外部不要再访问指针，禁止跨图、手动释放或作为 GPU 地址使用。取消、构建失败和服务关闭都会回收对象。已调度的图在录制及其闭包清理后、提交任务完成前逆序析构对象，包含空图、全部裁剪及录制失败。无需等渲染槽再次使用或 GPU 空闲。
- 析构可能在声明线程、驱动线程或工作线程执行。析构不得阻塞、依赖线程亲和性或要求已卸载的模块。定义快照类型和删除函数的模块须保活到图取消或 CPU 提交任务完成。
- 使用标准 C++ 的唯一所有权。每个对象单独分配，图维护持有者列表，Pass 捕获指针不增减对象引用计数。这里的 CPU 存储与 RDG 临时 GPU 资源池互相独立。
- C++ 的 const 可调用约束会拒绝仅能以可变方式调用的录制闭包。指针、引用、`span`、`string_view` 以及对象内部的间接引用仍须由使用者保证只读和有效。把指针复制进闭包不会冻结它指向的数据。
- 从外部借用的快照要保活到本次 CPU 录制结束，可以用 `Tasks.Wait(Result.Task)` 或 `WaitForSubmissions()` 确认。图未执行时须保活到取消或销毁。GPU 资源遵守下文更长的使用期限。
- 分块只改变 CPU 任务的数量。每个存活 Pass 仍有独立命令列表和确定的提交位置。任一录制失败会拒绝整张图，已派发的工作仍须收回。外部不可依赖录制回调必然执行。

## 资源与寿命

- `CreateTransientTexture` 和 `CreateTransientBuffer` 的句柄限本图使用。带初值的 CPU 可写缓冲在声明时复制输入字节，只对存活资源分配物理存储。不要在录制回调里引用已经结束的声明期局部变量。
- 具名目标默认 `PerSlot`，各渲染槽各有一份。显式 `Shared` 时所有槽共用一份。首次导入固定该图使用的版本。调整尺寸、改变存储方式或删除名称不会使在用的旧版本失效。
- `ImportExternalTexture` 和 `ImportExternalBuffer` 需要资源所有者保活至最后一次 GPU 使用结束。首次使用要提供真实初态和有效的首读内容。编译时若无该物理版本的历史，会校验初态和描述是否相容。有历史时按跟踪状态接续。之后按物理句柄和代次追踪，图名、声明顺序和应用帧号都不参与匹配。当前按整张纹理或整个缓冲区跟踪，独立子区间也可能产生等待。图外直接使用资源时，所有者须保证互斥和状态恢复。
- 跨图的写后读、读后写、写后写和纹理状态变化按执行顺序推导。即使允许丢弃内容也须满足原有访问的顺序。尚未确认的提交会被后继图引用，前驱失败时依赖该次预期状态的提交也会失败。后续图可从最后成功的状态继续。共享同一个只读输入且布局不变时，一张图的录制失败不影响独立读者。后续写入仍要等所有相关队列上已接受的读者。上层决定是否重试。
- `GetSlot()` 是逻辑渲染槽，声明时不占用设备槽，不能据此立即改写映射内存。需要写入槽专属持久资源时用 `OnSlotReady` 注册驱动线程回调。在执行阶段确认该槽就绪后运行，回调失败会中止本图。
- 未指定输出时离屏执行。需要显示时选 `SetPresentSource` 拷贝或 `ImportSwapchainTexture` 直绘，二者互斥。声明只保存窗口快照，直绘在执行时取图并核对尺寸、格式与旋转。放弃未执行的图不取图。
- `Abort()` 或析构释放未执行的声明与捕获。移动转移执行权。不得在回调或捕获析构中重入执行、等待和停机。停机前先结束所有声明线程，收回已提交工作，释放 Builder、任务结果和服务借用。调用方传入的任务系统必须活到最后一次收回，切换任务系统会先收回前一系统的 CPU 工作。

### 具名目标读回

驱动线程在图执行调用之外用 `RDG.ReadbackRenderTarget(Name, Slot, Width, Height, Pixels)` 同步抓取当前版本的第 0 层、第 0 级。要求支持 `TransferSrc` 的单采样 RGBA8 或 BGRA8 目标。返回值为假时宽高归零，像素清空。未使用、刚换代、最近访问提交失败或状态未知的目标都不能读。仅导入后被裁剪不会解除失败状态。

RDG 按物理版本等到关联 CPU 提交结束，复制使用实际布局并恢复它，必要时在 GPU 等待计算队列的完成点。共享目标可由其他槽写入。读回仍须等复制完成，不调用整机 `WaitIdle()`，也不消费 `WaitForSubmissions()` 中的错误。Inspect 直接使用这个接口。高频数据转移可在图里声明复制 Pass。

## 临时资源复用

逻辑句柄属于一张图，物理资源由 RDG 按渲染槽保留。调用方仍须在读取前提供有效内容，不能依赖上次使用留下的数据。需要跨图保留内容时用具名目标或导入持久资源。

- **图内共享显存**。编译器根据存活区间、队列和设备放置要求选择堆及偏移。即使两项可以使用同一段内存，也会分配不同的物理对象，在切换用途时保留别名屏障。放置输入完全一致时复用该槽的上次布局，读写依赖、资源状态和批次仍逐图推导。
- **跨图复用对象**。按槽、物理堆、偏移和完整资源描述查找，调试名称不参与。独立分配的资源和 CPU 可写缓冲也按槽复用。声明时复制的初值每次提交前都要重新写入。编译可以与槽等待重叠，录制和写入须等该槽先前使用的队列完成。
- **扩容与回收**。堆不足时创建新堆，退还旧堆上的对象，再退还旧堆。闲置达到 64 个执行序号的条目在所属槽下一次分配阶段清理。计数按图执行顺序推进，单纯声明或取消不推进。更换尺寸、格式、排布、并发需求或长时间闲置都可能触发创建或销毁。关机时清空池。

### 如何读统计

| 要回答的问题 | 查看对象 |
|---|---|
| 本图复用了多少显存 | 比较 `UnaliasedTransientBytes` 与 `AliasedHeapBytes`。只统计参与放置的资源及其所需布局大小，包含对齐影响。实际常驻容量可能更大 |
| 旧堆和旧对象各命中了多少次 | `GetLastCompileStats().Transient` 分别列出 `Heap`、`Texture`、`Buffer` 的创建、复用和退还次数。`GetTransientStats()` 返回本次初始化以来的累计值，包含已失败构图的分配活动 |
| 是否省下放置工作 | `bReusedPlacementPlan` 表示布局命中。`PlacementQueryCount` 表示实际向设备查询的次数。布局命中仍须核对具体对象的描述 |
| 设备是否还在创建或回收 | 取 RHI 的 `GetResourceInspectStats` 前后差值，另查 `PlacementProbes`。RDG 退还所有权后，设备可能在 GPU 完成时才释放 |

Inspect 的 `/render/rdg` 提供 `compileStats.transient`、`compileStats.reusedPlacementPlan`、`compileStats.placementQueryCount` 和 `transientTotals`。`/render/rhi` 的 `resources` 提供设备计数。测试可在预热结束与测量结束时分别收回提交、等待设备完成再采样，正常绘制无需为此逐图等待。

## 结果与诊断

`Execute` 和 RenderFramework 的 `RenderFrame` 返回有效的 `FRDGExecution` 表示已安排任务。同步构图失败返回无效结果。极端情况下任务登记抛异常时，任务系统可能已等待实际提交结束，调用方没有拿到任务句柄。遇到无效结果时，提前取得的提交票据仍可区分是否已调度，不得盲目重放。`OnAfterScheduleInline` 在安排成功后运行，此时录制或提交仍可能失败。保留结果期间须持有服务借用。可对单张图调用 `Tasks.Wait(Result.Task)`，再检查 `Result.GetStatus()`。状态独立于槽复用。只有 `Accepted` 表示 RHI 接受了提交。检查 GPU 完成和呈现结果须另用设备接口。

`WaitForSubmissions()` 汇总上次收回以来的全部录制及提交失败，包括已复用的槽。即使后续构图失败也要收回已经安排的任务。单图用各自的结果。仅当状态为 `Failed` 时，`GetFailure()` 提供准入、依赖、录制、上传或提交阶段。录制失败包含首个观测到的 Pass 声明索引和录制错误，索引不可用时为 `UINT32_MAX`。快照按执行顺序更新，GPU 计时在复用槽时读取，可用 `GraphId` 关联结果。当图按逆序执行时，较新的执行可能具有较小的图号。

[并发与寿命测试](../../../Tests/Integration/RDGGraphStress.cpp)覆盖并行建图、逆序执行、双图录制重叠、取消与故障恢复。[跨队列测试](../../../Tests/Integration/RDGQueueStress.cpp)覆盖真实缓冲区与纹理的数据回读、共享目标切换和失败回滚。[窗口测试](../../../Tests/Integration/RHIRDGTests.cpp)覆盖离屏、拷贝呈现和直绘。
