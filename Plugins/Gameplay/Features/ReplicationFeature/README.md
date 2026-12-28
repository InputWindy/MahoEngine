# ReplicationFeature

项目使用 [Replication Schema](../../../../Docs/ReplicationSchema.md) 选择要同步的字段和命令。C++ 与 Lua 共用[领域描述和编码器](Public/ReplicationFeature/ReplicationSchema.h)与[世界模型](Public/ReplicationFeature/ReplicationModel.h)。下文的原始记录接口适用于自己提供投影与准备函数的项目，同一绑定只选一种模式。

[复制 Feature](Public/ReplicationFeature/ReplicationFeature.h) 按观察者同步一个世界中获准公开的状态，并把该观察者的输入按序交给玩法裁决。**项目决定谁能看到什么、谁能写入什么、何时生效。** 注册组件不会自动把实体发给其他玩家。

以拾取道具为例。玩家发出拾取命令，权威世界检查归属、距离和库存后给出接受或拒绝的裁决。背包内容通过状态流发给本人，场景中道具的消失通过各自的可见集发给附近玩家。裁决和两份状态可能在不同时间抵达。必须逐次处理的动作走命令，允许跳过中间值的结果走状态。

[复制扩展](../../../../Docs/ReplicationExtensions.md)介绍空间候选集、[对象引用](../../../../Docs/ReplicationReferences.md)、服务端事件、[移动预测](Prediction.md)和[按端代码裁剪](../../../../Tests/Integration/ReplicationRoles/README.md)。这些能力可以单独选用。

## 按需接入

| 用途 | 编译目标 | 宿主选用的逻辑模块 |
|---|---|---|
| 共享[值类型](Public/Types/Replication/ReplicationTypes.h)或[实体标识](Public/Components/ReplicationComponent/ReplicationComponent.h) | `Maho::ReplicationTypes` 或 `Maho::ReplicationComponent` | 无 |
| 纯 C++ 编解码与契约检查 | `Maho::ReplicationSchema` | 无 |
| 通过 Lua 声明状态、命令与回调 | `Maho::ScriptFeature` 和 `Maho::ReplicationFeature` | `ECS Replication Script Log VFS Reflect` |
| 独立使用[命令日志](Public/Commands/Replication/Commands.h)、[预测与插值历史](Public/Commands/Replication/History.h) | `Maho::ReplicationCommands` | 无 |
| 工具独立生成、还原和确认[状态流](Public/Backend/Replication/IReplication.h) | `Maho::Replication` | `Replication` |
| 在玩法世界内投影、应用、裁决、发事件或纠正移动 | `Maho::ReplicationFeature` | `ECS Replication` |
| 复用空间索引筛选候选实体 | `Maho::ReplicationSpatial`，可选 `Maho::SceneSpatialBridge` | `ECS Replication SpatialAccel` |
| 用默认[通信端点](../../../Network/README.md)连接两个世界 | `Maho::ReplicationNetwork` | `ECS Replication Network` |
| 用可选[游戏消息服务](../../../Network/Public/Network/IGameTransport.h)连接两个世界 | `Maho::ReplicationNetwork` | `ECS Replication GameTransport` |

在宿主已有的构建目标上按需添加依赖。下例是使用默认通信端点的无头宿主，实际项目把全部逻辑模块合并在同一次 `maho_link_plugins` 调用中。

```cmake
target_link_libraries(Host PRIVATE Maho::Runtime Maho::ReplicationNetwork)
maho_link_plugins(Host ECS Replication Network)
```

## 身份与拓扑

- 会话层先确认对端身份、授权范围和数据版本，再由两端按相同的 `FReplicationScope{World, Epoch, Observer, Schema}` 打开绑定，各字段均非零。连接 ID、地址和收到的报文字段都不能证明玩家身份。一个 Feature 内每个 `Observer` 同时只能有一个绑定，构造时可指定容量。
- 一条绑定内，`Publisher` 发布状态、接收命令并给出裁决，`Subscriber` 应用状态、提交命令并接收裁决。专用服务器可为每位客户端各建一条绑定。房主也可以同时运行本地玩法。对等连接若需要双向发布，须分开约定两条投影、各自的写权和消息路由。连接的发起方不决定写权。
- 记录键为 `(Object, Generation, Domain)`。对象复用时换代，同一投影内同一对象各领域的代次须一致。原始接口由项目维护逻辑键到本地实体的映射，Schema 模式由模型维护。禁止把 ECS 槽位、地址或 C++ 对象布局当作跨进程协议。
- `FReplicationComponent` 可保存对象、代次、控制者和授权代次。控制权变更后递增或更换 `AuthorityEpoch`，使旧授权失效。`MayControl` 只核对已接纳的观察者、对象代次与授权，项目还需校验具体领域、动作、时机与参数。

## 原始记录示例 · 两个世界同步一个值

在已装载 `ECS` 和 `Replication` 的宿主驱动线程调用 `CopyScore()`。两个世界预先各有一个本地实体。示例只公开一字节积分，立即借用状态包和确认包，便于单独检查投影、提交和基线推进。完整场景见[世界契约测试](../../../../Tests/Integration/ReplicationWorldTests.cpp)。

```cpp
#include <ReplicationFeature/ReplicationFeature.h>

using namespace Maho;
using namespace Maho::Gameplay;

struct FScore { std::uint8_t Points; };

struct FInstallScore
{
    FEntity Entity;
    FScore Score;

    void operator()(IECSRegistry& Registry) const noexcept
    {
        *Registry.GetComponent<FScore>(Entity) = Score;
    }
};

bool CopyScore()
{
    constexpr FReplicationScope Scope{73, 1, 21, 1};
    constexpr FReplicationKey Key{89, 1, 5};
    TGameplayFramework<ESpaceDimType::Space3D> A, B;
    auto* Tx = A.AddFeature<FReplicationFeature>(Scope.World);
    auto* Rx = B.AddFeature<FReplicationFeature>(Scope.World);
    if (!Tx || !Rx || !A.Initialize() || !B.Initialize()) return false;
    if (!Tx->Open({Scope, EReplicationRole::Publisher}) ||
        !Rx->Open({Scope, EReplicationRole::Subscriber})) return false;

    const auto Source = A.GetRegistry().CreateEntity(FScore{7});
    const auto Target = B.GetRegistry().CreateEntity(FScore{0});
    if (!Source.IsValid() || !Target.IsValid()) return false;
    if (A.Tick({}) != EGameplayTickResult::Success ||
        B.Tick({}) != EGameplayTickResult::Success) return false;

    auto Project = [&](const IECSRegistry& Registry, FReplicationScope Peer)
    {
        std::vector<FReplicationRecord> Rows;
        const auto* Score = Registry.GetComponentConst<FScore>(Source);
        if (Score && Peer == Scope)
            Rows.push_back({Key, {std::byte{Score->Points}}});
        return Rows;
    };
    auto Prepare = [&](const IECSRegistry& Registry, FReplicationScope Peer,
                       FReplicationView, FReplicationView Next) -> std::optional<FInstallScore>
    {
        if (Peer != Scope || !Registry.GetComponentConst<FScore>(Target)) return {};
        if (Next.Records.empty()) return FInstallScore{Target, {0}};
        const auto& Row = Next.Records.front();
        if (Next.Records.size() != 1 || Row.Key != Key || Row.Payload.size() != 1) return {};
        return FInstallScore{Target, {std::to_integer<std::uint8_t>(Row.Payload[0])}};
    };

    using R = EReplicationResult;
    if (Tx->Publish(A, Scope, 512, Project) != R::Success) return false;
    if (Rx->Apply(B, Scope, Tx->State(Scope)->Packet(), Prepare) != R::Success) return false;
    if (Tx->Confirm(Scope, Rx->State(Scope)->Ack()) != R::Success) return false;
    return Tx->State(Scope)->Current().Complete &&
           B.GetRegistry().GetComponentConst<FScore>(Target)->Points == 7;
}
```

示例约定撤回积分后清零。实际项目可隐藏表现、移除组件或销毁副本，按领域的写权与生命周期决定。

## 世界与网络的交接点

1. **先等世界可访问。** 复制后端在模块启动线程串行调用。宿主在同一线程驱动世界与绑定。`Tick` 返回 `Pending` 时先 `FinishTick()` 并检查结果。发布、应用和裁决内部通过 `WithCompletedTick` 进入成功且无在途任务的世界。回调内禁止重入推进、装卸或再次操作同一 Feature。异步回调只投递数据。
2. **投影完整可见集。** 每次 `Publish` 都输入该观察者此刻获准接收的全部键，遗漏即撤回。降低 `Priority` 可以延后更新，它只参与发送端调度。按字节预算分批时，`Full` 表示从空基线开始，`Complete` 表示本批已追上本次投影。两者独立。必须同时生效的字段放在同一条可容纳的记录中。预算、撤权与重发条件见[状态流契约](State.md)。
3. **先验证，后提交。** `Prepare` 只读检查当前世界和整个候选视图。预先完成解码、分配和业务校验，返回拥有所需数据且可无失败执行的 `noexcept` 操作。返回空或准备抛出异常时保留原基线，异常由调用方处理。完成 `Apply` 后才能对外给出新确认。需要跨调用保存包、记录或命令时先复制，借用视图会随所属对象变更或销毁而失效。
4. **区分命令接收与业务裁决。** 订阅方用 `Commands(Scope)->Submit(Step, Key, Grant, Payload)` 排入命令。发布方在领域允许的时机调用 `DecideNext(World, Scope, Decide)`。`Decide` 须为 `noexcept`，返回 `true` 或 `false` 分别记录接受和拒绝，返回空的 `std::optional<bool>` 时不修改世界，保留命令稍后再判。`DecideNext` 返回成功表示已作出终态裁决，拒绝也属于终态。订阅方只在新增裁决区间 `[First, Last]` 内检查 `Accepted(Sequence)`，`First == 0` 表示没有新增裁决。
5. **按领域校正预测。** 权威快照须自行携带它实际处理到的输入序号。`TPredictionHistory::Correct` 从该快照重放后续输入，步进函数需确定且无外部副作用。另行到达的裁决回执可能已覆盖更多输入，不能拿它裁掉预测历史。`TInterpolationHistory` 只在有足够样本且间隔符合要求时提供插值，传送、代次变化或时间轴断裂时清空相应历史。

## 接入消息通道与恢复

[通用连接适配](Public/Network/ReplicationNetwork/ReplicationLink.h) 使用 `TReplicationLink<TRoute>`。两种通道都由宿主串行驱动 `Pump()` 和 `PollEvent(Event)`。收到 `Connected` 且会话层接纳该对端后，两端各自为已打开绑定的 `Feature` 创建连接适配对象，使用本端事件里的连接标识。

| 接入步骤 | [默认端点](Public/Network/ReplicationNetwork/EndpointLink.h) | [游戏消息服务](../../../Network/Public/Network/IGameTransport.h) |
|---|---|---|
| 头文件 | `<ReplicationNetwork/EndpointLink.h>` | `<ReplicationNetwork/ReplicationLink.h>` 和 `<Network/IGameTransport.h>` |
| 借用服务 | `auto Service = GetService<INetwork>();` | `auto Service = GetService<IGameTransport>();` |
| 确认借用有效后创建通信对象 | `auto Channel = Service->CreateEndpoint();` | `auto Channel = Service->Open();`，一个进程共用一个会话 |
| 接收连接 | `Listen` 后等待 `Connected` | `Listen` 指定非零端口。取出 `Incoming` 后手动 `Accept(Event.Peer)` 或 `Disconnect(Event.Peer)` |
| 绑定已接纳连接 | `FReplicationLink Link{Feature, Scope, FEndpointRoute{Event.Connection}};` | `TReplicationLink<FGameRoute> Link{Feature, Scope, FGameRoute{Event.Peer, Mode}};` |

先检查 `Service`，再检查 `Channel`。主动连接的一端调用 `Connect`，两端都要检查每次 I/O 的结果。下表中 `Net` 为 `*Channel`。游戏消息服务的 `Mode` 须在两端一致，选 `EDelivery::Ordered` 可让全部消息有序，选 `EDelivery::Independent` 允许状态快照丢失或乱序，命令、事件、裁决、回执、应用确认和重建请求仍走有序通道。加密连接建立后仍须验证玩家身份。完整接线见[两种交付方式的双进程重连测试](../../../../Tests/Integration/GameTransportReplicationTests.cpp)。

| 驱动位置 | 操作 |
|---|---|
| 发布方 | 将匹配的消息交给 `Link.Receive(Event)`，按业务预算裁决命令。用 `Link.AdvancePublisher(Net, World, ByteBudget, Project)` 推进状态、裁决和事件，分别检查 `Image`、`Decisions` 和 `Events`。使用模型时省略 `Project`，也可分别调用 `Publish`、`Flush` 和 `FlushEvents`。 |
| 订阅方 | 在世界可访问时调用 `Link.Receive(Event, World, Prepare)`。使用模型时省略 `Prepare` 并在同步点执行 `Feature.Dispatch(World)`。通过 `Link.Flush(Net, MessageLimit)` 发送应用确认、事件回执、重建请求和待发命令。 |
| 双方 | 区分传输、状态、命令三类返回值。发送回压时继续消费事件并稍后重试，切勿重复提交同一动作。永久超限需调整配置或拆分领域数据。领域临时拒绝应用时，待就绪后调用 `RequestRebuild()` 并继续推进。 |

默认端点适用于可信通信路径，默认使用有序消息。两端已绑定数据报端点、约定远端地址、报文上限和非零路径代次后，可改用 `FEndpointRoute{Id, FDatagramPath{Remote, MaxBytes, Generation}}`。`MaxBytes` 包含消息标记和路径代次，不含 IP、UDP 头，须符合两端配置。此时只有状态快照走数据报。数据报来源和路径代次仅用于路由和过滤旧包。

使用任一独立交付路径时，即使世界没有新变化，宿主仍须按重试节奏驱动发布与确认，才能修复末包丢失。混合链路在等待队首确认时至多提前补发一个相邻包，详见[重发次序](State.md#独立消息的重发次序)。`BasePending` 允许等待缺失的在途基线，`NeedFull` 需要按当前权限重建。

当状态、裁决与事件竞争额度时，使用 `AdvancePublisher`。优先方实际获准发送、另一方受阻时才交接优先权。部分写出、同轮重试、双方都受阻不会消耗轮次。共享发送额度时，状态优先且窗口暂时容不下所需更新，可以暂缓较小的裁决，等待可用字节累积。独立 UDP 的回压不占用 TCP 额度。订阅方在一次 `Flush` 中每接纳一条消息就重新检查命令和应用确认，直到没有待发项、达到条数上限或发送受阻。仍需宿主持久推进传输，检查临时回压和永久超限。

### 命令窗口与临时回压

建立绑定时协商兼容的 `FCommandLimits`。订阅方的 `MaxPending`、`MaxPayloadBytes` 和 `MaxBufferedBytes` 应分别不超过发布方的接收上限。字节预算计入每条命令的 `KCommandHeaderBytes`，单条编码后的命令还须能通过两端的有序通道。

例如订阅方可以同时发两条命令，发布方只能暂存一条。命令 1 尚未裁决时，命令 2 已经送达，`Link.Receive(Event)` 仍可能返回 `Transport == Ok` 且 `Command == WindowFull`，字节额度不足时则返回 `Capacity`。发送方在同一连接上再次 `Flush` 不会自动补发已送达的命令 2。

发布方遇到可恢复的容量不足时，保留拥有消息内容的原事件，暂停向该绑定递交后续命令。裁决前序命令腾出空间后，按原顺序重试 `Receive`。暂存也须有界。无法保留事件时，按下述短暂断线流程恢复。若单条命令本身超限，等待无法释放出足够空间，需先处理配置或协议不兼容。见[命令条数与字节额度测试](../../../../Tests/Integration/ReplicationLinkTests.cpp)。

### 恢复与退出

- **短暂断线。** 销毁旧连接适配对象。两端仍保留同一绑定、命令日志和授权，且会话层确认连续性时，使用新连接事件中的标识重新绑定传输。使用 `FDatagramPath` 时还须更换路径代次。新连接首次发布重新投影，未裁决或回执丢失的命令按原序号重发。不要为重试再调用一次 `Submit`。
- **连续性丢失。** 任一端丢失日志、裁决方更换或会话重启时，退役旧绑定，协商新 `Epoch`，按业务规则对账。进程内日志只在存续期内防止重复裁决。外部交易的持久化、断电恢复和幂等由对应领域负责。
- **正常退出。** 停止产生新输入，按项目要求等待应用确认或明确放弃。先销毁连接适配对象，再 `Close(Scope)` 或关闭世界。Feature 解绑时销毁各流并归还服务借用。销毁端点或游戏会话后再归还对应的 `INetwork` 或 `IGameTransport` 借用。独立工具使用 `IReplicationService` 时同样要在借用期内调用 `DestroyStream`。

本层不提供对端认证、加密、穿透、中继、匹配、自动选主或通用物理回滚。跨进程断线与预测纠正见[双进程测试](../../../../Tests/Integration/NetworkProcessTests.cpp)，消息拥塞和丢序恢复见[链路测试](../../../../Tests/Integration/ReplicationLinkTests.cpp)，时间与命令边界见[策略测试](../../../../Tests/Integration/NetworkPolicyTests.cpp)。
