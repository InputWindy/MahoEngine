# Gameplay 状态演化与验证

本轮从 `gameengine` 的 `1ecf8f0` 开始，范围限于 Gameplay、调用测试和文档。世界彼此隔离，每个世界由单一驱动线程串行推进。各 Feature 继续独立选择组件、后端、工作量和发布时机。仅使用 ECS 的项目无需链接其他领域。

## 从可复现的差异决定记录什么

设一次世界推进开始前的领域状态为 $S_k$，输入为 $I_k$，已完成的模拟时间为 $t_k$。每个 Feature 根据自身依赖选出参与集合 $P_k$，根据预算在其中选出本轮处理集合 $W_k$。处理后得到新状态、发布结果和已发生的外部作用。

$$
(S_{k+1}, O_k, A_k) = F(S_k, I_k, t_k, W_k)
$$

即使两个世界当前组件值相同，下一步也可能不同。用下列可区分的情形约束实现。

| 反例 | 需要保留的事实 | 验收 |
|---|---|---|
| 冲量已生效，上次发布的速度仍为零，此时又显式写零 | 哪个字段收到新指令 | 同值刹停生效，无指令时保留冲量 |
| 两个世界都已接收 0.4 秒，最后一次都执行 8 步 | 累计完成步和未推进时间 | 分别能观察到 24 和 16 步 |
| AI 接受了新事实但动作没改变 | 请求修订、已消费修订、结果修订 | 等待求值与已求值同结果可区分 |
| 一帧内点击两次或修改两次滑杆 | 交付种类、顺序、损失 | 动作保序，采样拥塞可计量 |
| 分区批量切换和逐个移除最终留下同一批实体 | 释放及复用的顺序 | 同心刚体重建后逐个位置一致 |
| 世界重建后对象索引相同，代次已经不同 | 应用逻辑身份和世界局部身份 | 用 GUID 重定位，旧句柄不能命中新实例 |

## P0 写权、时间、连续性与交付

### 谁可以写

- [Physics](../Plugins/Gameplay/Features/PhysicsFeature/README.md) 对已绑定根实体独占位置、旋转和速度的发布权。项目配置刚体和碰撞体，使用可选的 `FRigidBodyInputComponent` 指定传送、线速度或角速度。每个字段独立取最终值，接受后清除，零步时也能同步。直接改写受管根位姿会使同步失败。独立刚体继续由后端推进。
- [ECS](../Plugins/Gameplay/ECS/Public/ECS/IECS.h) 取得可写指针或列时标记修改。写阶段之间只保留实体身份，下一次写重新获取指针。只读使用 `GetComponentConst`。上一次指针地址仍有效也不能用它跨越 Tick 或消费同步点写入。
- [框架](../Plugins/Gameplay/GameplayFramework/Public/GameplayFramework/GameplayFramework.h) 按稳定的 `GetOrder()` 顺序执行。`GetPrerequisites()` 声明同阶段前置 Feature 的独占键。可选提供者存在时也必须排在消费者前。装配后可用 `ValidateOrder()` 预检，初始化及运行时增减都验证顺序。它不自动挂载依赖。

### 何时算完成

启用固定步时，在成功推进的边界，累计接收时间等于完成步数乘步长加待推进时间，允许双精度舍入误差。单次最多补八步，`PendingFixedTime` 包含不足一步的余数。传零秒仍可偿还旧积压。一次固定步的回调与任务都成功后，才递增 `CompletedFixedSteps` 和 `FixedStepCount`。回调内观察到该步开始时的进度。`FrameNumber` 由宿主提供，允许重复。

对可能失败的任务使用 `Context.CheckedTask` 包装返回布尔值的任务体，检查任务提交结果，读写前检查 `Synchronize<T...>()`。结构变更前检查 `SynchronizeAll()`。普通 Runtime 任务的异常诊断不能替代业务失败报告。前序任务失败时，相关同步点拒绝继续处理。其他已执行工作可能已经生效。

传入任务系统并请求延后等待，正常提交返回 `Pending`。通过 `FinishTick()` 或下一次 `Tick` 完成回收。驱动方在此之前保活任务系统与捕获，禁止提前释放或读取在途结果。用 `GetTickProgress()` 比较本次序号和最后成功序号，查看失败阶段及该阶段已正常返回的回调数。失败会锁定世界，已产生的外部作用不回滚。关闭后重建或恢复到已验证的记录。

### 哪份结果可用

| 领域 | 消费者应当检查 |
|---|---|
| [AI](AI.md) | `GetDecision` 的实例、事实修订和 `HasConsumedFacts()`。需要状态变化才比较 `Revision` |
| [导航](../Plugins/Gameplay/Features/NavigationFeature/README.md) | `GetPath` 只取当前结果，允许旧请求时显式调用 `GetLastPath` 并核对样本 |
| [动画](Animation.md) | `CopyPose` 核对实例及播放输入。失活、换片或重启后不沿用旧实例 |
| [场景](../Plugins/Gameplay/Features/SceneFeature/README.md) | 加载回执必须匹配仍在加载的非零代次。更换流送接收端撤销旧请求，同一会话可以重新物化 |
| [UI](UI.md) | 每视图最多保留 4,096 条事件，检查 `PushEvent` 与 `DrainEvents` 的采样损失和动作拒绝数 |
| [音频](../Plugins/Gameplay/Features/AudioFeature/README.md) | 持续声源使用最终配置，逐次播放检查 `PlayOneShot`，设备接受后仍可能被抢占 |
| [脚本](../Plugins/Gameplay/Features/ScriptFeature/README.md) | 组件修订表示一次可合并的重启请求，不按差值重复执行。已发布值和闭包副作用不会被后续失败撤销 |

## P1 参与范围、失效和预算

各领域只在已有观测足以证明结果可复用时省略工作。组件写入游标和单例写入分开，时钟与原点单例的例行发布不会污染组件版本。分区可见性改变或生命周期环溢出时保守核对绑定。增量和全量退役都先按实体索引排序，防止哈希顺序改变后端空闲槽复用。

- 物理和导航合并多个脏列对应的块，按常规 ECS 查询顺序核对候选。查看 `GetLastCandidateCount()`、`GetLastReadbackCount()` 和 `GetLastQueryCount()`。候选数不含查找脏块的成本。固定步仍然执行碰撞和求解，地图修订变化仍会使路径失效。
- AI 与动画用后端变化句柄定位实体。`GetLastSyncStats()` 分计退役检查、输入行、求值、读取与写回。定时器到期、积压等待处理或动画播放时，即使 ECS 没有输入变化也能发布新结果。AI 可设每次决策数上限，实时模式还可设置软时间预算。
- Scene 按局部变化传播到子树，拓扑、密集修改和重基可触发全量传播。空间索引独立检查。Render 即使跳过列扫描仍提交原点和历史。UI 复用可见视图列表，音频复用已同步参数，脚本仍推进活动闭包。
- [分区预算](../Plugins/Gameplay/Features/SceneFeature/README.md) 分开限制发起、未交付请求、完成项数量与物化成本。超大不可分项允许独占一次推进，报告 `Oversized`。观察 `GetCompletionStats()` 的积压、过期、失败和已交付项最大等待轮数。异步完成先后与载荷大小仍由项目决定。

## P2 有界记录与可验证恢复

[TGameplayReplay](../Plugins/Gameplay/GameplayFramework/Public/GameplayFramework/GameplayReplay.h) 保存逻辑初态、规则版本、有序输入、时间、视点和项目观测。项目提供默认可构造的世界对象，包含 `Game`、`Initialize(seed)`、`Apply(input)` 和只读的 `Observe()`。输入先校验再修改。回调不能重入记录、驱动同一世界或替换持有它的指针。规则、资产、装配或观测语义改变时更换场景版本。

```cpp
using FTape = TGameplayReplay<std::uint64_t, FCommand, FObservation>;
FTape Tape;
std::unique_ptr<FWorld> Live;
if (!Tape.Start(Live, Seed, SceneVersion)) { return false; }
for (const auto& Step : Inputs)
{
    const auto R = Tape.Record(*Live, Step.Params, Step.Command, 65536);
    if (!R) { return false; }
}
return static_cast<bool>(Tape.Restore(Live, SceneVersion));
```

1. 每次记录一个同步完成的 Tick。拒绝借用的帧指针、未完成的任务和不连续的观测。超出条数上限时拒绝下一步。发生执行或观测失败后，用最后成功的前缀重建，避免重复应用输入。
2. 恢复在独立世界重做注册和输入，逐步比较时钟与观测。底层句柄在新世界重新解析。失败返回错误类别、步号和可用的阶段、Feature 信息。全部通过才替换原世界。若使用工作线程回放，传入独立且空闲的 `FTaskSystem`。
3. 需要落盘时显式链接 Reflect 和 Archive，按[示例](../Tests/Integration/GameplayReplayTests.cpp)先登记项目值类型，再用 [RegisterReplay](../Plugins/Gameplay/GameplayFramework/Public/GameplayFramework/GameplayReplayArchive.h) 登记记录。保存使用 Archive 二进制，读取用 `LoadGameplayReplay`。临时解码后按当前模式重新编码核对，拒绝残缺或异版数据。调用方限制输入字节数，步数上限约束重建工作量。结束时先注销记录再注销值类型。

**适用边界。** Feature 默认拒绝回放。内置物理、导航、动画、Render 支持参与。Scene 要关闭流送和编辑租约，AI 要禁用墙钟预算。音频设备、UI 交互和脚本 VM 尚无可重建契约。外部输入和随机性必须显式进入初态或命令。独立世界不能修改原世界共享的资源。记录长度决定存储量和恢复时间，恢复期间两个世界同时存活。观测等价只能证明项目选择检查的量一致，不能推断未观测的内部状态或跨平台逐位一致性。

### 寿命与成本

- ECS 保留 32 位索引与 32 位代次。不同注册表按批次领取代次，拒绝分配无法取得新代次的实体。空间索引和 AI 在计数耗尽时退役对应槽。动画和音频使用 64 位代次，耗尽后拒绝创建。所有运行时身份只在所属实现和对象的有效期内使用。
- 物理输入组件按需添加。在 Windows x64 测试构建中每行占 80 字节，不含 ECS 块管理开销。移动刚体集合按需读回，AI 与动画为绑定维护反向索引。批量退役 $r$ 个绑定时，排序额外消耗 $O(r \log r)$ 时间和 $O(r)$ 临时空间。
- 记录的内存成本取决于项目输入和观测类型。计数器用例每步 88 字节，65,536 步的元素净大小为 5.5 MiB，不含容器余量和重建后的世界。载入二进制时还会暂存解码对象和重新编码的字节。

## 可靠性用例

| 测试 | 核对行为 |
|---|---|
| [Isolation](../Tests/Integration/GameplayIsolationTests.cpp) | 稳定装配、缺失前置、非法解绑、延迟失败、重入、32,768 轮时间抖动、长积压补步、65,536 步录制恢复。默认和替代 ECS 分别以 1 和 4 个工作线程核对 2,048 步前缀 |
| [Replay](../Tests/Integration/GameplayReplayTests.cpp) | Scene、Physics、Navigation、AI、Animation 在同一世界工作。跨原点、实体替换、暂停与积压，68 步后保存，恢复后再推进 32 步。截断、异版、超限、错误身份、时钟与结果差异均拒绝替换原世界 |
| [MotionFeatures](../Tests/Integration/MotionFeatureTests.cpp) | 2D、2.5D、3D 的写权与移动覆盖，32 个同心刚体按两条退役路径重建 8 轮，10 万个实体逐项核对物理位置和路径 |
| [DecisionFeatures](../Tests/Integration/DecisionFeatureTests.cpp) | 定时、事实消费、休眠、独立后端实例与托管实例混用。16,384 个实体的稀疏和强制全量更新逐项比较 |
| [WorldE2E](../Tests/Integration/GameplayWorldTests.cpp) | 旧原点在途读取、原点未变时跳过写入、异步迟到、分区重绑、卸载异常、预算不足、超大载荷和积压退出 |
| [UI](../Tests/Integration/UITests.cpp) 和 [MediaFeatures](../Tests/Integration/MediaFeatureTests.cpp) | 拥塞下的动作保序、采样损失、声部抢占、脚本重启、外部作用已生效后再失败 |

## 本轮 Windows x64 验收

| 配置 | 全量 | 专项重复 |
|---|---:|---:|
| Development，动态 | 141/141 | 41 项各 5 轮，205/205 |
| Shipping，静态 | 141/141 | 41 项各 5 轮，205/205 |
| Development，AddressSanitizer | 仅专项 | 8 项各 3 轮，24/24 |

在仓库根目录用 PowerShell 复现常规回归。上表两套常规配置开启样例与外部提供方测试。内存检查在独立源码副本上启用 MSVC `/fsanitize=address`，禁用增量链接和外部提供方测试，覆盖 Replay、Isolation 两个目标、WorldE2E、MotionFeatures、DecisionFeatures、Stress、StressBoundaries。未验证其他平台或跨架构存档互通。

```powershell
foreach ($preset in 'windows-development', 'windows-shipping') {
    cmake --preset $preset -DMAHO_BUILD_SAMPLES=ON -DMAHO_TEST_EXTERNAL_PROVIDERS=ON
    cmake --build --preset $preset --parallel 8
    ctest --preset $preset --output-on-failure
    ctest --preset $preset --output-on-failure -j 1 --repeat until-fail:5 -R '^(Gameplay[.]|Integration[.](AI|UI|Physics|Audio|Script))'
}
```

## Shipping 性能

同机、单测试串行运行，单位为微秒。前四行取修改前 `1ecf8f0` 和改完后各 5 次独立运行结果的中位数。AI 与动画采用每次 64 轮的 P50，其他行采用每次的平均值。音频不含设备回调和实际混音。UI 活跃测试保持视图可见，归属列表不变。

| 工作负载 | 活跃，基线 → 当前 | 空闲，基线 → 当前 |
|---|---:|---:|
| 1,024 实体，编辑、物理步进与导航 | 632.2 → 605.9 | 2.9 → 0.3 |
| 4,096 实体，AI 与动画 | 297.5 → 273.0 | 7.4 → 0.1 |
| 256 实体，音频与脚本 | 33.600 → 22.728 | 0.323 → 0.132 |
| 8,192 个 UI 归属实体 | 9.291 → 2.156 | 1.257 → 1.197 |

场景测试另外从原提交独立构建 `MahoGameplayStress`。各版本先预热一次，交替交换执行先后，取 12 对样本各自的中位数。每次测 8,192 个节点、64 轮完整推进，包括 `Tasks.Advance` 和空间索引计数检查。原点单例仅在内容变化时才等待相关读取并重新发布。

| 维度 | 空闲，基线 → 当前 | 移动单节点，基线 → 当前 |
|---|---:|---:|
| 2D | 4.215 → 2.838 | 16.003 → 15.315 |
| 3D | 4.728 → 3.520 | 13.243 → 14.183 |

**仍需观察 3D 单节点移动。** 最终版该项增加约 0.94 微秒，约 7.1%。在音频和空间槽位寿命调整前的另一组 12 对样本中，该项从 12.564 增至 12.859 微秒，2D 单点从 14.042 增至 14.471 微秒。两轮空闲结果均改善，单点收益随负载波动，当前数据不足以归因于某个具体子步骤。两版更新数均为 2D 每轮 113 个节点、3D 每轮 81 个节点。

### 规模与失败边界

以下为最终版 5 次独立运行的中位数。P50 和 P99 分别由每次运行内部的样本计算。强制全量和稀疏结果在同一实现上对照，不能当作新旧引擎加速比。

| 用例 | 结果 |
|---|---|
| 10 万静态实体，单次传送和重查路径，128 轮 | P50 为 79.8 µs，P99 为 115.1 µs。两领域各最多核对 55 行，零步空闲平均 1.126 µs。全部修改并重查需要 76.54 ms。测试未包含 10 万个动态刚体求解 |
| 16,384 个 AI 与动画实例，128 轮 | 稀疏 P50 为 2.5 µs，P99 为 65.6 µs。强制全量 P50 为 1,465.0 µs。逐轮核对结果 |
| 385 格同步流送，每轮最多交付 3 项 | 129 次推进，未交付峰值 12，最长等待 4 轮。P50 为 29.0 µs，P99 为 80.9 µs。未包含真实磁盘读取 |
| 65,536 步计数器 | 记录 8.688 ms，恢复 4.973 ms |
| 五领域回放，68 步 | 二进制共 50,815 字节。每次运行中连续重建 8 次，平均 293.8 µs，计时不含二进制编解码 |

复现上述 5 轮测量时单独运行以下命令，避免其他配置的构建和测试占用机器。

```powershell
ctest --preset windows-shipping -j 1 -V --repeat until-fail:5 -R '^(Gameplay[.](Stress|Replay|MotionFeatures|DecisionFeatures|WorldE2E|MediaFeatures|UIFeature|Isolation|Animation|Navigation)|Integration[.](AI|Physics|UI))$'
```
