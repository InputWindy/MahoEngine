# Lua 玩法开发

联机项目参见 [C++ 和 Lua 共用的复制契约](ReplicationSchema.md)，包含角色选择、字段权限、命令裁决与接收通知。单机宿主无需加载复制或通信模块。

开发入口是 [GameplayScripts.h](../Plugins/Gameplay/Features/ScriptFeature/Public/ScriptFeature/GameplayScripts.h)。[脚本契约测试](../Tests/Integration/GameplayLuaContracts.cpp) 展示了加载模块、安装 Feature、逐帧输入和读取输出的完整调用顺序。

## 数据和行为如何组合

| 组件 | 消费者 | 可运行的例子 |
|---|---|---|
| C++ | C++ | 物理后端发布刚体速度和场景变换 |
| C++ | Lua | [脚本请求速度、设置父子关系和材质槽](../Tests/Integration/GameplayBindingsTests.cpp) |
| Lua | C++ | [原生 Companion 读写动态 HP 列](../Tests/Integration/GameplayLuaContracts.cpp) |
| Lua | Lua | [Heal 修改动态 HP 列，ObserveHealth 读取并输出](../Tests/Integration/GameplayLuaContracts.cpp) |

世界的注册表持有实体与组件数据，VM 持有函数。每种动态组件只登记一次，名称和版本是逻辑契约，当前世界中稳定的描述地址是 ECS 类型标识。原生组件沿用 `MakeComponentDesc<T>()`，不建立第二份存储。多个 Feature 共享一个世界的 VM，按 Gameplay 驱动线程顺序调用。命令和组件字段只交换普通值，不暴露 GPU、物理后端、服务借用或列地址。

## 从一个脚本开始

宿主链接 `Maho::Runtime Maho::ScriptFeature`，选用现有的 `ECS` 和 `Script`。默认提供方另需 `Log VFS Reflect`。宿主须按自身模块清单列全依赖。Lua 玩法入口要求支持 Lua、宿主函数和严格沙箱的 Script 提供方，开启指令限额时还要求指令计数。原有 `FScriptFeature` 继续支持实体脚本工厂。

```cpp
#include <ScriptFeature/GameplayScripts.h>

struct FWorld
{
    Maho::FGameplayScripts Scripts;
    Maho::TGameplayWorld<Maho::ESpaceDimType::Space2D> Game;

    bool Open(std::string_view Source)
    {
        auto& Services = Maho::GetServiceRegistry();
        return Scripts.Load(Services, Source, "Game.lua")
            && Scripts.Install(Game)
            && Game.Initialize({"Example"}, Services);
    }

    bool Tick(std::uint64_t Frame, double Dt, std::int64_t Damage)
    {
        return Scripts.SetInput(Maho::FScriptValue::MakeInt(Damage))
            && Game.Tick({.FrameNumber=Frame, .DeltaTime=Dt})
                == Maho::EGameplayTickResult::Success;
    }
};
```

宿主启动插件后，把下方 Lua 源码传给 `Open`。`Game.lua` 是诊断用的脚本名。首次调用 `Tick(1, 1.0/60, 7)` 成功后，`Scripts.Output().FindMapValue("hp")->AsInt()` 应为 93。

```lua
local M = require("maho")
local Health = M.Component {
    Name = "Game.Health", Version = 1,
    Fields = { current = M.Int32(100), dead = M.Bool(false) }
}

M.GameplayFeature {
    Name = "Spawn", Order = 0, Write = { Health }, Structural = true,
    OnAttach = function(c)
        c:Spawn { [Health] = {} }
    end
}

M.GameplayFeature {
    Name = "Damage", Order = 10, After = { "Spawn" },
    Access = { Write = { Health } },
    OnTick = function(c)
        for entity, hp in c:Query(Health) do
            hp.current = math.max(0, hp.current - c.Input)
            hp.dead = hp.current == 0
            c:Output { hp = hp.current, dead = hp.dead }
        end
    end
}
```

在世界初始化前先注册原生字段和能力，再加载一个入口脚本，由它用 `require` 组合其他文件。也可通过 `FGameplayScriptOptions::SourceLoader` 提供模块源码。入口和模块有权执行项目逻辑，应使用项目控制的源码。加载期间禁止在加载器内重入同一实例。普通脚本无法获得底层 ECS，权限是项目内的业务约束。限额不提供对不受信任代码的完整进程隔离。

## P0 与 P1 · 字段契约与动态组件

`M.Component` 返回可在查询和权限声明中复用的逻辑名。`M.Tag("Selected")` 注册零字节的筛选标签。结构与数组按字段路径展开，排序后按类型大小和对齐排布，不依赖 Lua 哈希遍历顺序。修改布局时递增版本。兼容迁移由项目明确执行，不能把旧行按新布局解释。

| 声明 | 数据规则 |
|---|---|
| `M.Bool`、`M.Int32`、`M.UInt32`、`M.Int64` | 布尔或对应范围的整数。短写 `"int"` 是有符号 64 位 |
| `M.Float`、`M.Double` | 有限实数。短写 `"number"` 是 double |
| `M.Float2/3/4`、`M.Quaternion` | 固定长度 float 数组，四元数按 xyzw 排列。逐行读取的向量只读，整字段赋值 |
| `M.UInt64`、`M.AssetGuid`、`M.EntityGuid` | 分别用 16、32、32 位十六进制字符串传输，避免经过浮点数 |
| `M.Entity()` | 零表示空，其他值是当前世界的索引和代次。持久引用用 GUID |
| `M.Enum({1,2},1)` | 仅接受集合内的 Int32，原生和脚本经同一描述写入时均检查 |
| `M.Struct{points=M.Int(0)}`、`M.FixedArray(M.Float(0),4)` | 使用 `s["record.points"]`、`s["weights.1"]` 等路径，索引从 1 起 |

ECS 仍有每行、Chunk 容量和原型最多 32 类组件的上限。表、协程、闭包、脚本对象和可变长集合不能直接存进组件。C++ 在装配后可缓存 `Scripts.FindComponent("Game.Health")` 和字段下标，通过 `Descriptor().TypeId` 访问同一列。先在驱动线程同步所用列，读用 `GetComponentConstRaw`，写用 `GetComponentRaw`。结构变更后重新取地址。零字节标签使用 `HasComponentRaw`。

原生字段可以通过[通用字段辅助函数](../Plugins/Gameplay/Features/ScriptFeature/Public/ScriptFeature/GameplayFields.h)声明，或用 `TGameplayField<T>` 定制校验。下面的请求字段可写，发布结果只读。默认禁止脚本创建原生行，允许构造时须显式传入第三个参数 `true`。

```cpp
#include <ScriptFeature/GameplayFields.h>
#include <ScriptFeature/GameplayScripts.h>

struct FMove { float Speed = 0; float Applied = 0; };
using namespace Maho;
bool Expose(FGameplayScripts& Scripts)
{
    return Scripts.Bind(FGameplaySchema::Native<FMove>("Move", {
        GameplayFields::Input<FMove>("speed", &FMove::Speed, 0, 25),
        GameplayFields::Published<FMove>("applied", &FMove::Applied)
    }, true));
}
```

## P2 · 生命周期与权限

- 在原生 Feature 装配后调用 `Install`。框架按 `Order` 稳定排序。同名依赖必须唯一，`Before` 和 `After` 验证既定顺序，顺序错误、缺失或循环均拒绝。每项脚本行为都是独立的 `IGameplayFeature`，注册阶段另有一个仅负责组件登记和 VM 归还的 `GameplaySchemas`。
- 支持 `OnAttach`、`OnBeginFrame`、`OnFixedTick`、`OnTick`、`OnOriginShift`、`OnDetach`。声明固定步回调即启用框架的固定时钟。零步帧可在 BeginFrame 保存输入，补步用 `FixedStep`、`SubStepIndex` 和 `StepDeltaTime`。宿主的 FrameNumber 只是标签。原点偏移通过 `OriginShift` 数组提供。
- `Read`、`Write`、`Commands` 和 `Structural` 分开声明，Write 包含读。结构权限允许销毁本次查询到的实体，创建和增删还须具备对应组件的写权。原生行须显式允许构造，Remove 限动态组件。实体目标和声明过的实体参数要经过当前回调观察、世界存活和代次校验。
- `ctx:Query(A,B)` 返回活动分区中同时具备两种组件的实体。字段写入先暂存，同一回调再查询可读到已暂存的值。通过 `ctx:Inspect` 查询的是原生世界上一次发布的事实。调用前按组件令牌同步前置任务，结构变更与未声明访问列的原生能力做全量同步。
- `ctx:Spawn(set)`、`ctx:Destroy(e)`、`ctx:Add(e,name,data)`、`ctx:Remove(e,name)` 与 `ctx:Command(name,e,params)` 按发出顺序暂存，参数按值快照。创建在回调后生效，下一 Feature 才可查询新实体。回调内的字段补丁先整体校验，再发布，然后依次提交结构变化和命令。外部命令失败可能留下已发布的前缀，框架停止推进，绝不自动重发。错误见 `Scripts.Error()` 和 `Game.GetFailedFeatureName()`。
- 输入在 `SetInput` 时复制，持续到下一次替换。每次成功的 `ctx:Output(value)` 以最后一次为准，未发布时保留上一份。发布时宿主复制嵌套数据。不要跨回调使用上下文和行代理。
- 每个世界只装配一次。让 Scripts 比 Game 先构造、后销毁，在引擎停止服务前销毁世界。失败实例用新世界重建。已挂载的脚本在退出和回滚时仍有一次清理机会。若宿主成员活得比引擎运行期更久，启动失败也要先 `Game.Shutdown()` 再 `Scripts.Close()`。

## P3 · 按需绑定原生领域

`Maho::GameplayScriptBindings` 的 `BindGameplayComponents` 注册以下组件视图和基于组件的操作，不自动挂载任何领域 Feature。依赖实时后端的能力由宿主额外注册并保持实际 Feature 存活。命令交付只代表请求已提交，最终结果依各领域发布为准。

| 领域 | 主要入口 |
|---|---|
| Scene | LocalTransform 与 WorldTransform 的 2D、2_5D、3D 版本，Hierarchy，Scene.SetLocalPosition。BindGameplayScene 开放 Scene.SetParent |
| Physics | RigidBody、RigidBodyInput、Collider，Physics.SetLinearVelocity 与 GetLinearVelocity。BindGameplayPhysics 开放 Physics.Raycast |
| Navigation | NavAgent 的目标、请求、状态、代价与路点数量，Navigation.SetGoal |
| AI | AIAgent 的事实、请求、决策状态与修订 |
| Animation | Animation 的片段、混合时长、播放速度、循环、暂停与发布时刻 |
| Audio | AudioSource 的播放请求、音量、音调、声像与循环 |
| Render | RenderSort、Sprite、StaticMesh。BindGameplayRender 开放静态网格材质槽覆盖 |
| Script | 原有实体脚本的初值、修订、启用与结果 |
| UI | UIView。另选 `Maho::GameplayScriptUI` 接入 [UI.Show、Hide、Remove、Drain 和 Events](../Plugins/Gameplay/Features/ScriptFeature/Public/ScriptFeature/GameplayUI.h) |

这些是显式选择的领域入口。材质操作限静态网格，UI 的 Image 需要另行定义受管纹理引用。业务扩展通过 `FGameplayCapability` 提供纯查询或有序命令，注明实体参数、回放资格和同步范围，避免把底层资源和写权交给脚本。

## P4 · 批处理、增量、存档

```lua
for chunk in ctx:QueryChunks("Health","Poison") do
    local hp = chunk:Edit("Health","current")
    local damage = chunk:Read("Poison").damage
    for i=1,chunk.Count do hp[i] = math.max(0,hp[i]-damage[i]) end
end
```

- 稀疏更新用 `chunk:Write(name).field[i]`。整列重算用 `chunk:Edit(name,field)`，交给 Lua 一个定长副本，在发布时核对数量和类型，所有行都会标记写入。同一组件同一回调只用一组整列查询，不混合稀疏补丁或再次查询。整列操作适合全量计算，稀疏操作可保留显式同值请求。
- `QueryChanged` 和 `ChangedChunks` 以 Feature、阶段和有序组件列表为观察单位。任一列改变即纳入整个 Chunk，分区可见性或生命周期变化后保守重新查询。游标只在发布成功后提交。删除的行不会重新出现，需要精确删除通知时仍由原生端读取 ECS 生命周期记录。
- 每次调用默认上限为 800 万条 Lua 指令、25 万个查询行、100 万个字段、10 万个结构操作和命令。超限让本次执行失败，已发布的早期阶段保留。上限用于发现意外负载，项目可按工作量拆分。统计见 `Scripts.Stats()`。
- [回放适配器](../Plugins/Gameplay/Features/ScriptFeature/Public/ScriptFeature/GameplayScriptReplay.h) 复用 `TGameplayReplay` 和已有 Reflect、Archive。存档保存版本、种子、有序输入、时钟与项目观测值。恢复在独立 VM 和世界中重建并逐步核对，失败保留当前世界。每个行为须显式声明 `Replay=true`，外部副作用和未记录随机输入不能参与。变更规则或资产时更新场景版本。恢复成本随录制长度增长。见[二进制存档测试](../Tests/Integration/GameplayScriptReplayTests.cpp)。

## P5 · 无窗口脚本验收

在 Maho 根目录运行 [Gameplay.Scripts](../Tests/Integration/GameplayScriptTests.cmake)。桌面构建须同时开启 `BUILD_TESTING` 和 `MAHO_TEST_EXTERNAL_PROVIDERS`，关闭后者会跳过该测试的注册。[测试宿主](../Tests/Integration/GameplayScriptTests.cpp) 直接执行契约用例，覆盖字段、原生绑定、UI、回放和 Lua 生命周期。修改内嵌脚本后需重新构建测试目标。

```powershell
cmake --preset windows-development -DBUILD_TESTING=ON -DMAHO_TEST_EXTERNAL_PROVIDERS=ON
cmake --build --preset windows-development --target MahoGameplayScriptTests
ctest --preset windows-development -R '^Gameplay\.Scripts$' --no-tests=error -V
```

静态链接使用 `windows-shipping`。脚本契约测试针对一万个动态组件测量逐行、稀疏列、整列和未变化路径，并用十万行复验整列写回。每种方法都核对查询行数和求和结果。预热一次，随后统计九次同步 Tick，时间包含查询、VM 调用、校验和发布，不含图形和场景装载。

## 历史验收记录

以下数据来自以 `gameengine` 的 `f640441` 为基线的 Lua 玩法 P0 至 P5 验收。当时使用的 LuaGame 桌面样例及其两项测试已移除。当前 `Gameplay.Scripts` 不包含旧样例的窗口验收。

Windows x64 的 Development 动态链接与 Shipping 静态链接各通过 144/144。每套配置再执行五轮 `Gameplay.Scripts`、`Gameplay.LuaGame`、`Gameplay.LuaGame.Window`。窗口测试通过 Input 服务注入操作，每轮呈现 24 帧，最终 242 个可见精灵合并为一次绘制。Development 独立源码副本对脚本契约测试和所需原生模块启用 MSVC AddressSanitizer，连续通过三轮。没有在其他平台实测。

以下是五轮各自取中位数后再取中位数的结果。每行只更新一个整数字段。稀疏接口也对全部行写入，便于对比同一工作量。未变化路径只验证跳过成本。

| 查询与工作量 | Development | Shipping |
|---|---:|---:|
| 逐行代理，1 万行 | 34.340 ms | 29.962 ms |
| 稀疏列写入，1 万行 | 15.874 ms | 14.175 ms |
| 整列写入，1 万行 | 2.218 ms | 2.187 ms |
| 数据未变，1 万行 | 0.0068 ms | 0.0065 ms |
| 整列写入，10 万行 | 22.333 ms | 22.493 ms |

十万行每帧全部重算已经超过 60 Hz 的约 16.67 ms 总预算。应根据真实变化范围使用增量查询或分批更新。每步确实要处理十万行时，可以保留字段描述，把高频计算迁入 C++ Feature。上述结果不能直接推算游戏帧率。
