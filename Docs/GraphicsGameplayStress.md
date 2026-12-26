# 渲染与 Gameplay 可靠性压测

这里保留第一轮的结果和当时的调用方式。当前接入契约及后续验证见[第二轮图形审查](GraphicsBackendReview.md)。

本轮从 `d1a46bb` 开始。先在独立工作树上跑原实现，复现问题，再在同一集成分支上迁移接口、消费者和测试。所有记录均来自本地 Windows x64。冻结的 Engine、Common、Window 和 Input 没有改动。

## 接口边界与迁移

**RDG 编排绘制，RHI 抽象图形后端。** 项目负责选择画面和质量要求，Feature 声明读写与输出。应用可独立提交离屏计算，无需窗口或呈现目标。

| 层次 | 决策与保证 | 已删除的重复输入或隐式行为 |
|---|---|---|
| [RenderFramework](../Plugins/Graphics/RenderFramework/Public/RenderFramework/RenderFramework.h) | 解析项目的硬要求与软偏好。硬要求缺失则初始化失败并回滚。逐帧向 RDG 传递队列许可 | 不再从队列族、时间线信号量推测能否异步提交。不再接收第二份 Advance 结果 |
| [RDG](../Plugins/Graphics/RDG/Public/RDG/IRDG.h) | 在许可内分配队列，计算资源活跃期、依赖、屏障与批次，指定哪个图形批次以何种方式呈现 | 不再索取另一份帧槽总数或取模 CPU 任务槽。不再全量复制具名目标。图内没有 Vulkan 路径选择 |
| [RHI](../Plugins/Graphics/RHI/README.md) | 报告后端已启用的操作、资源约束，校验并执行既定命令、同步与呈现请求，跟踪 GPU 完成 | 不再按移动芯片厂商猜测渲染偏好，不再因借到图像就呈现，不给计算批次改队列。删除旧的单队列提交入口 |
| [Material](../Plugins/Graphics/Material/Public/Material/IMaterial.h) 与 UI | 在实际需要更新时使用 RDG 的渲染槽。区分已就绪、槽忙及上传失败，保留失败范围可重试 | 删除重复帧槽配置、无效槽取模和无条件等待。UI 有可绘内容且准备成功后才取直出图像 |

### 调用方需要改动

- 所有实现和消费者需要一起重新编译。公共虚表、句柄代次、批次结构和 Inspect 能力字段均有变化。没有旧接口转发层。
- 初始化 RHI 时确定 `FramesInFlight`，随后 `RDG.Initialize(Pool)`。驱动线程先 `Tasks.Advance(FrameNumber)`，再调用 `RenderFrame(Tasks, Params)`，或在独立使用 RDG 时调用 `RDG.BeginFrame(Tasks, QueuePolicy)`。后者默认允许可用的异步计算，显式 `GraphicsOnly` 对初始标记和 setup 内的 `SetFlags` 都生效。
- 通过 `Frame->GetFrameSlot()` 获取本帧渲染槽。写入映射资源前若返回 `SlotBusy`，仅等待 `Frame->WaitForSlot()` 成功后重试。失败应中止本帧。无待写入内容时无需为上传等槽。
- `Frame.Submit()` 表示图已编译并安排提交。测试需分别检查提交任务结果、`GetLastPresentationResult()` 和 GPU 完成。要汇总多帧提交失败用 `WaitForSubmissions()`。不要把最新一帧的成功当成前一帧也成功。
- 直接使用 RHI 时，在 `BeginFrameSlot` 成功后调用 `AcquireCommandList(Slot, Worker, Queue)`。唯一帧提交入口为 `SubmitBatches(Slot, Batches)`。默认离屏，空帧传空数组。最后一个图形批次的 `Present` 可指定 `Direct` 和所借图像，或 `Blit` 和准备好的拷贝源。用 `ReleaseSwapchainTexture` 放弃取图，不补交空白画面。
- 独立计算使用无槽的 `AcquireAsyncComputeCommandList()`，未提交时可 `DiscardAsyncComputeCommandList(Handle)`。它与帧内跨队列能力互相独立。设备只支持一条可用队列时，显式帧内异步请求应被拒绝。
- Inspect 输出 `asyncCompute`、`lazyAllocation` 代表可用操作或资源条件。GPU 是否采用分块渲染不能由厂商名称或这两个字段推出。

## 压测结果

### 多队列和真实窗口

[队列压力测试](../Tests/Integration/RDGQueueStress.cpp)覆盖原生路径、强制旧同步路径、关闭帧内异步、关闭时间线四种配置。逐例检查图快照和 GPU 回读。开启同步验证后，原实现即使数据相同仍触发 **8 条验证错误**。

| 场景 | 原实现 | 当前保证 |
|---|---|---|
| 计算写入后，图形先读并切换布局，计算再次读 | 第二个读取与布局转换竞争 | 把实际布局变化视为写操作。后继读取依赖转换，转换也等待先前读者 |
| 颜色附件在另一队列读取 | 计算队列上保留了无效的颜色附件访问位 | 成对限制阶段与访问掩码。混合用途贴图按实际可访问队列创建共享资源 |
| 96 次相同状态的存储缓冲读写 | 192 个缓冲屏障 | 96 个。保留覆盖写、跨队列依赖和内存别名屏障 |
| 256 个交替但独立的图形与计算 Pass | 每个 Pass 都开启批次 | 真双队列合成 2 批，强制单队列为 1 批。出现外部等待时才切分 |
| 先借图像再取消 | 后端可能呈现未定义内容 | 消费获取信号并通过槽围栏跟踪，退役旧交换链，连续取消 4 次后可再次绘制 |
| 无内容的直出或新建拷贝源 | 只声明布局转换也可能提交 | 首次直出必须由图形队列写颜色附件。未初始化的拷贝源须先声明写入 |
| 错误输出后修正并重试 | 命令在呈现校验前已消费 | 输入预检通过才消费命令。故障注入覆盖提交失败、部分提交、围栏等待和空闲确认失败 |

共享模式的依据是 Vulkan 对共享队列族和独占所有权转移的要求。附件用途本身不能证明图像只会由图形队列访问。[VkSharingMode](https://docs.vulkan.org/refpages/latest/refpages/source/VkSharingMode.html)、[VkImageCreateInfo](https://docs.vulkan.org/refpages/latest/refpages/source/VkImageCreateInfo.html)

两个队列均按顺序提交。每批最多记录另一条队列中最后一个必要前驱，拒绝同队列、自身、未来和越界依赖。后端仍要处理取图信号以及所有队列完成后才能复用的帧槽围栏。将来若增加第三条独立队列，须重新评估此前提。

[窗口集成测试](../Tests/Integration/RHIRDGTests.cpp)还发现两项在重构过程中暴露的问题，单独记账，没有计入原始的 8 条错误。

1. 开启窗口同步验证后，拷贝呈现发生 5 次获取图像与首次布局转换的读后写冲突。首次转换的源阶段现在衔接获取信号的等待阶段，直出用颜色附件阶段，拷贝用传输阶段。没有增加设备空闲等待。
2. 将前一帧录制延迟 25 ms，下一帧立即取直出图像，前帧的拷贝提交失败而后帧可成功。RDG 现在仅在直出取图前等待上一次带输出的 CPU 提交任务。离屏录制和未取图的帧无需此等待。

### 帧图、寿命和上传

[帧图压力测试](../Tests/Integration/RDGGraphStress.cpp)在原实现得到 30 次失败断言，其中包括重复重建的检查。验证层错误数为零。这些断言属于以下几类。

- 相邻槽同索引同代次的旧纹理和缓冲会解析到新对象，甚至替换呈现源。12 轮停机重启中，遗留帧 12 次都能影响下一次作用域。现在使用跨槽递增的 64 位帧代次，移动和关闭时解除旧帧关联。
- 先外部后具名导入同一纹理时曾产生两个节点且没有写后读依赖。现在两种顺序均为一个节点和一条依赖，首次导入时固定本帧目标，拒绝相互矛盾的描述和初始状态。
- 空 setup、抛异常、生命周期重入均须使本帧构建失败，禁止把前面已经声明的部分工作提交。无窗口时保留真实空尺寸。
- 8192 个无用分支和 4 个必要 Pass 混排，回调只执行 4 次。逆序标记存活工作，再为存活 Pass 建依赖。保留只读副作用和可能为局部写入的前序操作。诊断快照按需展开。
- CPU 双槽与 GPU 三槽连续提交 96 帧，不逐帧等待，渲染槽各使用 32 次。槽号来自帧序号与 RHI 环深，不能对 CPU 槽号再次取模。

[资源与列表压力测试](../Tests/Integration/RHILifetimeStress.cpp)原先有 8 类断言失败，验证层错误与警告均为零。覆盖未开槽、已关闭槽、已录未交资源、无效堆、阻塞上传计数、独立列表保留与回收、设备重建。

- 原实现 24 轮中均丢失尚未提交的另一份独立录制，4096 次失败录制后池耗尽。现在分别跟踪录制持有、提交和 GPU 完成，独立池也覆盖 4097 次主动放弃。
- 每轮 192 帧创建并销毁 3072 个缓冲，检查跨槽保活、销毁后的句柄拒绝以及最终回收。32 次阻塞纹理上传原来记为 0，现在逐次统计。直接映射写入不计入阻塞上传。
- [材质故障测试](../Tests/Integration/MaterialTests.cpp)使用测试专用后端只拒绝第一次上传。没有再次修改参数，重试后 GPU 回读仍须与初次写入一致。生产后端不含注入逻辑。

### Gameplay

[固定种子压力测试](../Tests/Integration/GameplayStress.cpp)使用 `0x62A41E37`。2D、3D 各驻留 32768 个实体，8 轮共回收 65536 个，每个维度的 384 次查询用独立全扫描核对。各重建世界 32 次。3D 另测 4096 次原点重定位与 32 次预期失败。

| 场景 | 原实现 | 修改后 |
|---|---|---|
| 只删除边界组件，保留实体 | 首次读取游标为零时漏报溢出。删除 4096、4097、32768 个组件后，分别残留 0、1、28672 次过期命中 | 刚好覆盖事件窗口时正常增量更新。超出窗口时报告溢出并重同步，两个维度的残留均为零 |
| 8192 个场景节点删除一半 | 仅剩 4096 个可见节点，GUID 索引仍有 7509 项 | 溢出恢复共用正常删除的索引清理逻辑，保留 4096 项。重用 GUID 时保留新实体并修正后代深度 |
| 极大、极小半径和相切边界 | 有限半径 `2e19` 内的中心点漏检 | 用双精度计算距离平方，中心命中 1 次。另验极小半径、相切及非有限输入 |

## 实测与复现

Windows x64，NVIDIA GeForce RTX 5070，Vulkan 1.3。Development 动态链接，窗口和队列用例开启 Vulkan 同步验证。Shipping 静态链接，靠断言、确定性回读和生命周期计数校验。每套配置的 3 次队列测试共检查 22476 个执行 Pass，逐例回读不匹配数为零。原生双队列和旧同步路径均测到跨队列执行，禁用路径通过后端开关模拟。

| 工作负载 | 原 Development | 当前 Development | 当前 Shipping |
|---|---:|---:|---:|
| 开帧，无目标，P50 / P95，μs | 1.30 / 5.40 | 1.20 / 2.20 | 1.50 / 3.00 |
| 开帧，64 个目标取 1 个，P50 / P95，μs | 3.80 / 10.70 | 1.30 / 2.40 | 1.60 / 3.10 |
| 开帧，512 个目标取 1 个，P50 / P95，μs | 17.90 / 38.00 | 1.40 / 2.70 | 1.60 / 3.70 |
| 8192 个无用分支，提交与 CPU 排空，ms | 2.388 | 1.309 | 0.917 |
| 256 个交替 Pass，原生同步，ms | 23.14 | 8.08 | 2.93 |
| 256 个交替 Pass，旧同步，ms | 21.54 | 7.91 | 2.75 |
| 192 帧资源周转，ms | 80.065 | 50.404 | 13.821 |
| 资源周转时延迟回收峰值 / 空闲后剩余，个 | 96 / 96 | 48 / 0 | 48 / 0 |
| 实体周转全程，2D / 3D，ms | — | 465.69 / 401.47 | 429.68 / 417.92 |
| 其中 384 次索引查询，2D / 3D，ms | — | 92.78 / 68.36 | 85.95 / 72.41 |
| 场景节点用例，2D / 3D，ms | — | 8.81 / 9.15 | 9.06 / 9.39 |

- 开帧计时每轮先预热 16 次，再采 256 次。含最后一个目标的首次导入，不计 `Advance` 和撤销。当前数据取 3 轮各自分位数的中位数。
- 交替 Pass 的每种模式每轮测 3 次。表中原值取 3 个样本中位数，当前取 9 个样本中位数。含建图、提交、等待 GPU、读回、图快照与检查，不能换算成游戏帧率。
- 查询耗时只计索引查询，全扫描对照与结果比较计入实体周转全程。其余耗时当前取 3 轮中位数。原始时间取复现时一次样本。机器未独占，部分测量与其他验收重叠，不能单凭时间差推断 GPU 提速。建议以错误数、回读、批次、屏障、保活与回收计数作为回归标准。

### 验收范围

| 套件 | 结果 |
|---|---|
| Windows Development 全量 | 83/83，未跳过 |
| Windows Shipping 全量 | 83/83，未跳过 |
| 图形与 Gameplay 重点重复 | 两套配置各 9 项连续 3 次，合计 54/54 |
| Windows Development MSVC AddressSanitizer | 17 项各 3 次，51/51。包括测试后端的 5 个注入点 |

在具备项目依赖的 Windows 环境中，从仓库根目录执行以下命令。测试目标使用真实 GPU。窗口用例需要可用桌面。若缺少验证层，不能把零报错视为完成同步验证。

```powershell
$tests = '^(Integration[.](RHIRDG|RHILifetimeStress|RDGGraphStress|RDGQueueStress|RHIFailure[.]UploadBuffer|RenderFramework|UIRenderFeature)|Gameplay[.](Stress|StressBoundaries))$'
foreach ($cfg in 'windows-development', 'windows-shipping') {
    cmake --preset $cfg
    if ($LASTEXITCODE) { throw 'configure failed' }
    cmake --build --preset $cfg --parallel 5
    if ($LASTEXITCODE) { throw 'build failed' }
    ctest --preset $cfg --output-on-failure
    if ($LASTEXITCODE) { throw 'full suite failed' }
    ctest --preset $cfg --repeat until-fail:3 -V -R $tests
    if ($LASTEXITCODE) { throw 'stress suite failed' }
}
```

ASan 在单独的干净工作树里为 Development 配置追加 `"-DCMAKE_CXX_FLAGS=/EHsc /fsanitize=address"`，将相应 MSVC 的 ASan 运行库目录加入当前会话的 PATH。构建后用以下筛选条件重复执行。原始对照数据来自改接口之前的测试程序，不能直接用本版本的头文件在旧提交上编译。

```powershell
$asanTests = '^(Integration[.](RHIRDG|RHIFailure[.].*|RHIStop|RHILifetimeStress|RDG.*Stress|Material|RenderFramework.*|UIRenderFeature)|Gameplay[.](WorldE2E|Stress|StressBoundaries))$'
ctest --preset windows-development --repeat until-fail:3 --output-on-failure -R $asanTests
```

### 限制与后续验证

- 本轮没有在其他四个平台、移动端分块 GPU、物理单队列设备或第二种图形 API 上验收。当前公共接口的可替换性还需要其他后端实证。
- 故障测试使用定点注入，未制造真实设备掉线。ASan 覆盖主机侧内存，无法证明 GPU 并发正确。MSVC 提示部分目标未输出调试信息，若报错会影响调用栈定位。Vulkan 验证层也无法发现全部应用层寿命和内容错误。
- 显式同步上传、读回、重用尚未完成的槽、停机、交换链重建仍有等待成本。无效帧的取图取消可能触发交换链重建。没有新增每帧设备空闲等待。
- 对通过 Bindless 索引或设备地址间接访问的资源，调用方仍需保证有效期覆盖最后一次使用的提交。代次宽度有限，不能把句柄长期持久化。声明写入也无法证明着色器已覆盖每个像素。
