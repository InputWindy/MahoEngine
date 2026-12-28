# Gameplay 复制扩展

在[共享协议](ReplicationSchema.md)之上，项目分别选择谁进入候选集、对象关系如何还原、哪些动作必须逐次交付、如何显示未确认的输入、哪些源码随应用发布。选用其中一项无需同时启用其他四项。

| 问题 | 项目提供 | 复制层保证 | 可执行样例 |
|---|---|---|---|
| 哪些对象值得检查 | 分组、查询、逐观察者谓词 | 共享查询，独立投影、授权和确认 | [万对象对照](../Tests/Integration/ReplicationInterestTests.cpp) |
| 跨世界怎样指向同一对象 | 普通引用或父依赖 | 按对象号和代次解析，延迟修复，失权后清理 | [两种语言互通](../Tests/Integration/ReplicationReferenceTests.cpp) |
| 哪些动作必须逐次通知 | 消息类型、方向、接收函数 | 有界队列、顺序、回执、重发前复核 | [多观察者](../Tests/Integration/ReplicationEventTests.cpp) · [TCP 重连](../Tests/Integration/ReplicationModelLinkTests.cpp) |
| 客户端如何立即响应 | 确定性推进与权威约束 | 记录输入、回到权威状态、重演剩余输入、独立平滑显示 | [2D 与 3D](../Tests/Integration/ReplicationPredictionTests.cpp) |
| 哪些实现可以进入产物 | 按端分组的 C++ 文件和 Lua 模块 | 构建期选择文件，双端宿主按世界装配 | [三种目标](../Tests/Integration/ReplicationRoles/README.md) |

## 候选集与权限

令观察者为 `p`，查询组为 `g(p)`，实体为 `e`。先算组内共享的 `Candidates(g)`，再求 `Active(e) && Relevant(e,p) && HasProjection(e,p)`。有父依赖时，每一级祖先也必须满足这些条件。最后按 Owner、NonOwnerRelevant 和 Relevant 选择字段。两个玩家即使使用完全相同的空间区域，也不会共享字段值的授权、命令日志或确认基线。

在权威模型挂接世界前调用 `SetCandidates` 和 `SetRelevance`。下面的 `Groups` 和 `Regions` 由项目维护。组号非零，只有查询输入完全相同的玩家才能共用同一组和修订号。

```cpp
#include <ReplicationSpatial/SpatialCandidates.h>

FSpatialCandidates Queries;
if (!Model.SetCandidates(
    [&](FReplicationScope S) { return Groups.at(S.Observer); },
    [&](const IECSRegistry&, FReplicationGroup Group, std::vector<FEntity>& Out)
    {
        const auto& Region = Regions.at(Group.Group);
        return Queries.Append(Index, Region.Bounds, Out, Region.LayerMask);
    })) return false;
if (!Model.SetRelevance(CanSee)) return false;
```

- 普通列表、队伍、房间或自定义规则可以直接填写 `Out`。空间示例额外链接 `Maho::ReplicationSpatial`，宿主选用 `SpatialAccel`。查询使用现有空间索引，用户数据为本世界的 `FEntity::Pack()`。可以用 `Maho::SceneSpatialBridge` 同步实体包围盒，也可以使用项目已有的同类索引。数据不会把这个本地句柄发到线上。
- 先同步空间索引，再发布或执行相关性检查。查询、谓词和捕获对象须覆盖模型挂接期，索引与服务借用须覆盖每次查询。回调在世界驱动线程同步执行，不能重入、写世界或并发修改索引。支持多区域并集和额外常驻实体，重复和失效句柄不会产生额外记录。
- 相同世界步、组件写版本、组号和修订号复用一次查询及对象查找。区域、图层或外部查询数据变化时推进修订号，重新发布。查询失败拒绝此次投影。未建立有效候选集或组已切换时，旧候选不能用于授权。权威端在裁决输入和发出事件时再次检查当前权限。检查所需的数据变化时，项目须保持空间索引同步，细粒度权限始终放在 `SetRelevance`。
- 不调用 `SetCandidates` 时遍历全部复制对象，适合人数少、整局可见或密集场景。是否启用空间查询由项目按测量结果决定。`Stats().Visited` 是本次访问数，`Gathers` 和 `SharedSelections` 是累计查询与复用次数。

## 对象引用和父依赖

`Entity` 表示可空引用，`Parent` 表示该对象的可见性依赖。引用在 C++ 和 Lua 两侧都要显式声明。只写本地 Entity 字段不会自动联网。每个非空目标使用 64 位对象号与 32 位代次。缺少父对象时子树只在传输基线中保留，ECS 提交、变化通知和事件会等待。普通引用遇到不可见目标时置空。完整声明、临时句柄解析和失败重试见[对象引用](ReplicationReferences.md)。

## 服务端事件

持续可见的结果写入状态，例如扣血后的生命值。需要裁决的输入用 `OwnerToAuthority`，例如请求攻击。已经发生的短暂效果用事件，例如命中提示。事件不会为后来加入的玩家重演。

| 方向 | 接收者 | `Emit` 的观察者参数 |
|---|---|---|
| `AuthorityToOwner` | 当前控制者，须匹配授权代次 | 省略 |
| `AuthorityToObserver` | 指定且获准看到该对象的观察者 | 必填非零 |
| `AuthorityToRelevant` | 已安装该对象且仍符合可见条件的观察者 | 省略 |

事件和输入共用消息名与编号空间。方向参与协议版本，不能把事件当客户端命令调用。下面的 C++ 与 Lua 是同一条声明。两端分别选择一种写法。

```cpp
if (!Model.Schema().AddCommand({8, "Impact", 1, {{"Power", EGameplayScalar::Int32}},
    EReplicationDirection::AuthorityToOwner})) return false;
// Seal 前注册其他领域。接收方在模型挂接前调用 Model.OnEvent("Impact", Handler)。
// 权威端在玩法结果已提交后发出。
auto Sent = Model.Emit(Target, "Impact",
    FGameplayValue::MakeMap({{"Power", FGameplayValue::MakeInt(7)}}));
if (Sent.Result != ECommandResult::Success) return false;
```

```lua
local Impact = M.NetworkEvent{
    Name="Impact", Id=8, Direction=M.Direction.AuthorityToOwner,
    Fields={Power=M.Int32()}
}
M.GameplayFeature{
    Name="Effects", Execution=M.Execution.Client, Events={Impact},
    OnEvent=function(ctx, ev)
        ctx:Output(ev.Data.Power)
    end
}
-- 权威端 Feature 在 Access 中声明 Emits={Impact}。
-- 在普通玩法回调中调用 ctx:Emit(Impact, target, {Power=7})。
```

完整调用见 [Lua 测试的 Events](../Tests/Integration/ReplicationLuaTests.cpp)。指定观察者可传正整数或 16 位十六进制字符串。Lua 复制参数值，后续修改源表不会改变事件。禁止在命令裁决过程中对外发事件。先提交权威修改，再在正常玩法阶段发出。原生回调同样遵循无重入约束。

### 交付与重连

1. 权威端只给已有应用确认的副本排队。单播无目标返回 `WrongScope`，广播允许零接收者。广播入队遇到某一方窗口满，本次在其他队列上的新增项一起撤销。接收后的执行结果按观察者分别确认。C++ 检查 `Result` 和 `Recipients`。Lua 声明不合法或入队失败会让本次回调失败，不能靠重放带外部效果的回调恢复。
2. 项目在世界驱动线程推进 `AdvancePublisher`，分别检查 `Image`、`Decisions`、`Events`。状态允许独立交付，事件与事件回执始终有序。重建前先推进新的权限投影。状态、裁决和事件竞争同一额度时轮换，让较大的消息有机会积累可用字节。有独立额度的快照可在有序通道阻塞时继续。
3. 客户端通过 `Receive` 收包，成功应用状态后在世界同步点调用 `Dispatch`。先派发变化通知，再派发事件，随后派发输入裁决。回调读取的 `BaselineStep` 是入队时该接收者确认的状态步号。同一条广播在不同接收者上的数值可能不同。若业务需要精确发生时刻，在事件字段中显式声明。
4. 自行驱动传输时，发布方调用 `PrepareEvent(World,S,Index,Packet)`，成功后在日志变动前消费借用字节。订阅方调用 `ReceiveEvent`，完成派发后从 `ReceivedEvents(S)->Receipt()` 读取回执，发布方用 `ConfirmEvents` 确认。两个方向的报文标记独立。处理新回执时逐项检查返回区间内的 `Accepted`。
5. 重连要保留双方的绑定和日志，按新连接创建适配器。发送方在每次取包时复核对象、代次、授权和可见性。失效后只发送同序号的取消记录，已排队未派发的原消息可被替换。已经执行的动作不能撤销。需要换会话时用新的 Epoch。
6. 重建分包临时缺数据时，发送方的 `BasePending` 表示暂缓，继续推进状态。接收方已持有的事件也可等待缺失的目标或授权。出现更高代次、完整状态确认目标缺失或超过 `FReplicationBinding::MaxEventWaitImages` 后拒绝旧消息。默认从首次等待起最多等待 64 次成功提交，设为 0 可立即拒绝。重复包和重复 `Dispatch` 不计数。传输完全停顿时仍由宿主处理断线。
7. 输入与事件各有独立日志。使用同一份 `FCommandLimits` 限制每个方向的条数、载荷和总编码字节，两端应配成兼容的额度。发生暂时容量不足时，保留消息并按序重试，撤销消息接收失败时暂停派发。回调失败可能已经产生副作用，必须结束本轮玩法。该机制保证同一有效日志内去重，不提供进程崩溃后的持久事务。

## 输入与预测

[固定步移动协议](../Plugins/Gameplay/Features/ReplicationFeature/Prediction.md)提供原生 `TMovementProtocol<2/3>`、`TMovementPrediction<2/3>` 和独立 `TPredictionDriver`。客户端立即模拟，拒绝时撤销预测，接受时等待权威状态推进确认水位，再重演其余输入。展示层平滑修正与远端插值独立于 ECS。默认实现只处理固定步移动。项目负责碰撞、玩法约束和额外模拟依赖，Lua 玩法若需要调用原生移动预测器，应通过项目绑定公开所需的操作。

## 两端裁剪

项目通过 [maho_gameplay_role](../Tests/Integration/ReplicationRoles/README.md) 分组 C++ 翻译单元与 Lua 模块。GameServer 和 GameClient 只编入共享及本端文件。GameHost 包含两端，各世界按自己的角色装配。共享模块中仍应只放协议与通用逻辑，脚本内的 `Execution` 控制运行时调用。CMake 无法替项目检查额外静态库、独立资源包或共享源文件内的私有函数。编译角色不替代权威端的逐次授权。
