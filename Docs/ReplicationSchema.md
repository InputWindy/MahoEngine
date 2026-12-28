# C++ 与 Lua 共用的玩法复制契约

玩家控制一个角色，所有相关玩家看到生命值，持有者额外看到护盾，受击闪光只在本机更新。把数据定义、接收范围和命令处理分开声明，更换玩法实现语言时保持相同的线上定义。

[候选集、引用、事件、预测与按端裁剪](ReplicationExtensions.md) · [完整 Lua 与 C++ 双向测试](../Tests/Integration/ReplicationLuaTests.cpp) · [原生多观察者测试](../Tests/Integration/ReplicationModelTests.cpp) · [TCP 重连示例](../Tests/Integration/ReplicationModelLinkTests.cpp)

## 一份声明的两种写法

一个端点对一种组件采用一份描述。以下两个版本可以分别运行在不同端点。请勿在同一个模型里重复注册。

```lua
local M = require("maho")
local Identity = M.NativeComponent("Replication")
local Stats = M.Component{Name="Game.Stats", Version=1, Fields={
    HP=M.Int32(100), Shield=M.Int32(), Flash=M.Float()
}}
M.Replication{Component=Stats, Domains={
    {Id=1, Name="Public", Fields={"HP"}, Authority=M.Authority.Server,
        Audience=M.Audience.Relevant, Priority=100, Frequency=20},
    {Id=2, Name="Private", Fields={"Shield"}, Authority=M.Authority.Server,
        Audience=M.Audience.Owner}
}}
local Spend = M.NetworkCommand{Name="SpendShield",Id=8,Version=1,
    Direction=M.Direction.OwnerToAuthority,Fields={Amount=M.Int32()}}

M.GameplayFeature{Name="ShieldRules",Execution=M.Execution.Authority,
    Access={Write={Stats, Identity},Structural=true},Handles={Spend},
    OnAttach=function(ctx)
        ctx:Spawn{[Identity]={Controller=21},[Stats]={Shield=12}}
    end,
    OnCommand=function(ctx, cmd)
        local s = ctx:Get(cmd.Entity,Stats)
        local cost = cmd.Data.Amount
        if not s or cost <= 0 or cost > s.Shield then return M.Decision.Reject end
        s.Shield = s.Shield - cost
        return M.Decision.Accept
    end
}
M.GameplayFeature{Name="ShieldHUD",Execution=M.Execution.Client,
    Access={Read={Identity},Write={Stats},Commands={Spend}},
    Observe={{Component=Stats,Fields={"HP","Shield"},Source=M.ChangeSource.Replication}},
    OnTick=function(ctx)
        if not ctx.Input then return end
        for e in ctx:Query(Stats,Identity) do
            if ctx:IsOwner(e) then ctx:Submit(Spend,e,{Amount=ctx.Input}) end
        end
    end,
    OnChanged=function(ctx,e,change)
        local s = ctx:Get(e,Stats)
        if change.Old.HP and change.New.HP < change.Old.HP then s.Flash = 1 end
    end,
    OnDecision=function(ctx,result)
        ctx:Output({Sequence=result.Sequence,Accepted=result.Accepted})
    end
}
```

这里的 `ctx.Input` 由项目按次传入。一次点击后清空输入，避免下一次 Tick 重复提交。示例假设一个本地玩家持有一个角色。实际游戏还需检查动作时机、消耗规则等业务条件。

```cpp
#include <GameplaySchema/GameplayFields.h>
#include <ReplicationFeature/ReplicationFeature.h>

using namespace Maho;
using namespace Maho::Gameplay;
struct FStats { float Flash = 0; std::int32_t Shield = 0, HP = 100; };

struct FServer
{
    std::unique_ptr<FGameplaySchema> Stats;
    FReplicationModel Model{EReplicationRole::Publisher};
    TGameplayFramework<ESpaceDimType::Space3D> World;
    FReplicationFeature* Tx = World.AddFeature<FReplicationFeature>(73, Model);

    bool Start()
    {
        using namespace GameplayFields;
        Stats = FGameplaySchema::Native<FStats>("Game.Stats",{
            Input<FStats>("Shield",&FStats::Shield), Input<FStats>("HP",&FStats::HP),
            Input<FStats>("Flash",&FStats::Flash)
        },true,1);
        auto& S = Model.Schema();
        if (!Tx || !Stats ||
            !S.AddDomain({1,"Public",Stats.get(),{{"HP"}},EReplicationAudience::Relevant,100,20}) ||
            !S.AddDomain({2,"Private",Stats.get(),{{"Shield"}},EReplicationAudience::Owner}) ||
            !S.AddCommand({8,"SpendShield",1,{{"Amount",EGameplayScalar::Int32}}}) ||
            !S.Seal()) return false;
        if (!Model.Handle("SpendShield",[this](const FReplicationInvocation& Call)
        {
            const auto* Row = Call.Registry.GetComponentConst<FStats>(Call.Entity);
            const auto* Amount = Call.Data.FindMapValue("Amount");
            if (!Row || !Amount || Amount->AsInt() <= 0 || Amount->AsInt() > Row->Shield)
                return EReplicationDecision::Reject;
            return Call.Set(Call.Entity,*Stats,"Shield",
                FGameplayValue::MakeInt(Row->Shield - Amount->AsInt()))
                ? EReplicationDecision::Accept : EReplicationDecision::Reject;
        })) return false;
        if (!World.Initialize() || !Tx->Open({{73,1,21,S.Version()},Model.Role()})) return false;
        return World.GetRegistry().CreateEntity(
            FReplicationComponent{.Controller=21}, FStats{.Shield=12}).IsValid();
    }
};
```

- 纯 C++ 项目链接 `Maho::ReplicationFeature`，装配 `ECS Replication`。独立校验字段和报文只需 `Maho::ReplicationSchema`。不需要 VM、网络连接或图形设备。
- Lua 项目另链接 `Maho::ScriptFeature`，默认后端装配 `Script Log VFS Reflect`。每个世界按模型、脚本、框架的顺序构造。在 `Load` 前调用 `Scripts.BindReplication(Model)`，之后 `Scripts.Load(GetServiceRegistry(), Source)`、`Scripts.Install(World)`、`World.Initialize()`。初始化世界前，用同一模型添加 `FReplicationFeature`。检查每次结果。脚本加载负责封存 Schema。
- 一个模型只挂接一次，描述、回调及脚本要活到世界退出。加载失败时丢弃本次装配。原生访问器在临时副本上同步执行。每个 setter 只改自己描述的值，不得重叠、持有引用或产生外部副作用。
- 接入传输时链接 `Maho::ReplicationNetwork`，装配 `Network` 或 `GameTransport`。会话层将已接纳的连接绑定到观察者。传输层不解释实体、字段和命令。

## 协议、身份与写权

1. 同一份契约中领域 ID 全局唯一，领域名在组件内唯一。0 与 `UINT32_MAX` 由协议保留，声明父依赖时还保留 `UINT32_MAX-1`。命令有独立的 ID 和名字空间。组件名、版本、投影字段顺序、类型、枚举集合、量化范围、接收者类别和命令定义须一致。优先级、采样频率、未同步字段和本机偏移不参与协议版本。用 `Schema.Version()` 打开会话，线上还校验具体载荷的布局标记。版本不符拒绝应用，项目负责协商升级。
2. 支持布尔、定宽整数、有限浮点、向量、GUID、枚举、标签以及展开后的定长字段，如 `Items.1`。浮点或向量可用 `{Name="Speed",Min=0,Max=8,Bits=12}` 量化。每通道 1 到 8 位用一个字节，9 到 16 位用两个字节，超范围拒绝。[实体引用](ReplicationReferences.md)显式声明为 Entity 或 Parent，线上保存对象号和代次。本地实体句柄、任意 Lua 表、函数和 VM 引用不进入报文。
3. 权威端为带 `FReplicationComponent` 的实体建立映射。对象号为零时，首次发布分配高半区的单调 ID。项目指定低半区的非零 ID 时必须提供非零对象代次，重用旧号必须递增。模型在世界存续期间记录手工编号的退役代次，大量一次性对象宜用自动编号。一个订阅模型绑定一个观察者。退出可见集销毁该本地副本，重新出现时重新解析句柄。
4. `SetRelevance` 可在装配前设置项目的可见性谓词，缺省允许全部活动复制对象。可用 `SetCandidates` 先收集共享候选集，再逐观察者检查相关性和领域权限。可在 Owner 和 NonOwnerRelevant 两个互斥领域为同一字段选择不同精度。客户端持有控制权也不能改已投影字段。权威端用 `Transfer` 变更控制者并推进授权代次。控制权允许提交命令，业务接受仍由处理器决定。
5. Lua 由上下文检查写权，原生命令用 `TargetWrites` 声明目标字段。原生 Feature 处理本地写入时经过 `Model.Write` 或 `CanWrite`，禁止通过裸 ECS 访问绕过约束。C++ 代码拿到可写 Registry 后仍有直接写内存的能力。运行时角色筛选在脚本加载后生效，加载的脚本顶层代码仍会执行。要排除另一端的实现，请将私有代码分文件并使用[按端构建](../Tests/Integration/ReplicationRoles/README.md)。
6. `OnCommand` 或原生 `Handle` 只暂存字段修改。拒绝、延期、非法参数、过期授权或处理异常均不发布补丁。延期后命令保留在队首。C++ 使用 `Call.Set`，`Call.Registry` 提供提交前的只读视图。Lua 闭包和外部副作用不能回滚，不要在裁决期修改它们。

## 宿主驱动节奏

在一个驱动线程串行推进。每次 `WithCompletedTick` 要求世界已经完成初始化或最近一次 Tick 成功结束。异步 Tick 仍在运行时先用项目现有的 `FinishTick` 收尾。框架不强制网络频率。

| 交接点 | 直接使用 Feature | 连接适配器 |
|---|---|---|
| 客户端输入 | Lua `ctx:Submit` 或原生 `Model.Submit`，从 `Commands(S)` 读取报文 | 驱动客户端发送 |
| 权威端 | `ReceiveCommand` 后在同步点 `DecideNext(World,S)`，从 `Received(S)` 读取裁决 | `Receive(Event)`，由宿主裁决 |
| 发布状态 | `Publish(World,S,Budget)`，成功后读 `State(S)->Packet()` | `AdvancePublisher(Net,World,Budget)` |
| 服务端事件 | Lua `ctx:Emit` 或原生 `Model.Emit`，`PrepareEvent` 成功后发包 | 复用 `AdvancePublisher`，分别检查 `Image`、`Decisions` 和 `Events` |
| 事件接收与确认 | `ReceiveEvent` 入队，`Dispatch` 后返回事件回执，权威端 `ConfirmEvents` | `Receive(Event,World)` 入队，派发后通过 `Flush` 回执 |
| 客户端 | `Apply(World,S,Packet)`，成功后回传 `State(S)->Ack()`。裁决经 `ConfirmCommands` 收取 | `Receive(Event,World)` |
| 交付 | 权威端 `Confirm` 推进基线。客户端 `Dispatch(World)` 派发通知 | 仍由宿主显式 `Dispatch` |

例如模拟每秒 60 次、每三个 Tick 发布一次，频率 10 Hz 的领域有变化时通常每六个 Tick 重新采样。频率使用模拟时间。首次出现、授权切换、强制全量等可以提前采样。每次发布重新判断权限，不能用降频延迟撤权。投影按领域做差量，字节预算不足时分批交付。一次成功的应用只提交当前批次，`Complete` 表示当次发布是否已追上目标。需要同时到达的字段应归入同一领域。

- 收包先校验并准备整个候选映像，ECS 批次提交成功后才产生应用确认。失败保留旧映像、原有实体和确认。重发、乱序、重建和基线边界见[状态流契约](../Plugins/Gameplay/Features/ReplicationFeature/README.md)。
- 观察队列保存已提交变化的副本，`Old` 不披露本次新授权字段的旧值。撤权同时移除未派发通知中的失权数据。多个包后才派发时，`ctx:Get` 读取最新实体，事件内容对应当次提交。使用 `change.New` 读取该次更新。队列额度耗尽时先派发再重试。回调失败返回 false，项目应停止本轮玩法，不重放有外部副作用的回调。
- 临时断线保留绑定和日志。决定放弃连续性时调用 `Close(World,S)` 清理副本，重建绑定更换会话 Epoch。存在绑定时不允许外部解绑模型 Feature。完整世界退出统一销毁注册表。
