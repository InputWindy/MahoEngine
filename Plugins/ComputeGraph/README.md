# 场景计算图

[设计推导](../../Docs/SceneComputation.md) · [运行时与离线验收](../../Docs/SceneComputationAcceptance.md) · [独立程序](../../Tests/BuildProfiles/ComputeStandalone.cpp)

`FGraph` 描述数据依赖。一个定义能被多个世界复用。每条时间线持有一个 `FInstance`，每组绑定和需求使用一个 `FRun`。算法可以是项目自己的纯函数、可拒绝结果的批函数，也可以是声明若干 RDG Pass 的回调。逻辑层没有常驻服务，不创建线程、设备或游戏循环。

## 最短路径

仅链接 `Maho::ComputeGraph` 就能运行以下代码。输入版本由项目提供，例中假设 7 号版本的内容为 4。

```cpp
#include <ComputeGraph/Graph.h>

bool Evaluate()
{
    using namespace Maho::Compute;
    FGraph graph;
    auto load = graph.Input<int>("Load");
    auto scale = graph.Input<int>("Scale", true);
    auto total = graph.Map("Total", [](int n) { return n*n; }, load);
    auto projected = graph.Map("Project", [](int n, int s) { return n*s; }, total, scale);
    std::string error;
    if (!graph.Compile(error)) return false;

    FInstance world;
    FRun run(graph, world);
    if (!run.Bind(load, 7, 4) || !run.Bind(scale, 1, 2, 101) || !run.Bind(scale, 2, 3, 102)
        || !run.Require(projected, 101) || !run.Require(projected, 102)
        || !run.Execute() || !run.Commit()) return false;
    return run.Stats().Executed == 3 && *run.Get<int>(projected, 101) == 32
        && *run.Get<int>(projected, 102) == 48;
}
```

增加视图只会复制依赖视图的节点。标为逐视图的输入需要逐个绑定。跨视图共享的输入只在视图键 0 绑定。视图身份也属于缓存键，因此两个视图可以各自拥有版本 1。只读资源可通过 `BindShared` 交接。版本只对同一计划、实例、端口和视图有意义。同一版本必须对应相同内容，包含会影响结果的事件、单位、随机种子与上下文。

## 选择依赖

| CMake 目标 | 适用范围 |
|---|---|
| [Maho::ComputeTypes](Public/Types/ComputeGraph/Types.h) | 纯值和逻辑引用。只依赖标准库。 |
| [Maho::ComputeGraph](Public/ComputeGraph/Graph.h) | 声明、编译、需求裁剪、版本比较、串行求值和候选提交。 |
| [Maho::ComputeCPU](Public/CPU/ComputeCPU/Batch.h) | 宿主提供已经启动的 TaskSystem，批量调度和按行并行。 |
| [Maho::ComputeAsset](Asset/README.md) | 通过现有 Asset 服务异步读入、验证、替换和绑定快照，运行时不依赖烘焙器。 |
| [Maho::ComputeRDG](Device/README.md) | 图间双缓冲、提交确认与异步复制声明。无需场景绘制。 |
| [Maho::ComputeRendering](Rendering/README.md) | 将同图内的设备列交给项目着色器写入 GPU Driven 刚体对象行。 |
| [Maho::ComputeParticles](Particles/README.md) 和 [Maho::ComputeParticlesRDG](Particles/Device/README.md) | 有上限的列、事件、身份与设备切片。项目提供算法。 |
| [Maho::ComputeField](Field/Public/ComputeField/Water.h) 和 [Maho::ComputeFieldRDG](Device/Field/Public/ComputeFieldRDG/Water.h) | 水波的 CPU 参考与设备实现。按需选择。 |
| [Maho::ComputeFieldBake](Field/PublicBake/ComputeField/Height.h) | 高度快照身份、编码、解码和采样替换。 |
| [Maho::ComputeBakeData、Maho::ComputeBakeGraph、Maho::ComputeBakeOffline](../../Tools/ComputeBake/README.md) | 仅桌面工具使用，分别接收领域 Codec、按类型请求图输出和提供水面范例。 |

## 哪些结果可以跨帧

- 纯求值使用 `Map` 或 `Add`。世界时钟发生改变时，只有读取了变更输入的节点需要重算。资源跨次复用依赖内容版本。项目可以用 `Compile(error, {.Recording=false})` 拒绝所有录制依赖，也可以用 `Supports(port, EDeadline::Host)` 只检查所需分支。编译校验声明的能力及单个节点预算。实际设备限制与着色器可用性在录制入口另行检查。
- 需要前态的计算通过 `Evolve` 声明。第一个端口是同类型前态，带时间的其余端口必须精确对应新步，静态配置不带时间。只允许世界级 CPU 状态，禁止视图参与推进。也可用 `Add` 加 `EPolicy::Evolution` 在回调中主动拒绝候选。此时 `Request` 检查新步的时间，普通求值仍检查所有依赖的采样窗。
- [TTimeline](Public/ComputeGraph/Timeline.h) 持有一个当前样本与至多一个待确认候选。用 `Reset` 恢复初始样本，`Begin` 绑定前态，按需绑定事件、请求新状态和执行，再 `Stage`。候选只有得到所有者的 `Confirm(CompletedStep)` 才替换已确认样本。失败用 `Cancel`，重试时保留输入和步号。展示方按值取得 `Current()`。计划内版本号与需要跨存档保存的内容版本分开管理。完整的固定步、失败前缀恢复与快照发布见 [ComputeWorld](../../Samples/ComputeWorld/README.md)。
- `Prepare` 后调用 `Plan()` 可取得拓扑有序的实际工作清单。CPU 工作排在录制之前。`ETransfer` 标记项目声明的上传或读回意图，实际复制、屏障与字节数仍由 RDG 负责。计算图不会解析任意回调的内部数据流。跨图读回可选用 [FBufferReadback](Device/Public/ComputeRDG/Readback.h)，必须持有原生产版本直至读回退休。

## 声明和排程

1. `Input<T>` 声明外部事实。`Map` 从函数签名推导值类型。`MapRows` 在给定容量和粒度内将一行映射为一行，输出元素须能默认构造和赋值。批内每次只写自己的行。需要多输入、显式拒绝或共享大对象时用 `Add<T>`、`Read<T>`、`Share<T>` 和 `WriteShared<T>`。回调必须交付且只交付一次。类型擦除回调内部的错误读写在运行时拒绝。
2. 按生产者在前的顺序声明，用 `Compile` 封存定义。禁止同一步反馈、外图引用和重名。内核实现、布局或精度变化应建立新定义并更换实例代次。捕获的只读配置必须覆盖计划寿命。禁止把世界地址、帧内句柄、隐式全局时间或可变闭包状态当作缓存外的输入。
3. `Require` 请求可用结果。`Request` 可同时限制采样时刻和最迟阶段。用 `BindSample` 交接有时间戳的只读版本。每个带时间的上游样本都须位于闭区间 `[目标步 − 最大滞后, 目标步]`，无时间戳的常量除外。合并请求须同时成立。`ActualStep` 报告最旧的采样步。`EDeadline::Host` 在录制前就需要结果，拒绝依赖瞬态录制的分支。设备结果须在读回完成后作为新输入重新绑定。
4. `Prepare` 从结果回溯到被绑定的输入或中间输出，逐项比较实际依赖的版本。通过 `Explain` 可查命中原因、内核修订、输出版本、时间跨度和本次声明的临时字节。未选端口没有决策。`FLimits` 限制工作项和声明的临时字节总和。原生函数内另行分配的内存、外部资源、设备用量由各自所有者检查。
5. 三选一执行。串行 `Execute` 也可在驱动线程声明图。只用 CPU 时调用 `ScheduleCPU`。有设备步骤时用 `ScheduleMixed`，先汇合 CPU 前驱，再由驱动线程执行瞬态节点。两种调度入口都由 TaskSystem 的提交线程调用并等待 CPU 批结束。工作线程不得再次提交或等待本图。按行任务声明整段内存的访问范围，分块数记在 `Stats().Chunks`。设备传输和图内资源访问由 RDG 记录。
6. 运行成功仅获得候选。状态所有者在确认后调用一次 `Commit`，放弃时用 `Cancel` 或销毁运行对象。失败后的重试新建 `FRun`，保留同一批输入。每个实例只保留上一次提交的活动集合，临时节点及其下游不会进入跨次缓存。无需提交时可只读取结果。物理图未接纳前不得消费提交对应的事件或推进设备状态。

## 谁负责时间和寿命

同一实例由一个驱动线程串行管理。手动驱动时，只有状态所有者调用 `AdvanceFrom(k)` 申请从 k 推进一步。空需求提交不清空缓存。同一步的展示缓存提交不抢占待确认推进，两个竞争的推进最多成功一个。回滚、换世界或切换计划时用 `Reset` 更新代次，领域同时重置自己的输入与事件历史。低层行为见 [Compute.Graph](../../Tests/Integration/ComputeGraph/Cases.cpp)。

`EPolicy::Transient` 表示在当前驱动上下文执行，不能被外部版本覆盖。回调可以提出上传、计算、拷贝等 RDG 声明。图内借用必须在本图结束前失效，禁止把句柄当作跨图资源。逻辑提交、RDG 接纳和设备完成是三个独立确认点。跨图读写遵循[设备所有权协议](Device/README.md)。内联求值由具体 VF 或材质承担，逻辑层不主动生成着色器或改排绘制。
