# Gameplay

每个领域在 [Features](Features/) 下维护自己的组件、行为和可替换后端。三者按[项目规范](../../AGENTS.md)独立选用。ECS 和 GameplayFramework 不依赖任何具体领域。

| 需要的能力 | 编译目标 | 宿主选择的逻辑模块 |
|---|---|---|
| 只保存实体句柄、持久标识 | [Maho::EntityTypes](ECS/Public/Types/ECS/Entity.h) | 无 |
| 只使用预设组件 | `Maho::<领域>Component` | 无 |
| 工具独立创建 Registry | [Maho::ECS](ECS/Public/ECS/IECS.h) | `ECS` |
| 运行一个空世界 | [Maho::GameplayFramework](GameplayFramework/Public/GameplayFramework/GameplayFramework.h) | `ECS` |
| [C++ 与 Lua 共享复制协议](../../Docs/ReplicationSchema.md) | `Maho::ReplicationSchema` 负责编解码，`Maho::ReplicationFeature` 接入世界 | 独立编解码无需模块，世界使用 `ECS Replication` |
| [候选集、对象引用、服务端事件和预测](../../Docs/ReplicationExtensions.md) | `Maho::ReplicationFeature`，空间查询可加 `Maho::ReplicationSpatial` | `ECS Replication`，可选 `SpatialAccel` |
| [世界复制与输入裁决](Features/ReplicationFeature/README.md) | `Maho::ReplicationFeature`，接入传输时用 `Maho::ReplicationNetwork` | `ECS`、`Replication`，可选 `Network` 或 `GameTransport` |
| 使用场景变换和层级 | [Maho::SceneFeature](Features/SceneFeature/Public/SceneFeature/SceneFeature.h) | `ECS` |
| 只读渲染快照 | [Maho::RenderSceneTypes](Features/RenderFeature/Public/DrawTypes/RenderScene/RenderSceneTypes.h) | 无 |
| 工具独立维护渲染场景 | [Maho::RenderScene](Features/RenderFeature/Public/Backend/RenderScene/IRenderScene.h) | `RenderScene` |
| 从实体提取渲染代理 | [Maho::RenderFeature](Features/RenderFeature/README.md) | `ECS RenderScene` |
| 工具独立运行一个物理世界 | [Maho::Physics](Features/PhysicsFeature/Public/Backend/Physics/IPhysics.h) | `Physics` |
| 用实体组件驱动物理 | [Maho::PhysicsFeature](Features/PhysicsFeature/README.md) | `ECS Physics` |
| 工具独立混音 | [Maho::Audio](Features/AudioFeature/Public/Backend/Audio/IAudio.h) | `Audio` |
| 工具独立执行脚本 | [Maho::Script](Features/ScriptFeature/Public/Backend/Script/IScript.h) | `Script` |
| Lua 定义 ECS 组件和 GameplayFeature | [Maho::ScriptFeature](../../Docs/GameplayLua.md) | `ECS Script`，默认后端另选 `Log VFS Reflect` |
| 暴露领域组件和命令 | [Maho::GameplayScriptBindings](Features/ScriptFeature/Public/ScriptFeature/GameplayBindings.h) | 按实际挂载的领域选择 |
| Lua 声明 UI 和读取交互 | [Maho::GameplayScriptUI](Features/ScriptFeature/Public/ScriptFeature/GameplayUI.h) | 另选 `UI` |
| 只读写 UI 绘制快照 | [Maho::UIDrawTypes](Features/UIFeature/Public/DrawTypes/UIDrawTypes/UIDrawTypes.h) | 无 |
| 工具独立更新声明式 UI | [Maho::UI](Features/UIFeature/Public/Context/UI/UI.h) | `UI` |
| 世界按实体控制视图 | [Maho::UIFeature](Features/UIFeature/Public/UIFeature/UIFeature.h) | `ECS UI` |

## 依赖方向

- [ECS](ECS/) 是独立、可替换的存储插件。它提供实体、组件列、分区组、查询、变更版本和任务访问声明。ECS 不引用 GameplayFramework、预设组件或领域后端。
- [GameplayFramework](GameplayFramework/) 提供编译期模板。每个世界通过自己的服务表借用 [IECSRegistryFactory](ECS/Public/ECS/IECSRegistryFactory.h)，创建独立 Registry。驱动线程退出世界时先结束在途任务、解绑 Feature、关闭延迟子模块，再归还 Registry 和工厂借用。独立工具只需要工厂和 Registry，见[独立 ECS 宿主](../../Tests/Integration/ECSStandalone.cpp)。
- [各领域的组件](Features/SceneFeature/Public/Components/SceneComponent/)保存可平凡复制的数据。需要表示父子关系时使用 [FEntity](ECS/Public/Types/ECS/Entity.h)。保存跨加载引用时使用 [FEntityGuid](ECS/Public/Types/ECS/EntityGuid.h)。资产使用 [FAssetGuid](../Asset/Public/Types/Asset/AssetTypes.h)。组件不引用 Registry 或 Feature，不拥有后端对象。
- 每个 Feature 在 `Public/` 声明行为接口，在 `Private/` 通过 `Context.Registry` 读写组件、通过 `Context.Services` 借用后端。世界时钟由[框架](GameplayFramework/Public/Types/GameplayFramework/SimulationClock.h)管理，原点状态属于[场景组件](Features/SceneFeature/Public/Components/SceneComponent/WorldOrigin.h)。场景 Feature 按需组合重基、[空间索引](Features/SceneFeature/Public/Backend/SpatialAccel/ISpatialAccel.h)、[分区流送](Features/SceneFeature/Public/Backend/WorldPartition/IWorldPartition.h)和[编辑租约](Features/SceneFeature/Public/Backend/SpatialLease/ISpatialLease.h)。三个后端可以分别选用和替换。
- 后端协议由所属 Feature 在 `Public/Backend/` 下独立公开。共用值类型放在 `Public/Types/` 下。默认实现放在 `Private/<实现名>/` 下，第三方源码与许可放在 `Private/ThirdParty/` 下。只用后端的工具无需链接 Feature 或挂载组件。UI 的[后端接口](Features/UIFeature/Public/Backend/UI/IUIBackend.h)、[ImGui 适配](Features/UIFeature/Private/ImGui/)和[第三方源码](Features/UIFeature/Private/ThirdParty/imgui/)也遵循此规则。
- 宿主通过 `maho_link_plugins` 为每个逻辑模块选择实现。例如，工具链接 `Maho::Physics` 并声明 `maho_link_plugins(MyTool Physics)` 即可独立运行物理世界。改用 `maho_link_plugins(MyTool Physics OVERRIDES Physics=MyPhysics)` 即可替换默认实现，公共接口和逻辑名保持不变。替换 ECS 时使用 `OVERRIDES ECS=MyStorage`。只有宿主选用某个默认后端时，构建才会配置该实现及其私有依赖。

## 单独使用组件

同一份 `CMakeLists.txt` 管理的公开头文件放在 `Public/` 下，源文件和内部头文件放在 `Private/` 下。各纯头文件目标只公开所需子目录及其值类型依赖。

例如 [ScriptComponent.h](Features/ScriptFeature/Public/Components/ScriptComponent/ScriptComponent.h) 和 [ScriptFeature.h](Features/ScriptFeature/Public/ScriptFeature/ScriptFeature.h) 都由 [ScriptFeature](Features/ScriptFeature/CMakeLists.txt) 管理。`Maho::ScriptComponent` 只公开 `Public/Components/` 和必要的值类型依赖，因此工具可以直接包含 `<ScriptComponent/ScriptComponent.h>`，无需引入脚本运行时。

[SceneFeature 的构建文件](Features/SceneFeature/CMakeLists.txt)分别声明 `Maho::SceneComponent` 和 `Maho::SceneFeature`。只读取变换的工具可以单独链接前者，直接使用 `#include <SceneComponent/SceneComponents.h>`。组件的包含路径和目标名保持不变。

```cmake
target_link_libraries(MyTool PRIVATE Maho::SceneComponent Maho::PhysicsComponent)
```

这两个目标只提供数据和必需的值类型。工具不需要启动 ECS、场景或物理服务。渲染场景、物理、导航和音频在实现中私有使用场景组件。调用方自己读写变换时，也要显式链接 `Maho::SceneComponent`。

## 挂载 Feature

下面是只需要空间索引的三维宿主。独立使用物理、流送、编辑租约和渲染的配置互不影响。

```cmake
target_link_libraries(MyApp PRIVATE Maho::SceneFeature)
maho_link_plugins(MyApp ECS SpatialAccel)
```

```cpp
#include <GameplayFramework/GameplayFramework.h>
#include <SceneFeature/SceneFeature.h>

bool RunWorld()
{
    using namespace Maho;
    constexpr auto Dim = ESpaceDimType::Space3D;
    TGameplayFramework<Dim> Game;
    auto* Scene = Game.AddFeature<TSceneFeature<Dim>>(FSceneFeatureDesc{.bSpatialIndex = true});
    if (!Scene || !Game.Initialize({"Demo"})) { return false; }

    const auto Root = Scene->SpawnNode(FEntityGuid::FromName("Root"), FTransform3D{});
    if (!Root.IsValid()) { return false; }
    return Game.Tick({}) == EGameplayTickResult::Success;
}
```

`Game` 析构会执行清理。显式 `Shutdown()` 也可重复调用。若需要大型世界，按需启用 `bWorldPartition`、`bEditingLeases` 和 `OriginPolicy`，在清单加入对应的 `WorldPartition`、`SpatialLease`。流送源通过 `Scene->GetPartition()->SetStreamingSources(...)` 更新。组一旦分配给流送格即由该格独占。卸载或解绑时回收该组，需要长期保留的实体要先提升到全局组。完整例子见[大世界测试](../../Tests/Integration/GameplayWorldTests.cpp)。

## 九组预设

| 领域 | 主要组件 | 按世界挂载的行为 |
|---|---|---|
| [Scene](Features/SceneFeature/Public/Components/SceneComponent/SceneComponents.h) | 局部和世界变换、层级、包围盒、GUID | `TSceneFeature<Dim>` 处理父子关系、坐标和快照。可组合空间索引、流送和编辑租约 |
| [Render](Features/RenderFeature/README.md) | 精灵、静态与骨骼网格、实例化静态网格、动态网格、样条网格、地形、植被批次、HLOD、相机、灯光、贴花、排序 | `Gameplay::TRenderFeature<Dim>` 增量更新每个世界的 `IRenderScene`，交接只读快照 |
| [Physics](Features/PhysicsFeature/README.md) | `FRigidBodyComponent`、`FColliderComponent`、可选 `FRigidBodyInputComponent` | `FPhysicsFeature` 接收速度和传送指令，推进固定步并发布根实体位姿 |
| [Navigation](Features/NavigationFeature/README.md) | `FNavAgentComponent` | `FNavigationFeature` 查询路径并缓存结果，项目决定如何移动 |
| [AI](../../Docs/AI.md) | `FAIAgentComponent` | `FAIFeature` 注册程序、输入事实、发布状态与动作 |
| [Animation](../../Docs/Animation.md) | `FAnimationComponent` | `FAnimationFeature` 管理片段、播放和混合，按需复制姿态 |
| [Audio](Features/AudioFeature/README.md) | `FAudioSourceComponent`、`FAudioListenerComponent` | `FAudioFeature` 在宿主初始化的设备上管理当前世界的片段和声部。支持非空间播放及 2D 空间衰减 |
| [Script](Features/ScriptFeature/README.md) | `FScriptComponent` | `FScriptFeature` 按世界管理 VM 和实体脚本实例，默认 Lua 5.4.7 |
| [UI](../../Docs/UI.md) | `FUIViewComponent` | `FUIFeature` 在归属变化时汇总可见实体，每次更新驱动声明式视图和交互。项目选择快照交给渲染侧 |

## 执行和失败

1. `Initialize` 按 `GetOrder()` 稳定挂载，检查 `GetPrerequisites()` 的依赖和顺序。初始化失败时逆序解绑已成功挂载的实例，失败者自行清理部分状态。外部 Feature 必须活到解绑完成。运行中增减 Feature 要保持装配有效。关闭时按实际挂载逆序清理。
2. `Tick` 先回收延后等待的任务，再处理原点变更、帧开始、固定步和普通更新。固定步由项目 Traits 或 Feature 申请，默认步长为 1/60 秒，每轮最多 8 步，余量保留。失败后用 `GetTickProgress()`、`GetLastTickResult()` 和 `GetFailedFeatureName()` 诊断。失败会阻止继续推进，先关闭世界再重建。
3. 由驱动线程声明任务和写入权限。可失败的任务体用 `Context.CheckedTask` 包装。同步访问前检查 `Context.Synchronize<T...>()` 的返回值，结构变更前检查 `Context.SynchronizeAll()`。传入任务系统且选择 `bWaitTasksAtFrameEnd = false` 时，正常提交返回 `Pending`。调用 `FinishTick()` 获取最终结果，调用方要保证任务系统和捕获对象活到回收完成。
4. 只在生命周期内使用 Feature 提供的后端视图，不手动销毁或重复推进。分区失活或实体移除会触发绑定回收。显式请求比同一轮中间的删加历史更可靠，重复播放或重新创建使用各组件的请求号。
5. 冻结渲染输入时提取自有快照，渲染任务不保留 ECS 列、后端指针或借用外的视图。

## 状态重建

[状态演化与验证](../../Docs/GameplayEvolution.md)说明写权、时间、增量传播、交付和有界回放。项目可选用 `TGameplayReplay`。只用框架时无需引入 Reflect 和 Archive。

## 验证

[后端接口隔离](../../Tests/Integration/GameplayBackendContract.cpp)、[组件编译检查](../../Tests/Integration/GameplayComponentContracts.cpp)、[独立存储](../../Tests/Integration/GameplayStorageCases.h)、[空世界与实现替换](../../Tests/Integration/GameplayIsolationTests.cpp)、[裁剪世界](../../Tests/Integration/GameplayPruned2DTests.cpp)、[多后端](../../Tests/Integration/WorldBackendsTests.cpp)、[运动](../../Tests/Integration/MotionFeatureTests.cpp)、[决策与动画](../../Tests/Integration/DecisionFeatureTests.cpp)、[音频与脚本](../../Tests/Integration/MediaFeatureTests.cpp)和[场景压测](../../Tests/Integration/GameplayStress.cpp)覆盖不同组合。项目按需显式挂载 Feature。

`MahoGameplayComponentContracts` 先用九个独立目标逐一编译各领域的组件，再验证全部组件可以一起使用。单独编译时不允许看见其他领域组件。两种情况下都禁止引入 Core、Runtime、Registry、玩法框架、Feature 和后端服务头文件。

渲染场景的[独立后端测试](../../Tests/Integration/RenderSceneTests.cpp)和[世界测试](../../Tests/Integration/RenderFeatureTests.cpp)分别在两种实现上运行。[压力测试](../../Tests/Integration/RenderFeatureStress.cpp)区分空闲、单点更新、全量移动和分区替换。[图形测试](../../Tests/Integration/RenderSceneGraphicsTests.cpp)分别验证只用快照和从 Gameplay 交接快照的路径。

### 首批七组组件迁入 Feature 后的验收

Windows x64 的 Development 和 Shipping 各通过 110 项测试。另选 Gameplay、AI、物理、资产、Inspect、音频和脚本的 32 项测试，每个配置各重复 5 次，均通过。在独立的离线构建目录中，分别只构建七个单领域程序和一个混用程序，两个配置均能编译、链接并运行，未链接任何 Maho 库。其他平台本轮未执行。

以 `gameengine` 的 `f393141` 为迁移前基线。对同机 Shipping 的四个压测程序各预热一次，交替交换新旧版本的运行顺序，记录 20 对样本。表中为每个版本 20 次结果的中位数，单位为 µs/Tick。决策和动画每次取 64 次 Tick 的 P50，其他负载每次取均值。音频和脚本只测世界更新，不含设备回调和实际混音。

| 负载 | 活跃或单节点移动，迁移前 → 后 | 空闲，迁移前 → 后 |
|---|---:|---:|
| 2D 场景，8,192 个节点 | 14.033 → 13.653 | 3.796 → 3.892 |
| 3D 场景，8,192 个节点 | 12.518 → 12.443 | 4.562 → 4.320 |
| 物理步进和导航重算，1,024 个实体 | 592.15 → 594.55 | 2.8 → 2.9 |
| 决策和动画，4,096 个实体 | 290.25 → 287.80 | 7.3 → 7.3 |
| 音频和脚本，256 个实体 | 30.677 → 30.033 | 0.212 → 0.211 |

四个程序的 `.text` 代码段各自与基线逐字节一致。场景每次移动一个节点时，2D 和 3D 每次平均仍分别更新 113 和 81 个节点。本轮未观察到持续的运行时性能回退。

### 独立 ECS 与组件化验收（历史记录）

下列记录来自[同步前的源版本](https://github.com/InputWindy/MahoEngine/commit/494bd92f92eef52c37828f9c1419d0a8eb0bc24e)。Windows x64 的 Development 和 Shipping 各通过 114 项测试，其中包含项目模板专属用例。另选 30 项在每种配置下各重复 5 次，均通过。同时在独立源码副本使用 MSVC 19.38 的 Development AddressSanitizer，六项场景与隔离测试各运行两次，四项再各运行十次，共 52 次通过。未开启泄漏检测。其余平台本轮未执行。

- `Gameplay.ECSStandalone` 只装载 ECS。编译时禁止看见框架和场景组件。反向检查由 `MahoGameplayComponentContracts` 完成，八组组件在无 Registry、无框架、无场景 Feature 头文件的条件下一起编译。
- `Gameplay.Isolation` 和 `Gameplay.IsolationReplacement` 对默认 ECS 与重新构建的替代提供方运行同一套契约，覆盖空世界、访问权限、挂载失败回滚、迟挂载逆序清理以及连续 256 次延后等待。ECS 与音频的替换测试验证构建选择，采用同一套算法重新编译。脚本接口另有独立替代实现测试。
- `Gameplay.WorldE2E` 和 `Gameplay.StressBoundaries` 覆盖跨组迁移时的块压缩、跨分区层级、句柄失效、原点重基和流送失败。容量与布局用例验证无法放下一行的 16 KiB 数据块会被拒绝，已有实体和数据保持有效。
- `Integration.AssetPipeline` 验证流送跳过已有实体组与预先失活的组，慢速加载期间可以投递另一格，解绑只回收自己管理的分区。

### Shipping 场景测量

在 8,192 个独立节点中，每次只修改一个节点的局部位置。运行 `Gameplay.Stress`，优化前后各三轮，每轮 64 次，表中是单轮平均耗时的中位数。测量包括 `Advance`、世界 Tick 和空间索引计数，不包含渲染。

| 场景 | 原来每次更新的节点 | 现在每次更新的节点 | 原平均耗时中位数 | 新平均耗时中位数 |
|---|---:|---:|---:|---:|
| 2D | 8,192 | 113 | 757.794 µs | 16.061 µs |
| 3D | 8,192 | 81 | 681.286 µs | 12.622 µs |

变更追踪粒度为数据块。局部变换更新会覆盖同块节点和受影响的后代，跨块的子节点也会更新。层级变更、原点重基和密集修改仍可能触发整场景传播。结果是这台机器上的合成场景数据，不能外推到每帧全员移动的负载。

其他单次 Shipping 样本中，1,024 个物理和导航实体的编辑、步进及路径查询平均每 Tick 696.5 µs。4,096 个决策和动画实体的活动 Tick 中位数为 301.7 µs，空闲为 7.6 µs。256 个音频与脚本实体的活动 Tick 均值为 33.3 µs，分区失活后为 0.22 µs，不含设备回调和实际混音。
