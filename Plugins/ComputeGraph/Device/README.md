# 跨图设备状态

[ComputeRDG](Public/ComputeRDG/Record.h) 使用 RDG 公共接口。宿主持有物理资源，状态链管理当前版本和提交结果。接入水波求解时链接 `Maho::ComputeFieldRDG`，仅使用 CPU 参考时链接 `Maho::ComputeField`。可选的[版本读回](Public/ComputeRDG/Readback.h) 直接依赖 `Maho::ComputeRDG` 和 `Maho::StreamingGPU`，使用者需同时链接这两个目标。无采样需求的链无需创建读回槽。

## 声明与发布

1. 宿主按世界和时间线创建两块独占的 `GpuOnly` 缓冲。两块必须不同，描述相同，声明 `Storage` 用途，采样时还要声明 `TransferSrc`。用这对缓冲创建 `FBufferState`。所有访问由同一个 RDG 服务按顺序提交，所有状态查询和更新都在声明线程完成。
2. 驱动线程调用 `RecordRDG(Graph, From, To, Initial, Record)`。从零步出发时传冻结初态，取消重试仍需传相同数据。后续步骤直接读取设备常驻版本。回调只声明工作，不得重入该状态链。回调失败、抛出或声明出错都要放弃整图。
3. 回调接到的 `FBufferStep` 仅供当前图使用。接收方先检查 `BelongsTo(Graph)`。它核对完整提交票据、原始读写句柄及起止步号。即使同图中修改了副本的任一字段也会被拒绝。允许多个子步使用图内临时缓冲。保持 Previous 只读，Candidate 首次访问必须写入，回调结束时应已定义其全部内容。
4. 成功声明后，后续消费者通过 `Candidate(Graph)` 取得候选版本，用 `Read(Graph, Version)` 得到同图只读句柄。状态链在解析候选时复核原图、旧缓冲写入和候选写入次数。任何消费者都不得追加写入。RDG 的访问声明无法证明着色器确实覆盖所有元素，也无法让已返回的裸句柄变为只读。引擎关闭声明后无法再据此检查晚加的写入。
5. 每条链最多一笔待确认的推进。调用 `Poll()` 得到 Accepted 后才推进输入和事件游标。`Version()` 在此之前仍为先前接纳值，初始没有版本。Cancelled 表示放弃声明，Failed 表示确认未提交，可按原输入重试。Quarantined 表示不能排除部分设备写入，停止访问并由宿主在设备排空或恢复后重建。提交获接纳只保证后续图可通过 RDG 有序重新导入缓冲。CPU 访问和资源回收仍需等 GPU 完成。
6. 只消费已接纳值可用 `Read(Graph, State.Version())` 或按步数调用 `ImportCommitted`。读取草稿必须先提交或放弃，才能打开另一张图。已接纳的旧版本令牌不会保留历史缓冲。旧数据只能从先前已安排的读回或独立快照取回。

## 异步采样

`FBufferVersion` 的相等性同时比较生产图提交票据、候选句柄、步号和可选的配方修订。一张图中多个状态链可能处于同一步，同一步也可能在取消后重试。单独比较步号不能区分这些情况。版本令牌只保留提交元数据，不能跨进程持久化。保留令牌、执行结果和请求期间必须持有相应服务租约。

* 创建独立、等大的 `GpuToCpu / TransferDst` 缓冲和 `FStreamingReadbackRing`。每笔在途请求持有一个可移动的 `FBufferReadback`。在当前图内调用 `Record(State, Graph, Expected, Ring, Desc)`。传入同图候选版本或准确的已接纳版本。槽满时不申请额外缓冲，调用者可延迟或省略采样。声明出错需放弃整图。
* 图被放弃后调用请求的 `Cancel()`。执行成功调度后调用 `Commit(Execution)`。此处核对的是**录制复制的图**，只读图通常与生产图不同。错误的执行、重复确认或过早取消都不会释放原槽。
* 实时消费者用 `Poll(State.Version(), Data)` 请求最新确认结果。版本不符或长度错误返回 Invalid，保留原槽且不修改目标。对于已经过时的在途结果，显式用 `Poll(Request.Version(), Scratch)` 在独立暂存区取回并丢弃。历史对照也可按原请求版本逆序取回。Pending 时稍后再查。Ready 只可取回一次，失败图不会发布数据。设备失效或提交状态无法确认的槽按原 Ring 契约隔离。销毁请求不能安全地隐式回收仍在声明或执行中的槽。
* 低层 `RecordReadback` 只声明一次复制。已有独立版本管理的宿主可继续使用它，必须自行保证源、执行与请求属于同一次采样。

## 从设备到高度资产

需要烘焙时，在设备水波目标上额外链接 `Maho::ComputeFieldBake` 和 `Maho::StreamingGPU`，使用 [FHeightReadback](Field/Public/ComputeFieldRDG/HeightReadback.h)。只有离线封装程序需要链接 `Maho::ComputeBakeOffline`。

1. 用 `RecordVersionedRDG` 声明生产。录制回调返回 `std::uint64_t`，失败返回零，成功时按真实初态、已转换事件和目标步计算 `ComputeField::Identify(Query).Digest`。从已接纳状态继续时，还要核对起始步的输入前缀与 `State.Version().Recipe()`。生产者负责确保声明与实际 Kernel 一致。普通 `RecordRDG` 保持原接口，配方修订为零。
2. 把原生产版本和只读查询交给 `FHeightReadback::Record`。它校验配方、步号和整张场的字节数，保留本次读回关联的版本与键。提交复制图，按上述规则确认或取消。轮询时传入原版本和原键，错配将返回 Invalid，并保留槽和调用方输出。
3. Ready 后将完整生成的 `FSnapshot` 和目标配方键交给 `CookHeight`。高度产物只支持采样。诊断需要的速度读回不能代替经过验证的续算检查点。
4. 运行时通过配方键查找资产。若要交给缓存下游结果的计算图，链接 `Maho::ComputeGraph` 和 `Maho::ComputeFieldBake`，使用 [HeightBinding](../Field/PublicBake/ComputeField/HeightBinding.h) 生成一次 `TSample`，随后按时间要求调用 `Run.BindSample`。该版本包含实际浮点位。即使两台设备达到约定误差，恰处于判定阈值两侧的样本仍应各自计算下游结果。

[设备烘焙用例](../../../Tests/Integration/ComputeRDG/DeviceBake.cpp)覆盖同一步取消重试、同一步配方错配、短缓冲、交换票据或内容键、逆序取回及 VFS 重载。在同一图实例绑定相邻浮点值时，下游第一次重算，再绑定原样本时复用。

## 水波示例与验收

[ComputeFieldRDG](Field/Public/ComputeFieldRDG/Water.h) 按行存放高度和速度，缓冲大小为 `Width * Height * sizeof(FCell)`。边界使用最近格，冲击按日志顺序累加。初态与整个积分区间需能用有限的二进制单精度表示。管线由 `IShaderCompiler::Compile<FIntegrate>` 和 RDG 的 `GetOrCreateComputePipeline` 准备。

逻辑图声明 `FRecording` 与 `std::vector<FImpulse>` 输入，使用 `AddWater` 接入瞬态节点。[WaterPass](../../../Tests/Integration/ComputeRDG/WaterPass.h) 复用编译计划、实例和只读事件快照。声明时核对原图、组大小、分派数量、字段和上传容量。只上传推进区间内的事件，最多交替使用两块临时积分缓冲。最后一步写入独立的外部候选。没有任何绘制或 CPU 采样请求时，外部写仍能使计算保留。算法仍扫描传入的完整日志，长期运行时调用方应提供有界事件窗口。

[ComputeRDGCases](../../../Tests/Integration/ComputeRDG/Cases.cpp) 覆盖重入、抛出、伪造同值旧句柄、超预算、取消、录制失败、同一步重试、别图误确认和逆序读回。测试在两个槽占满后继续推进，不允许额外同步上传或 CPU 读回。迟到请求以最新版本取回时必须保留哨兵数据，再按原版本逐格核对。测试专用轮询设有时限。等待设备空闲仅出现在宿主销毁阶段。
