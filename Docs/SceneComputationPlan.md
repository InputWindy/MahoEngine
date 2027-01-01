# 场景计算的代码实现规划

[架构与应用场景](SceneComputation.md) · [装配总图](Images/SceneComputation/Overview.svg) · [当前基线](ArchitectureBaseline.md)

**原始评审稿。** 保留当时的伪代码、分阶段预测和判据。实际交付采用可裁剪目标，见 [ComputeGraph 接入](../Plugins/ComputeGraph/README.md) 与 [P0–P5 验收](SceneComputationAcceptance.md)。验证暴露的实例语义和整表成本问题，以及最小共享接口改动，见[几何与材质](GPUDrivenGeometryOperations.md)。

## 先交付什么

第一批代码只解决一个问题。两台相机、一次深度捕获和一次玩法查询同时读取同一世界，如何保证事件只消费一次，姿态只算一次，面向相机的几何又能各自不同？

先做无图形设备的 C++ 测试程序。输入固定的骨架姿态采样、带序号的碰撞事件和两组视图参数。输出挂点、火星记录和两个方向的四角坐标。直接调用同一批函数得到参考值，再接入图与 TaskSystem。比较逐项结果、调用次数和提交记录。去掉所有视图后仍需得到玩法挂点，关闭所有需求时不得派发工作。

## 代码放在哪里

以下路径相对于项目目录。目录按第一位实际调用者建立，表中每一行是代码职责，可按依赖单独链接。宿主沿用原有模块和 Feature 生命周期。

| 拟议文件 | 作用和依赖 |
|---|---|
| `Plugins/ComputeGraph/Public/Types/ComputeGraph/Types.h` | 纯头文件。类型化资源引用、版本、需求及读写声明。允许单独引用，不包含 ECS、RDG、资产或具体效果类型。 |
| `Plugins/ComputeGraph/Public/ComputeGraph/Graph.h` 及 `Private/Plan.cpp` | 声明输入与算法，检查依赖，生成只读计划。计划可由相同布局的多个世界共享。 |
| `Plugins/ComputeGraph/Private/Run.cpp` | 按世界绑定输入和需求，从所需结果反推本次工作。保存本次候选输出与错误，提交权留给状态所有者。 |
| `Plugins/ComputeGraph/Public/CPU/ComputeCPU/Batch.h` 及 `Private/CPU/` | CPU 目标接入 [TaskSystem](../Engine/Runtime/Public/Runtime/Async/TaskSystem.h)。使用宿主传入的任务系统。 |
| `Plugins/ComputeGraph/Public/RDG/ComputeRDG/Record.h` 及 `Private/RDG/` | 可选图形目标向 [FRDGGraphView](../Plugins/Graphics/RDG/Public/RDG/IRDG.h) 声明资源、计算和复制 Pass。 |
| 各领域插件的 `Private/Simulation/` 与 `Private/Rendering/` | 前者持有状态、时钟策略、算法和事件游标。后者按所选渲染路径绑定结果。涉及独立生命周期才新增 Feature。 |
| 领域插件的快照 Codec 和 `Tools/` 下的烘焙入口 | Codec 可供工具和运行时共用。只有桌面工具链接 [AssetCompiler](../Tools/AssetCompiler/CMakeLists.txt)。 |

每个目标只导出自己的包含目录。服务端仅链接需要的类型、计划和 CPU 实现。GPU 计算程序可以链接 RDG 而不链接任何场景绘制 Feature。未选择计算图的应用不增加服务、帧回调或资源分配。

## 一份声明，多个世界和多次请求

把**定义、实例、单次执行**分开。定义保存算法和资源关系，编译后只读。实例持有本世界的资源绑定与已确认版本。单次执行持有本次输入快照、请求和临时输出，存活到最后一个使用者结束。计划内禁止保存 ECS 地址、设备句柄和图内资源。

下面的 C++ 伪代码展示目标调用方式。示例中按需采样姿态，火星由事件历史解析求值。只有面向相机的展开算法读取视图参数。

```cpp
auto Pose    = Graph.Add(SamplePose, Clip, SampleTime);
auto Tip     = Graph.Add(EvaluateSocket, Pose, SwordSocket);
auto Palette = Graph.Add(BuildSkinPalette, Pose, InverseBind);
auto Sparks  = Graph.Add(EvaluateSparks, HitHistory, SampleTime, Seed);
auto Facing  = Graph.Add(FaceCamera, Sparks, View);
auto Next    = Graph.Add(IntegrateWater, PreviousField, Impulses, StepDelta);

Requests.Require(Tip,       AtStep(k));
Requests.Require(Palette,   AtStep(k));
Requests.Require(Facing,    AtStep(k).ForView(CameraA));
Requests.Require(Facing,    AtStep(k).ForView(CameraB));
Requests.Require(Next,      AtStep(k + 1));
```

`Graph.Add` 返回类型化的逻辑引用。挂点和蒙皮矩阵显式引用同一个 `Pose`。两个 `Facing` 请求的相机不同，回溯到不读视图的 `Sparks` 时合并。首版根据引用和实际输入共享计算，不猜测两个匿名函数是否等价。水体上一步是已提交的输入，下一步是独立输出。状态所有者提出下一步需求，按执行结果确认版本。图内同一步的环一律拒绝。

若关闭绘制，移除 `Palette` 和两个 `Facing` 请求。此时只为挂点采样一次姿态，火星计算次数为零，水面仍推进一步。若火星碰撞也会产生水面冲击，就把该依赖接到 `Impulses` 上。这时火星模拟仍会执行，面向相机的展开仍为零。两种输入只差一条边，适合作为裁剪测试。

| 接口草案 | 保证 |
|---|---|
| `TResourceRef<T>` | 指向计划内一个有类型的输出。记录集、姿态数组、二维场和单值都可用。DataSet 负责记录与列布局，图只依赖声明的类型、范围和版本。 |
| `FKernelDesc` | 给出稳定的实现标识与修订、输入输出、上下文依赖、容量及可用实现。具体 CPU 函数和 GPU 录制函数由对应目标提供。 |
| `FDemand` | 指定输出、目标时间或版本、消费者最迟需要它的阶段和允许的滞后量。精确需求无法满足时返回原因，允许滞后的调用方获得实际版本。 |
| `Compile` | 验证类型、容量、生产者唯一性、同一步无环和后端支持，预排执行顺序。布局或实现变化重新编译。仅改变相机、时间或事件不重编。 |
| `Prepare` | 绑定已冻结的输入，合并多个需求，遇到有效资源即可停止回溯。列出需执行的批次、设备传输、最大临时空间和不可满足的需求。 |
| `ScheduleCPU`、`RecordRDG` | 执行已选批次或声明 Pass。结果携带所属世界、输入版本、完成凭据和错误。拥有者核对后发布或丢弃。 |

### 不能只用帧号做缓存

| 要判断什么 | 最少要区分什么 |
|---|---|
| 能否复用计划 | 声明拓扑、端口布局、算法修订、上限和选定的实现能力。 |
| 能否复用某次求值 | 输出身份、世界与时间线代次、算法与精度、实际读取的各输入版本。采样时刻、事件批、随机种子和相机均按实际依赖计入。 |
| 是否已经推进状态 | 世界、时间线代次、状态所属实例、目标步。每个目标步至多提交一次，重试保留相同的输入和种子。 |

同一步中收到新事件，展示结果应随输入版本更新。已提交的模拟步不能再提交一次。需要改变既往状态时，由领域选择下一步生效或从检查点重放并更换时间线代次。更新相机不能改变粒子出生序号。更换世界后相同的步号不能命中旧世界的结果。

首版只需在本次请求内共享结果，并保留显式要求的历史。跨次复用先限定在有完整依赖声明和容量上限的纯计算。记录每次命中或失效的原因。

## 执行与发布

**CPU。** 驱动线程按计划调用 `AddTask` 或 `ParallelFor`，用 [FTaskBuilder](../Engine/Runtime/Public/Runtime/Async/TaskBuilder.h) 声明实际内存访问及必要的 `DependsOn`。按批提交，空批直接完成。工作线程只运行算法。任务失败通过结果显式传播，禁止下游读取失败批次的输出。部分提交失败时先收回已派发任务，再释放输入。

**世界。** 固定步接入 [OnFixedTick](../Plugins/Gameplay/GameplayFramework/Public/GameplayFramework/GameplayFramework.h)，按已完成步数确定目标，领域显式选择可变步或固定步。通过 [CheckedTask 或 Fail](../Plugins/Gameplay/GameplayFramework/Public/GameplayFramework/IGameplayFeature.h) 传递失败。前一个子步的候选状态只有在确认子步成功后才可作为下一步的输入。对外快照在 Tick 成功后由 `WithCompletedTick` 交接。失败时依据框架的实际完成进度处理，不能假设整帧自动回滚。

**GPU。** 持久缓冲归所属实例维护，每张图重新导入。只读已确认的输入，写入独立候选存储。声明后保存 [提交票据](../Plugins/Graphics/RDG/README.md)，图内句柄不跨图存活。首版同一条状态链最多一笔未确认提交，多步可以在同一张图内串联，先保证取消和失败恢复正确。

| 时机 | 允许的动作 |
|---|---|
| CPU 结果送往 GPU | 在图外确认所需批次成功，冻结快照后上传。可滞后需求可取上一份合格快照。`OnSlotReady` 只表示设备槽可写。 |
| 同图 GPU 结果送往后续 Pass | 在同一图中按资源依赖直接使用，允许继续模拟或准备几何。 |
| 票据为 Pending | 保留输入、候选和事件，不推进已确认游标。 |
| 票据为 Accepted | 确认实际提交的写入，后续图可按 RDG 跨图依赖使用。CPU 读回及存储回收仍须等待对应设备完成点。 |
| Invalid 或 Failed | 不发布候选。区分未提交和可能部分写入，隔离受影响存储，按[跨图状态规则](RenderHistory.md)恢复。 |
| GPU 结果送往 CPU | 显式声明复制和允许延迟，参考[异步读回](../Plugins/Asset/StreamingCore/Public/StreamingCore/Readback.h)。当步裁决要求新值时选择已验证的 CPU 实现，否则拒绝不满足时限的计划。 |

**绘制内联。** 当结果只有绘制消费者、计算纯且所选 VF 或材质可表达时，允许直接在该处求值。内联没有独立执行队列。若工具也要读取结果，需要可独立求值的实现。项目决定可接受的精度与替换关系，首版不自动翻译 C++ 为着色器。

## 开放给项目和 Agent 的边界

项目可以编写原生 C++ 批函数、多个相互依赖的 RDG Pass，以及目标管线支持的 VF 或材质程序。可以替换粒子列布局、排序算法、邻域搜索和积分器。逻辑层不维护效果枚举。增加一种算法只需提供实现、声明和测试。

共同约束只有会影响其他使用者的行为。显式声明读写与容量，输入只读，写入受限，跨批依赖可见，随机性有明确来源，外部副作用由所属领域在提交后处理。原生代码的声明无法证明所有内存访问都合法，须用越界、重排、复用和失败用例检验。首版禁止 Kernel 私自推进世界、提交队列或等待图内其他任务。

## 烘焙如何接入

用同一个水面高度输出做第一次替换。工具在求值前核对依赖，命中后直接提供对应输出，未命中才执行上游。若其他需求仍读取速度场，只裁掉高度独占的工作。

1. 由项目固定求解器修订、初态和冲击历史、采样步、时空单位、精度与布局。烘焙身份使用可持久化的内容版本，无关视图、进程地址和临时世界编号不参与。
2. 编码时验证目标版本已完成。高度场快照供采样，继续模拟另需完整求解器状态。两种结果分别声明可满足的需求。GPU 输出如需落盘，先等异步复制完成。
3. 用项目 Codec 写入带版本的 `.mdata`，通过 [CompileSingleFile](../Tools/AssetCompiler/Public/AssetCompiler/AssetCompiler.h) 生成 `.masset`。现有[数据资产缓存](../Tools/AssetCompiler/Private/DataAssetCompiler.cpp)负责封装，不能单凭其命中判断模拟依赖未变。将影响结果的依赖摘要随负载写入。
4. 运行时通过 [IAssetObject](../Plugins/Asset/Public/Asset/IAsset.h) 读取 `DataBlob`，核对身份、格式、范围和精度后绑定同一输出。失败时保留上一份有效资源，只有满足本次请求且项目明确允许时才复用或重算。

## 分批实施与验收条件

| 顺序 | 最小可运行交付 | 达到什么结果才进入下一步 |
|---|---|---|
| 0　对照 | 固定输入、直接函数参考与现有调用计数 | 同一输入可回放。记录 CPU 时间、临时内存、输出和事件序列。 |
| 1　逻辑图与 CPU | `ComputeGraphCases`，从串行参考到 TaskSystem | 双世界不串值。同一采样姿态求一次，两个相机各自展开。无需求零派发。同一步新事件更新展示，失败重试无重复提交。错误声明在派发前拒绝。 |
| 2　跨步与资产 | `FieldBakeCases`，水面推进、烘焙、重载 | 改变冲击触发重算，移动相机不重算。解码与实时逐点满足预先声明的误差。只含高度的快照不能用于续算。 |
| 3　只计算的 GPU | `ComputeRDGCases`，同一水面问题搬到计算 Pass | 无相机、无绘制仍可推进。多步、取消、故障、槽复用与延迟回读均对照 CPU 参考。热路径无同步读回。 |
| 4　几何与材质 | `ComputeGeometryCases`，共享世界结果、逐视图投影 | 复用[几何操作与材质协议](GPUDrivenGeometryOperations.md)。单独检查主色、遮罩、深度捕获、透明与运动。切换到另一条管线仍只改适配层。 |
| 5　独立检验 | 用新领域接入并回归原项目 | 以积雪替代水面，以脚印替代粒子冲击。对比无图路径、空图与有负载路径，核对项目移除后原应用的依赖和成本。 |

完成第 1 步后即可并行做几何接口的反例测试。两个共享网格和材质行的实例应能独立改变颜色与遮罩。两个垂直相机应能读到各自朝向的四角。当前 [IGeometryOperation](../Plugins/Graphics/Features/GeometryRenderFeature/Public/GPUDriven/GeometryOperation.h) 在剔除前写固定容量的共享流，不能假定它支持逐视图展开。图内深度捕获也不能代替独立阴影适配器的验证。

**性能对照。** 固定 100 颗火星，将静态候选从 1 千扩大到 10 万，逐档比较有无火星的增量。分别记录编译、每步准备、任务数、Pass 数、整表写入字节、上传与读回、GPU 时间、帧时间中位数与 P95。若增量随背景增长，先定位几何表和批次粒度。零需求、空批、连续满载和退出后回收单独验证。

**何时扩展引擎。** 若现有接口缺少必要的寻址、视图或资源寿命信息，用最小失败用例标出信息丢失的位置。再以第二个独立消费者复核共同需求，按最小范围评估共享契约变更。现有路径已经满足的能力继续复用。
