# RDG 与 RHI 第二轮独立审查

起点为 `5009c3b`。三组审查分别跟踪公共契约与使用者、Vulkan 资源和提交路径、帧图编译与裁剪。本轮改动限于图形插件、Inspect、测试和文档。Engine、Common、Window、Input 仍按原冻结范围执行。

## 上层怎样执行一张图

以下接入说明已同步到 [GraphBuilder 契约](../Plugins/Graphics/RDG/README.md)。后文压测表保留第二轮审查时的原始数据。

项目或 Feature 选择画面、质量与策略。通过 [IRDG](../Plugins/Graphics/RDG/Public/RDG/IRDG.h) 声明本图资源、Pass 和输出。RDG 负责编译图、安排工作和提交。[IRHI](../Plugins/Graphics/RHI/Public/RHI/IRHI.h) 提供设备上的资源与命令原语。Vulkan 是私有实现。窗口、显示和表面撤销协议仍由 HAL 和 Window 持有。

| 操作 | 决策所在层 | 约束 |
|---|---|---|
| 选管线或效果 | Feature、Material、RenderFramework | 声明真实读写与图的队列许可。材质编译、预热、备用着色器由 Material 决定 |
| 申请图内资源 | RDG | `CreateTransientTexture`、`CreateTransientBuffer`、具名目标。外部持久资源由其所有者创建和保活，按真实描述与初态导入 |
| 编译与执行 | RDG | 反向裁剪、依赖、资源生存期、放置、别名屏障、队列、跨队列等待、并行录制、输出和提交 |
| 图形 API 对接 | RHI 私有后端 | 报告能力和放置约束，验证并执行命令、信号与等待，管理在途引用。仅按批次的明确请求呈现 |
| 确认结果 | 驱动方 | `GraphBuilder.Execute(Tasks)` 确认已安排工作。用 `WaitForSubmissions()` 汇总尚未观察的提交结果，按需另查呈现结果和 GPU 完成。常规绘制无需逐帧等待设备空闲 |

### 跨版本接入

所有消费者与替代实现需要一起重编。旧入口已删除。

1. 通过 `FRDGBuilder GraphBuilder(*RDG, Options)` 声明图。不同图可在不同线程并行构建，由驱动线程按资源生产和消费的顺序调用 `Execute(Tasks)`。任务系统至少推进一次，RDG 不推进应用帧。队列许可与计时逐图设置。详见 [RDG 使用指南](../Plugins/Graphics/RDG/README.md)。
2. `CreateTransientBuffer(Desc, InitialData)` 当场复制输入前缀。非空初值只可用于 `CpuToGpu`，不可超出容量。RDG 只为活跃资源申请物理缓冲，帧槽就绪且录制成功后，在提交前写入。前缀以外的数据未定义。需要设备本地数据时，声明一个复制 Pass，把暂存源复制到目标。实际两路顶点与索引用法见 [IndexedTriangle.h](../Tests/Integration/IndexedTriangle.h)。
3. `AddPass` 的 setup 声明所有读写。同一资源在同一 Pass 内仅有一种具体状态，重复访问合并，保留读写意图和首次访问顺序。需要状态变化时拆 Pass。对保留原有内容的颜色附件，先读再写同一 `ColorAttachment` 状态。
4. 只读、只记录命令或有其他外部副作用且没有可见输出的 Pass 要标记 `NeverCull`。执行回调只可在本次回调内通过 `FRDGPassContext` 解析自己声明的图句柄。跨图、跨 Pass 访问未声明资源会使整图拒绝提交。图外捕获原始 RHI 句柄不会自动产生依赖，须由调用方避免。
5. UI 图片登记使用黑板键。发布者在同一图内导入或生成图片后发布 RDG 纹理。UI 按实际批次声明白纹理、字体图集和图片，顶点与索引交给 RDG 管理。图集按设备槽持有，需改写时才为该槽等待。未登记、未发布或自采样会中止该图。
6. 图形管线统一使用 `ColorAttachmentCount`、`ColorFormats`、`ColorBlendModes`，零个颜色附件表示深度路径。各类资源绑定按逻辑槽编号。后端缓存以不透明字节保存。Material 的备用 PSO 按着色器作业与管线条件隔离，正式管线就绪后按原延迟销毁协议回收备用对象。

## 多图执行与实测

本节记录 `2d78f43` 后的改动。以下测试使用 Windows x64、Vulkan 和一块支持异步计算的显卡。下方第二轮审查的历史数据保留原口径。

### 并行范围

- 多个任务可以并发构建独立的图。同一个 `FTaskSystem` 的驱动线程按所需的资源生产、消费顺序调用 `Execute(Tasks)`。图的构建顺序可以不同。应用推进任务帧不清除 GPU 依赖。
- 编译和派发占用调用线程。每个存活 Pass 可在不同线程录制，批次内的位置由编译结果确定。最终提交任务显式等待录制、必要的计时及上一提交。图内的 GPU 读写边不强制串行录制。
- 共享目标和重新导入的物理资源按句柄及代次跟踪。异队列等待使用有设备归属的完成点。图形与计算各自标记末批完成，复用槽时检查其实际使用的队列。只有连续完成的提交才能推进全局回收进度。
- RDG 计算放置偏移，按堆调用 `CreateAliasedResources`，按槽调用 `DestroyResources`。一个堆内的 1,024 个缓冲从每次创建和释放各 1,024 次同步线程调用，降到各一次。设备对象仍分别创建，回收仍要满足引用和完成条件。

### 实测与限制

- 全量 Windows Development 和 Shipping 各 84/84。16 项图形回归各重复三轮，单独的同步验证 16/16。MSVC ASan 在独立构建中跑 16 项各三轮，部分编译单元缺调试符号。单工作线程下两套配置的建图与队列测试都通过。
- [并发建图](../Tests/Integration/RDGGraphStress.cpp) 一次声明 96 张图，逆序执行其中 72 张，另有 12 张取消和 12 张无效。两张同一应用帧的独立图在两个不同的录制线程会合，单工作线程配置由驱动线程协助。该项证明 CPU 录制重叠，未测量 GPU 两条硬件队列的同时占用率。
- [队列交接](../Tests/Integration/RDGQueueStress.cpp) 在四种配置中各验证 120 张图、72 个应用时刻和 393,216 个回读值。包含两种队列方向、同队列、目标换代、失败状态撤销。同步验证曾发现暂存读回缺少源缓冲可见性，现已限制在本次读回范围内。批量创建失败、异队列回收及故障路径见 [RHI 寿命测试](../Tests/Integration/RHILifetimeStress.cpp)。
- [Inspect 集成测试](../Tests/Integration/InspectTests.cpp) 曾在并发压测时把尚未写完的请求暴露给扫描线程，响应报告缺失路径。请求改为写入临时文件，关闭并检查成功后再改名。单独复测 Development 五轮、Shipping 十轮和 ASan 三轮均通过。
- 另做了一次隔离实验。项目把只读输入按值交给已有的 `FThreadedServer`，由该固定线程独占本次任务系统的驱动权。游戏线程在 `Execute` 的槽就绪回调期间改写下一份输入，GPU 仍读回旧快照的全部 256 个值。单工作线程与 8 个工作线程各三轮通过。实验只验证交接可行性，未给项目强制增加渲染线程。生产者复用输入存储前须等最后一个 CPU 使用者结束，GPU 资源仍按设备完成条件保活。

### 串行录制对照

[压力测试](../Tests/Integration/RDGGraphStress.cpp) 的 `CompareRecording` 使用相同的命令列表数、命令内容和提交顺序，比较驱动线程串行、每个列表一个任务及每八个列表一组。只计录制及任务派发和汇合，取槽与回读在计时范围外。三种结果均逐项回读。

Windows Shipping 独立运行七次，每次对五个计时样本取中位数，再对七次结果取中位数。单位为微秒。

| 列表数 × 每列表命令数 | 驱动线程串行 | 每列表一个任务 | 每八个列表一组 |
|---|---:|---:|---:|
| 4 × 1 | 18.7 | 112.5 | 28.5 |
| 64 × 1 | 266.0 | 249.3 | 175.3 |
| 64 × 32 | 449.4 | 304.6 | 279.4 |

这组数据说明轻量命令对任务粒度敏感。它不构成通用的拆分阈值。当前实现仍按存活 Pass 派发。

对 1,024 个同时存活的缓冲、2,048 个填充及复制 Pass，正式 Shipping 二进制的七次独立运行中，批量改动前后 `Execute` 返回时间中位数为 12.464 和 6.743 ms。从调用到 `WaitForSubmissions` 完成的中位数为 19.508 和 13.729 ms。这个区间包含等待 CPU 提交，不含等待 GPU 空闲和回读。两个阶段分别求中位数再相加与总区间的中位数可能不同。

另在隔离的 Shipping 构建对同一压力图分段计时，比较逐 Pass 派发和只对没有 CPU 前驱的这组 Pass 直接串行录制。每种状态预热两次后取八次中位数，数据全部回读匹配。计时插桩和串行对照只用于实验，没有放入产品构建。

| 计时区间 | 批量前并行 | 批量后并行 | 批量后串行 |
|---|---:|---:|---:|
| 槽复用及旧资源清理 | 9.148 ms | 0.350 ms | 0.362 ms |
| 导入历史、依赖推导及裁剪 | 0.288 ms | 0.273 ms | 0.272 ms |
| 临时资源规划和分配 | 3.941 ms | 6.390 ms | 6.483 ms |
| 首次开始录制到最后完成 | 3.489 ms | 3.749 ms | 16.717 ms |
| 调用至 CPU 提交完成 | 19.439 ms | 14.720 ms | 25.772 ms |

录制可以和驱动线程派发重叠，不能把这些时间直接相加。旧资源清理节省最明显。新资源分配这次单独测量反而较慢，测量没有分离设备分配、驱动延迟和放置算法，不据此推断单个原因。开发配置开启同步验证，不能拿它推算产品性能。以上均为合成负载，没有覆盖实际场景的可见性计算、绘制排序或整帧时间。

## 审查结果与验证

| 压力或错误输入 | 改动前或排查中观测 | 当前契约与回归 |
|---|---|---|
| 取消已取得的图像后按同尺寸调整 | 第 3 次取图失败，重建请求被清除 | 保留退役请求，真实窗口连续 32 次取消和同尺寸调整后仍能取图 |
| 已初始化时再次请求 2、3、0 个帧槽 | 三次均返回成功 | 拒绝重复初始化并保留原设备。停机重建后拒绝旧命令、资源、堆类别 |
| 128 次只改无效字段的管线请求 | 0 命中，新增 128 个缓存项 | 128 命中，新增 0。有效差异仍分开。删除对驱动缓存命中的猜测 |
| 4096 次重复声明与矛盾读写 | 快照出现重复记录，基线另有 10 个无效访问被接受 | 每资源每 Pass 一条声明，保留读写两种意图。冲突状态拒绝提交 |
| 读取同图另一 Pass 已创建但自己没声明的对象 | 纹理、缓冲两个独立反例均取得句柄并能提交 | 只查本 Pass 的声明，忽略无效返回也不能提交 |
| 含初值的映射缓冲 | 同一帧的主机写入可能早于所有 GPU 访问 | 主机缓冲走独立池。12 帧、每帧 16 个同描述活跃输入，调用后立即覆盖源内存，1824 个读回值全部吻合，阻塞上传增量为零 |
| 专用测试后端注入一次主机写失败 | 只读无输出的分支原本隐式保留，消耗了注入 | 单槽连续三帧验证裁剪不上传、上传失败不提交、下一帧恢复。GPU 提交序号依次为 1、1、2 |
| 时间戳乱序、缺项、丢弃或未闭合渲染 | 旧协议依赖原生查询编号和管线阶段，未闭合的绘制会被代为结束 | 只提交完整的有序区间。区分零时长与不可用。绘制未显式结束时拒绝提交 |
| 最大帧槽及工作槽配置 | 曾按配置宽度预建命令池 | 按使用创建并只重置使用过的池。16 槽 × 4096 工作槽，128 次空槽轮转，再用槽 15、工作槽 4095 实际录制并提交图形命令 |
| 格式、层数、体积、偏移和压缩块边界 | 内存查询、普通创建和放置创建的检查不完全一致 | 共用描述校验，拒绝设备不支持的组合、越界、未对齐、非法层数及未支持的 3D 附件视图。双向复制统一 `TextureOffset` |

### 放置与性能

RDG 按完整资源描述在本图内查询一次放置要求。RHI 返回大小、对齐和只可比较相等性的设备局部 `HeapClass`。返回大小为零表示失败。`Standalone` 表示必须独立分配。同队列且生存期不相交的资源才可复用同一段内存。Vulkan 后端处理内存类型、强制独占分配与绑定边界，分配失败不会放宽要求重试。参见 [VkMemoryDedicatedRequirements](https://docs.vulkan.org/refpages/latest/refpages/source/VkMemoryDedicatedRequirements.html) 和 [VkBindImageMemoryInfo](https://docs.vulkan.org/refpages/latest/refpages/source/VkBindImageMemoryInfo.html)。

[RDGGraphStress](../Tests/Integration/RDGGraphStress.cpp) 同时覆盖 8192 个无用 Pass 与 64、256、1024 个真实写入和复制的活跃缓冲。下表为最大组，每缓冲 64 字节、2048 个 Pass。调度时间从调用 `Submit` 到返回，提交等待从返回到 `WaitForSubmissions` 完成，最后一段包含设备空闲等待和读回。均为主机墙钟毫秒。基线是单次故障复现，修订版按列取单独执行七次的中位数。含任务调度、驱动和验证成本，不能换算为帧率或纯 GPU 时间。

| 版本与配置 | 活跃区间 | 调度 ms | 等待提交 ms | GPU 完成及读回 ms |
|---|---|---:|---:|---:|
| 5009c3b Development | 全部重叠 | 20.467 | 76.736 | 6.922 |
| 5009c3b Development | 互不重叠 | 10.005 | 75.195 | 15.434 |
| Development | 全部重叠 | 9.792 | 32.048 | 6.305 |
| Development | 互不重叠 | 9.640 | 31.269 | 13.581 |
| Shipping | 全部重叠 | 5.234 | 4.835 | 6.110 |
| Shipping | 互不重叠 | 4.945 | 4.896 | 14.763 |

以每次样本的调度和等待提交之和计算，完全重叠组的 Development 中位数为 41.937 ms，范围 38.555 至 44.847 ms。旧版单次为 97.203 ms。Shipping 同组中位数为 10.080 ms。另有与其他构建或测试并行的三轮可靠性验证，未计入该表。两轮压测的硬件负载与构建缓存状态不完全相同。

两种调度都只有一次图级放置查询。完全重叠需要 65536 字节，逐个填充并复制只需 64 字节并插入 1023 个别名屏障。字节数指图内规划的地址跨度，设备分配粒度和缓存占用另计。签名复用没有消除各原生资源对象的创建与绑定。最坏放置扫描仍为二次复杂度。

### 仍需等待的边界

- `WriteHostBuffer` 仅写入 CPU 可见缓冲，调用方保证旧用户已经完成。删除 GPU 专用缓冲上的隐式暂存提交和围栏等待。GPU 复制与 mip 生成由命令列表执行。
- `UploadTextureBlocking` 仅支持单采样、单层、单级的整张二维采样纹理。材质默认纹理、UI 白纹理和图集更新仍有显式同步成本。GPU 专用资源的便捷读回使用暂存和围栏。批量路径用命令中的双向复制。
- RHI 专用线程上的资源操作仍会串行执行，主机调用可能等待该线程。帧槽重用时旧工作尚未完成会等该槽围栏。直出需要完成有关取图，交换链撤销和重建可能等待呈现队列。RenderFramework 的调整尺寸和停机仍可能等待设备。无窗口时无需取图。

## 压缩尾块的验证差异

在本机 Vulkan SDK 1.4.357.0 环境，BC7 纹理 7×7、偏移 (4,4)、范围 3×3。单张图像执行上传、`TransferDst → TransferSrc` 图像屏障、同范围读回时，像素块的 16 字节相符，但同步验证报写后读取依赖缺失（`READ_AFTER_WRITE`）。把读写拆成两个独立分配的纹理并交错使用时，第二张纹理第一次从 `Undefined` 转换也被报告与第一张的读取冲突。

这里有一个可核对的解释。按该版验证层对非线性图像的范围编码推算，7×7 的整图跨度为 49，右下角范围从 44 开始、长度 12，末端到 56，超出了整图跨度。对应的 7×8、偏移相同、范围 3×4 时末端仍为 56，与跨度吻合。这是根据[验证层范围编码](https://github.com/KhronosGroup/Vulkan-ValidationLayers/blob/vulkan-sdk-1.4.357.0/layers/state_tracker/subresource_adapter.cpp#L340-L445)做的推断，尚未由独立驱动或另一版验证层确认。[缓冲写入图像](https://docs.vulkan.org/refpages/latest/refpages/source/vkCmdCopyBufferToImage.html)和[图像写回缓冲](https://docs.vulkan.org/refpages/latest/refpages/source/vkCmdCopyImageToBuffer.html)均允许拷贝到图像边缘的末块截短。

保留三组独立断言，7×7 整图写入后取尾块、7×7 尾块写入后从整图读回核对它的位置、7×8 同一边缘块连续写读。验证层保持开启，未过滤告警，也没有为压制告警在后端加入额外全局屏障。原 7×7 同范围连续写读仍列为待复查场景。复现时在 [RHIRDGTests](../Tests/Integration/RHIRDGTests.cpp) 将 `RightEdge` 的高度从 8 改为 7，`Edge.Extent.Height` 从 4 改为 3，只跑 `Integration.RHIRDG`。

## 验收与复现

Windows x64，MSVC，GeForce RTX 5070，Vulkan 1.3。有窗口与无窗口路径均实际执行。只验证了这一套后端和机器。测试中的旧 API 特性屏蔽、设备故障注入无法覆盖真实移动端、其他图形 API 或物理设备掉线。未进行其余四端的原生构建与设备验收。

| 验收项目 | 通过结果 |
|---|---|
| Development 动态链接全量 | 84/84，34.62 秒 |
| Shipping 静态链接全量 | 84/84，27.05 秒 |
| 15 项图形回归连续 3 轮 | Development 45/45，Shipping 45/45 |
| Development 专项同步验证 | 15/15，日志未发现 VUID 或 SYNC-HAZARD |
| Development MSVC AddressSanitizer | 15 项各 3 轮，45/45。编译器提示部分目标未生成调试信息，影响出错时的符号定位 |
| 单独执行帧图压力测试 | 两种配置各 7 轮，14/14。与其他构建和测试错开 |

全部计数均按实际成功执行统计。测试入口见 [RHIRDG](../Tests/Integration/RHIRDGTests.cpp)、[RHI 寿命](../Tests/Integration/RHILifetimeStress.cpp)、[故障注入](../Tests/Integration/RHIFailureTests.cpp)、[跨队列](../Tests/Integration/RDGQueueStress.cpp)、[材质](../Tests/Integration/MaterialTests.cpp) 与 [UI](../Tests/Integration/UIRenderFeatureTests.cpp)。

```powershell
$cases = '^Integration[.](RHIRDG|RHILifetimeStress|RDGGraphStress|RDGQueueStress|RHIFailure[.].*|RHIStop|Material|RenderFramework.*|UIRenderFeature|Inspect)$'
foreach ($preset in 'windows-development','windows-shipping') {
    cmake --preset $preset
    cmake --build --preset $preset --parallel 5
    ctest --preset $preset --output-on-failure
    ctest --preset $preset --repeat until-fail:3 -V -R $cases
    ctest --preset $preset --repeat until-fail:7 -V -R '^Integration[.]RDGGraphStress$'
}
```

在独立构建树中对 Development 增加 MSVC `/fsanitize=address` 并在子进程的 PATH 中提供匹配的运行库，再对同一组图形用例重复三次。额外的同步验证使用进程级 `VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT`。此版 SDK 提示该配置写法已弃用。测试日志区分验证层配置提示、预期的错误输入拒绝以及真正的同步或资源违规。
