# 从空间目标到 AI 事实

一个观察者可以把“有符合条件且可见的目标”交给现有状态表。项目决定哪些阵营与层可进入候选、是否遮挡以及命中时提供哪些事实。选择结果保留在观察者组件上，项目可继续用目标句柄驱动自己的玩法。

## 最小装配

| 需要 | 链接目标 | 插件清单 |
|---|---|---|
| 仅使用感知组件值 | `Maho::AIPerceptionComponent` | 无 |
| 从 ECS 中选择目标、发布事实 | `Maho::AIPerceptionFeature`，写入变换时另用 `Maho::SceneComponent` | `ECS` |
| 同轮提交给状态表 | 再链接 `Maho::AIFeature` | 再选 `AI`，支持构建时替换 |
| 使用 Scene 维护的空间索引 | 再链接 `Maho::SceneFeature` | 再选 `SpatialAccel`，配置 `bSpatialIndex = true` |

下面的片段假定宿主已有 3D 游戏世界类型，且 `Program` 对应项目提供的有效状态表 `States`。状态表可用 `Seen` 作必需位或禁用位。

```cpp
#include <AIFeature/AIFeature.h>
#include <AIFeature/AIPerceptionFeature.h>
#include <SceneComponent/SceneComponents.h>

constexpr std::uint64_t Seen = 1ull << 5;
auto* AI = Game.AddFeature<FAIFeature>();
auto* Perception = Game.AddFeature<FAIPerceptionFeature>();
if (!AI || !Perception || !Game.Initialize() || !AI->RegisterProgram(Program, States)) { return false; }
auto& R = Game.GetRegistry();
auto Eye = R.CreateEntity(FAIAgentComponent{Program},
    FAIPerceptionSensorComponent{.Range = 8, .CosHalfAngle = 0.5f,
        .FactionMask = 4, .LayerMask = 2, .TargetFacts = Seen},
    FWorldTransform3DComponent{});
FWorldTransform3DComponent Pose{};
Pose.Absolute.Position = {4, 0, 0};
auto Target = R.CreateEntity(FEntityGuidComponent{{1, 42}},
    FAIPerceptionTargetComponent{.FactionBits = 4, .LayerBits = 2}, Pose);
if (!Eye.IsValid() || !Target.IsValid() || Game.Tick({}) != EGameplayTickResult::Success) { return false; }
FAIDecision Decision{};
if (!AI->GetDecision(Eye, Decision)) { return false; }
// 只有 Decision.HasConsumedFacts() 为真时，动作才已经考虑本轮有效事实。
```

## 输入、输出与时间

- 感知在每次 Gameplay Tick 的 `OnTick` 阶段运行一次，默认顺序为感知 −41、AI −40、Scene 10。读取已发布的世界变换。直接写入的世界变换可在本轮生效。由 Scene 管理的局部变换要先经过 Scene 传播，空间代理也要先由 Scene 同步。新建场景节点在初次索引同步前不会出现在查询结果中。
- 观察者需要 `FAIAgentComponent`、`FAIPerceptionSensorComponent` 和当前维度的 `TWorldTransformComponent`。目标需要 `FAIPerceptionTargetComponent`、该维度的世界变换和有效、唯一、稳定的 `FEntityGuidComponent`。目标无需 AI 实例。只处理活动分区，跳过自身与无效句柄。
- 阵营和层各自都须与观察者对应掩码有交集。按绝对世界坐标比较中心距离，包含半径边界。2D 用 XY，2.5D 同时考虑高度和水平朝向，3D 使用旋转后的局部 +X。视角由半角余弦指定，−1 为全向，边界和同位置目标可见。非正或非有限半径、非法余弦、非有限位置均不产生目标。
- 从可见目标中取距离平方最小者，相等时取较小的稳定 GUID。结果为 `Target`、`TargetGuid`、`DistanceSquared`，无目标时均清零。候选提供方无须排序或去重。句柄只代表本次 ECS 实体。结构修改后再次使用前须核对存活和代次，持久化身份用 GUID。
- 项目始终独占 `FAIAgentComponent::Facts`。感知命中时把传感器的 `TargetFacts` 写入独立的 `PerceptionFacts`，不命中时写零。后端只接收二者按位或后的 `EffectiveFacts()`。两个来源设置相同位时，撤销其中一方保留另一方的值。更换目标但有效事实未变时，目标信息仍更新，决策无需重新排队。若关心目标身份，应直接读取传感器。
- 只在同步点观察 ECS 的最终状态。目标销毁、失活或失去必要组件后，下一次感知重新选择。观察者失活、移除传感器或丢失必要输入后清除其尚存的感知输出。拆卸 Feature 立即撤回其输出，AI 下一次同步后继续决策。复制、存盘与恢复时将感知输出视为派生值，重建时置零。
- `MaxDecisionsPerTick` 与 `ThinkBudgetMs` 继续约束后端求值。感知先发布本轮结果，排队中可能仍看到旧动作。用 [GetDecision 与 HasConsumedFacts](AI.md) 核对有效事实是否已消费。

## 大世界的候选与遮挡

默认从 ECS 收集活动目标一次，再逐个观察者筛选，适合小规模世界。没有自定义来源且相关组件、分区和生命周期均未变化时可跳过重算。大规模场景宜在挂载后用 `SetSources` 接入已有索引，或从项目按观察者冻结的候选表复制句柄。

```cpp
FAIPerceptionSources Sources;
Sources.Query = [Scene](FEntity, const FVec3& Center, float Radius, std::vector<std::uint64_t>& Out)
{
    const auto* Index = Scene->GetSpatialIndex();
    if (!Index) { return false; }
    Index->QuerySphere(Center, Radius, Out);
    return true;
};
if (!Perception->SetSources(std::move(Sources))) { return false; }
```

`Query` 收到相对本帧原点的观察者位置和世界单位半径，填入 `FEntity::Pack()` 值。返回成功且为空表示此处无候选，返回失败会使本帧失败。候选集须覆盖所有需要参与判断的目标，感知会复核实体代次、分区、世界变换及掩码。项目使用自有索引时须保证坐标、精度和发布时点一致。原点已移动而 Scene 相对变换尚未更新时，用绝对位置减当前原点取得查询中心。

可单独提供 `Visible(Observer, Candidate)` 查询遮挡。未提供时认为可见。只在候选有机会胜出时检查，调用次数与顺序不固定。两类回调均在驱动线程同步调用，只读同一份已发布数据。不得重入、修改 ECS 或保留输出数组。需要跨任务读取的其他列应先由项目完成同步并冻结。查询失败或回调抛异常时，本轮不会部分发布感知结果。后续 Feature 失败不回滚已完成的发布。

在两次 Tick 之间替换来源，传 `{}` 恢复默认。回调捕获随替换或拆卸释放，引用的对象及服务凭证须覆盖使用期。卸载来源前先解除回调。自定义来源每轮重新查询，且不声明支持确定性回放。默认 ECS 路径支持回放，决策复现还需将时间预算设为零。

## 成本与验证

默认路径在需要重算时最多比较观察者数乘目标数次。配置空间来源后，感知只遍历观察者及查询返回的候选。工作数组复用容量，保留每个传感器的当轮结果、上轮命中者和单次查询的候选。默认路径另保留目标快照。项目可用 `GetLastStats()` 观察本轮传感器数、候选数、可见性调用数、命中数和实际事实写入数。

[集成测试](../Tests/Integration/AIPerceptionTests.cpp) 用仅装载 ECS 的宿主检查感知发布、查询失败和捕获释放，再对默认与替代 AI 运行同一消费者。3D 样本用 4096 名观察者和 4096 个真实空间目标，分别测量 64 轮稳定输入与全量遮挡变化。计时包含空间查询、感知、决策、组件同步和 Scene 在内的完整 Gameplay Tick，排除输入准备、结果核对和状态转换后的额外复核轮。
