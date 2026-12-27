# RHI 的公共契约

项目通过 `Maho::RHI` 使用 `IRHI`。后端持有图形 API 的设备、队列、命令缓冲和底层对象，公共接口只传递资源句柄、命令及能力值。替代实现应使用自己的私有对象。窗口表面的借用和撤销仍由 HAL 和 Window 负责。

游戏和一次性工具通过 [FRDGBuilder](../RDG/README.md) 申请资源、登记 Pass 和执行图。迁移示例、压测数据与剩余同步点见[第二轮图形审查](../../../Docs/GraphicsBackendReview.md)。

批量放置由 RDG 给出堆、各项偏移和描述。调用方提供空输出句柄，`CreateAliasedResources` 成功时返回全批句柄。输出已占用时原样拒绝，创建中途失败时撤销本批已创建的资源。`DestroyResources` 按清单一次交给后端，沿用正常的在途引用和延迟回收约定。批次内各项必须分别拥有销毁权，禁止重复释放。

## 编排边界

- 设备驱动方借用 `IRHI`。后端把同一个实例的 `ResourceAccess()` 作为 `IRHIResources` 发布。普通 Feature 和 UIRenderFeature 借用后者，只能访问资源、能力和轻量状态，无法通过这个接口启停设备或提交命令。注册表仍供驱动方显式借用完整服务。
- 由 RenderFramework 决定垂直同步偏好。显式配置优先，其次是可选的 `r.VSync`，默认开启。直接使用 RHI 的宿主通过初始化参数和 `SetVSync` 提出要求。

- RenderFramework 把项目要求和设备能力交给 Feature，向 RDG 传入每张图的队列许可。Feature 声明资源读写和输出需求。
- RDG 编排 Pass，负责裁剪、依赖、队列分配、屏障和最终呈现操作。RHI 报告后端实际启用的能力，校验并执行已经排好的批次，不按厂商推断渲染策略。
- RHI 实现图形 API 要求的队列等待、帧槽完成信号、交换链取图与回收。图形和计算在各自末批独立发出完成信号。复用槽时只等待实际使用过的队列，全局完成序号不会越过仍在执行的旧提交。

## 着色器与能力选择

- `FRHICapabilities::MaxVertexClipDistances` 是设备已启用的逐顶点用户裁剪距离数量上限，0 表示不可用。着色器的使用方在创建管线前核对所需数量。后端只查询并启用设备能力，裁剪平面的选择与坐标变换由绘制方定义。
- [通用 Shader 参数](../../../Docs/ShaderParameters.md)由 C++ 字段生成着色器声明，图形和计算管线共用 `FShaderLayout`。常量写入作用于当前管线，偏移与长度按 4 字节对齐。模板参考值只由 `SetStencilReference` 动态指定。存储纹理用 `BindStorageTexture`，省略 mip 时绑定第 0 级。

- 在初始化成功后读取 `FRHICapabilities::ShaderFormat`。当前默认实现接收 `SpirV`。`Dxil` 和 `MetalLibrary` 是可区分的编码值，当前后端不支持，传入会创建失败。API 版本和原生渲染、屏障路径仅用于诊断。
- `FRHIShaderBytecode` 是调用期只读视图。`FromSpirV(words)` 零复制借用对齐的 32 位字数组。深度专用管线省略片元阶段时传 `{}`。调用方保证代码及入口 `main` 与对应阶段、布局匹配。后端进行格式、对齐、长度和头部检查，完整的程序验证由编译工具链负责。
- 各类绑定独立从逻辑槽 0 开始。着色器的原生绑定编号由对应编译路径和后端匹配。`FRHIGraphicsPipelineState` 仅描述固定状态。后端和离线预热使用完整的 `FRHIGraphicsPipelineDesc`，其中 `Targets` 是已解析的 `FRHIRenderTargetLayout`。只读取生效的颜色格式和混合模式，纯深度布局的颜色数量为零。图内布局由 RDG 推导，设备检查兼容性。持久管线缓存只交换不透明字节，缓存统计区分成功创建、拒绝加载与持久化字节数。
- RDG 以格式和字节内容作为管线缓存键的一部分，命中时直接比较视图。未命中且创建成功后才持有一份缓存副本。
- 先按用途查询能力，再由应用决定是否改变请求。各向异性采样、非实心光栅化、深度钳制、不同 MRT 混合、Bindless、间接绘制和采样数均有独立条件。`bDrawIndirectFirstInstance` 关闭时，GPU 参数中的 `FirstInstance` 必须为零。`bSupportsDirectSwapchainRender` 在无窗口初始化时为假，开启也仍需检查当帧获取结果。
- 不支持的管线和资源创建返回无效句柄。无效的内存需求查询返回零大小。没有隐式缩短 mip 链、缩减布局或把各向异性改为普通采样的行为。`Transient` 只适用于附件，是否驻留片上仍是设备选择。

### 大缓冲与间接命令

- 设备初始化后按 `MaxStorageBufferRange` 和 `MaxUniformBufferRange` 确定单次绑定的最大字节数。偏移须为 `MinStorageBufferOffsetAlignment` 或 `MinUniformBufferOffsetAlignment` 的整数倍。长度传 0 表示从偏移到缓冲末尾，仍受范围限制。可分段绑定更大的缓冲，分段方式由上层决定。
- 编译前可用 `MaxComputeWorkGroupSize` 检查着色器每个线程组的 XYZ 维度，三个维度的乘积不得超过 `MaxComputeWorkGroupInvocations`。`Dispatch` 及 `DispatchIndirect` 的各轴组数则受 `MaxComputeWorkGroupCount` 限制。直接派发先校验三轴上限，任一轴为 0 时不发出命令。
- 绘制参数、派发参数及计数均使用带 `Indirect` 用途的缓冲，偏移按 4 字节对齐。绘制步长默认为一条 `FRHIDrawIndexedIndirectCommand` 的字节数，显式传入时须至少为该大小且为 4 的倍数。参数区须容纳到最后一条命令的末尾。直接指定的绘制条数、计数版的最大条数和 GPU 生成的计数值均不得超过 `MaxIndirectDrawCount`，关闭 `bMultiDrawIndirect` 时该上限为 1。使用 GPU 计数另需 `bDrawIndirectCount`。
- RHI 只在录制时检查已知参数，禁止依赖后端读回或修正 GPU 写入的数据。生产者须保证计数、派发组数、首实例与索引范围有效。RDG 中由生产 Pass 声明写入，消费 Pass 声明 `IndirectRead`。参见[设备限制与间接绘制测试](../../../Tests/Integration/RHIValidationTests.cpp)。

## 录制和提交

- `BeginRendering` 按渲染区域设置视口和裁剪矩形，定制区域须在此后设置。实际绘制时，颜色附件数量、各自格式、深度格式及采样数必须与管线一致。多重采样附件使用自身采样数，解析目标为单采样。
- 只采样深度时用 `ShaderRead`，同时作为只读深度附件时用 `DepthReadOnly` 和 `bReadOnly`。需要保留的深度和模板分别选 `Load`，不可清除或写入。旧版 Vulkan 缓存渲染通道路径在 1.3 之前无法保证只读存储语义时，录制返回 `Unsupported`。
- `CopyBuffer` 和 `FillBuffer` 的零字节请求无操作。缓冲复制的源、目标区间禁止重叠，放在同一堆的不同句柄同样适用。填充的偏移和大小须对齐到 4 字节。`BlitTexture` 要求单采样二维纹理，整数和深度只能用最近邻，深度格式必须相同。
- 只有已映射的 `GpuToCpu` 缓冲可在确认 GPU 完成后直接读回。其余缓冲包括 `CpuToGpu` 需要 `TransferSrc` 和一次同步暂存复制。

`IRHI::GetParallelWorkerSlots()` 返回设备初始化后的实际录制容量。接入 RDG 时至少配置 `Pool.GetParallelSlotCount()` 个槽，包含协助执行的驱动线程。列表持有方通过 `PassCommands()` 借出受限命令接口，Pass 不能从该接口取得列表控制权。

`ReadbackTexture` 只接受可复制的单采样颜色纹理。独立计算队列仍可能访问资源时，传入最近的有效队列完成点，或由调用方先确认相关访问完成。图形队列的复制命令在执行布局转换前等待该点，完成后恢复原布局。具名目标的状态和完成点由 `RDG.ReadbackRenderTarget` 管理。

1. 同一设备只允许成功初始化一次，重复调用会失败。显式停机后可以重新初始化。驱动方开始帧槽后，按各自工作槽单独取得命令列表。先 `Begin`，按需绑定管线，再设置管线使用的描述符，最后 `End`。管线切换会清空待绑定项。单一工作槽不可并发录制。
2. `End()` 返回本次录制的 `FRHIRecordingResult`，`GetRecordingResult()` 可查询当前结果。出现错误时只记录首个错误，后续命令不再执行。仅 `Executable` 为真时可提交其中的 `Handle`。失败后重新取得列表再录制，禁止继续提交部分结果。调用方仍需保证资源寿命、同步、着色器使用及 GPU 产生的间接参数合法。
3. 绘制与计时都必须显式闭合。`ResetGpuIntervals(N)` 后按图形命令提交顺序连续录制 N 对 `WriteGpuTimestamp`。未写满、缺项和乱序会拒绝提交。槽重开后用 `ReadGpuIntervals` 读取纳秒数和可用标记。
4. `GetSwapchainInfo()` 一次返回同一版本的尺寸、格式和旋转。普通帧、逐帧异步计算和独立异步计算的句柄不能混用。帧槽、工作槽、代次和有效录制都须匹配。RDG 遇到录制失败会中止整张图的提交，等待该图的 CPU 任务后读取 `FRDGExecution::GetStatus()` 和 `GetFailure()`。
5. 相关正反例见 [RHIRDGTests.cpp](../../../Tests/Integration/RHIRDGTests.cpp)。公共虚函数和管线描述已变化，所有消费者及实现需同步重新构建。

### 命令列表的有效期

| 获取方式 | 提交入口 | 复用条件 |
|---|---|---|
| `AcquireCommandList(Slot, Worker)` | 同槽 `SubmitBatches` 的图形批次 | 帧槽打开后才能获取，提交被接受后该槽关闭。 |
| `AcquireCommandList(Slot, Worker, ERHIQueueType::AsyncCompute)` | 同槽 `SubmitBatches` 的计算批次 | 需支持帧内异步计算，与图形列表共用帧槽的开闭和复用时机。 |
| `AcquireAsyncComputeCommandList()` | 仅 `SubmitAsyncCompute` | 无需开帧。每份独立录制在提交完成或被放弃后单独复用。 |

- 帧内图形和计算统一使用 `SubmitBatches(Slot, Batches)`。纯图形帧可传一批 `ERHIQueueType::Graphics`，空帧传空批次数组。驱动方先收齐该槽所有工作线程的录制，再提交或重新开槽。重新开槽会放弃该槽未提交的录制。
- `FRHICapabilities::bSupportsAsyncComputeBatches` 为假时，帧内计算列表获取返回空指针，默认后端跳过对应工作槽的命令池创建。独立计算仍可使用。命令列表指针仅借给本次录制，交还后不得访问。跨步骤传递使用录制结果中的 `Handle`。
- 独立列表由同一驱动线程串行获取、录制、检查和提交或放弃。并行录制使用帧内工作槽。提交前要完成 `Begin` 和 `End`。失败的 `End` 允许下一次独立获取自动回收该列表，驱动方须在此之前读完失败诊断。Vulkan 后端最多同时保留 4096 份独立列表，按需分配。
- `DiscardAsyncComputeCommandList(Handle)` 主动放弃尚未提交的独立列表。获取后尚未开始、正在录制和已结束但未提交的列表均可放弃。成功返回 `true`，释放录制引用并立即使句柄失效，无需补调 `End`。帧内列表、过期句柄、重复放弃、正在提交或已提交的列表返回 `false`。
- 独立计算提交未被接受时返回 `false` 和空队列点。若队列已满且设备正常，仍可等在先的提交完成后重试有效列表，或直接放弃。成功时得到 `FRHIQueuePoint`，用 `IsQueuePointComplete` 查询。重新获取列表和回收均不会隐式等待整台设备。

### 批次之间的 GPU 依赖

- 同一次 `SubmitBatches` 内用 `WaitBatchIndex` 标出前面的异队列批次。跨提交时，生产批次置 `bExportPoint`，用 `SubmitBatches(Slot, Batches, Outputs)` 传入与批次数相等的输出空间。成功后仅读取已请求导出的元素。消费批次的 `WaitFor` 接收完整队列点，也能接收独立计算的点。跨队列等待和批次导出要求 `bSupportsAsyncComputeBatches`。
- 仅在整次调用成功后读取输出点，失败会保持输出原值。点表示该批次及同队列更早工作完成的位置。只能比较同一设备、同一队列的 `Value`，设备关闭后所有点失效。不要构造、修改或持久化点。默认的 `{}` 表示无跨提交等待。
- 异队列依赖在 GPU 上等待。同源的两种依赖同时存在时，当前提交内较新的批次已经涵盖先前的点。同队列保留原顺序，调用方仍须显式录制访问屏障与纹理状态转换。点不代表 CPU 已经可以读写资源，也不保证屏幕已显示画面。

### 资源和回收

- `GetCompletedFramePoint` 和 `IsFrameEpochComplete` 检查连续完成的提交前缀，点携带设备代次。`GetCompletedFrameEpoch` 仅用于同一设备生命周期内的数值比较。`IsSlotComplete` 独立检查指定槽，后提交的槽可以先完成。独立计算须检查其队列点。查询无需额外刷新，默认后端在缓存不足时非阻塞尝试查看设备进度。并发争用下可以保守报告未完成，查询本身不会回收资源。一次性工具在最后一次提交后需要确认整台设备完成时应检查 `WaitIdle` 的返回值。
- `FRHIDeferredDestroyQueue` 可按提交序号延迟交还句柄，`Flush` 按一次完成快照稳定筛选到期项，相邻同类缓冲或纹理按批次销毁。所有权在设备关闭前清空。纹理估算字节数按各级格式块、层数、深度和采样数累计，实际分配还受驱动对齐与别名共享影响。

- 资源和命令列表句柄仅供当前设备实例使用。销毁会使原资源句柄失效。默认后端在同一模块内重建设备时延续代次。代次宽度有限，禁止跨设备、模块或长期保存旧句柄。
- 录制直接解析到的缓冲、纹理和管线由列表保活，直到对应提交完成或该录制已放弃。已成功结束的录制仍可在直接引用的资源句柄销毁后提交。后续录制、呈现源等再次查表的操作仍需有效句柄。调用方应保持资源有效直至最后一次查表结束。交换链纹理由呈现端管理。
- 需要设备地址的缓冲须显式选用 `ERHIBufferUsage::DeviceAddress`。着色器可间接引用设备地址或 Bindless 索引。调用方须保证地址、索引和相应资源有效直至最后一次相关提交被接受。注销索引后，默认后端等待相关提交完成再复用索引。裸地址和索引没有代次检查。
- 主机写入使用 `WriteHostBuffers`，仅接受 `CpuToGpu`。调用方负责确保此前访问已结束。批量写入按顺序执行，首次失败时停止，已经成功的写入仍然有效。单项 `WriteHostBuffer` 复用同一入口。设备本地数据由图内 `CopyBuffer` 复制。直接上传单层、单级、单采样的整张二维采样纹理使用 `UploadTextureBlocking`。局部或多层传输用 `CopyBufferToTexture` 与 `CopyTextureToBuffer`，区域以 `TextureOffset` 表示纹理侧偏移。mip 生成只保留录制命令。
- 内存需求返回 `SizeBytes`、`Alignment` 和不透明的 `HeapClass`。大小为零表示查询失败。`Standalone` 必须单独创建。其余类别仅限同一设备实例内比较相等性。创建别名资源须提供有效的堆、合规偏移和相同的堆类别。提前销毁堆会封闭新分配，已创建资源仍持有底层分配。混用附件与采样、存储或传输的纹理在图形和计算队列族不同时使用并发共享，调用方仍须保证访问顺序、状态和内存可见性。
- 成功的 `WaitIdle` 会处理已经满足条件的销毁请求，包括自上次等待以来没有新提交的情况。尚可提交的录制以及仍被引用的资源继续保留。`DeferredDestroyPending` 统计新进入回收队列的条目，`DeferredDestroyQuarantine` 统计上次检查后仍需等待的条目。
- `DestroyAliasingHeap` 和 `DestroyResources` 均不抛出异常。设备故障或停止接收调用时，由设备负责最终清理仍持有的资源。
- `GetResourceInspectStats` 按设备实例累计自有缓冲、纹理与显存堆的创建和实际销毁。批量放置中已登记又回滚的对象也计入。交换链借用图像和内部暂存不计入。为查询放置要求而真正创建的临时对象单列为 `PlacementProbes`。查询不会等待 GPU，并发变化时各字段可独立推进。
- `GetCounters()` 汇总验证错误及警告，其中 `BlockingUploads` 和 `Readbacks` 统计已提交且需等待的暂存传输。直接写入已映射的缓冲与录制列表中的异步复制不计入。独立验证见 [RHILifetimeStress.cpp](../../../Tests/Integration/RHILifetimeStress.cpp)。

## 失败、呈现与停机

- 通过 `GetSwapchainInfo().Surface` 区分不支持呈现、尚未附着、已附着和正在撤销。`AttachSurface` 仅在可呈现且已脱离时接收有效新表面。拒绝时原表面保持不变，候选凭证在返回前归还。先调用 `DetachSurface`，归还所有在途图像并确认 `Detached` 后才能接入新一代。
- `Resize` 的任一维为零时持续暂停呈现，直到显式传入两个非零尺寸。已有取图须先提交或释放，再调整尺寸或更换表面。观察到表面撤销或丢失即停止发放图像，包括原槽的缓存句柄。`HasPresentationSurface()` 此时返回假，已有取图仍须逐槽归还，最后一个归还后完成底层表面释放。

- 驱动方先检查 `BeginFrameSlot` 的结果。只有成功打开的槽位才能获取交换链图像。录制任务须在服务借用结束前完成。每份录制只能提交一次，重复句柄会使整组预检失败。
- `SubmitBatches` 返回本次调用独有的 `FRHISubmitResult`。只有 `Accepted` 转换为真，仍需检查 `Presentation`。预检拒绝为 `Rejected`，后端失败为 `Failed`，已有部分提交为 `Partial`，全部提交后呈现失败为 `PresentationFailed`。后三种均不可重放。RDG 通过 `FRDGExecution::GetSubmitResult()` 保存同一结果，未进入设备提交时为 `NotSubmitted`。未选窗口的应用可以离屏工作。原生图像的获取等待由 `FRHIInitDesc::AcquireTimeoutMs` 控制，零表示轮询，默认 16 毫秒。
- 默认批次的 `Present` 为空。只有最后一个图形批次可以指定输出，且须有命令列表。`Direct` 传入该槽实际取得的交换链纹理，调用方负责写入颜色并转换到 `Present`。`Blit` 传入已转换到 `TransferSrc` 的可线性过滤、单采样二维颜色纹理，后端执行一次全表面缩放。依赖由调用方声明。后端不会因借到图像就自动显示它。
- 已取得直出图像且决定放弃整帧时，用 `ReleaseSwapchainTexture(Slot)` 关闭该槽。Vulkan 后端通过带帧槽围栏的空提交消费获取信号，并在下次取图前重建交换链。放弃后不会显示未定义内容。重建有等待成本，需要直出时尽量晚取图。
- 预检拒绝错误句柄、队列、依赖或输出时，原命令列表仍可在开放槽内重试。设备执行失败或表面已撤销时不能假定原槽仍可使用。
- `GetDeviceFault()` 报告不可继续提交的执行错误。仅 `WaitIdle()` 成功才能按全设备空闲的条件回收资源。部分提交失败后，受影响的帧槽保持占用。先停止使用命令列表并收回所有录制任务，再由设备所有者关闭设备，确认关闭后重新初始化。模块卸载期间允许已有借用结束录制，最终销毁由模块管理器协调。
- 本轮录制、撤销和交叉验证见 [RHI 回归记录](../../../Docs/RHIReliability.md)。其他同步点与已知限制见[第一阶段验收记录](../../../Docs/Phase1Reliability.md)与[渲染和 Gameplay 压测报告](../../../Docs/GraphicsGameplayStress.md)。
