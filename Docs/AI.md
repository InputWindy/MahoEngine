# AI 默认后端

应用通过 `maho_link_plugins(Host AI)` 选用默认实现，消费者只链接 `Maho::AI`。在服务借用期间创建世界，向世界注册不可变状态表，再为各实体建立实例。玩法在模拟前写入事实位，模拟后按动作 ID 和版本号消费决策。2D、2.5D 和 3D 共用同一份逻辑。需要由空间目标产生事实时，可挂载[感知 Feature](AIPerception.md)。AI 插件没有对空间、导航和动画模块的硬依赖。

需要 ECS 驱动时，链接 `Maho::AIFeature`，清单选用 `ECS AI`。用 `Game.AddFeature<FAIFeature>()` 挂载，初始化后按资产标识调用 `RegisterProgram`，并为实体添加 [FAIAgentComponent](../Plugins/Gameplay/Features/AIFeature/Public/Components/AIComponent/AIComponent.h)。项目写入事实位，在 Tick 之后读取状态、动作和版本。示例见[决策与动画联合测试](../Tests/Integration/DecisionFeatureTests.cpp)。

## 判断决策是否已处理最新事实

需要判断新鲜度时，在驱动线程同步 ECS 访问后调用 `FAIFeature::GetDecision(Entity, Out)`。只需要最近已发布动作的消费者仍可直接读取组件。

| 观察 | 含义 |
|---|---|
| 查询失败 | 实体未绑定或失活、输入尚未同步，或本 Feature 更新失败。保留调用方旧输出，不可当作本次结果 |
| 查询成功且 `!Out.HasConsumedFacts()` | 后端已接收最新输入，尚未评估。可能仍是初始动作或上一次决策 |
| 查询成功且 `Out.HasConsumedFacts()` | 已根据最新事实评估，即使动作没有变化。条件要求最短驻留时间时，后续仍可再次评估 |

独立使用后端时，`IAIWorld::GetDecision` 返回相同的决策数据。先核对 `Agent` 的世界、槽位和代次，再比较同一实例的修订。Feature 管理的实例只读，禁止通过返回的句柄自行修改、推进或销毁。重启、替换程序和跨 Tick 的分区失活再激活会重建实例，旧修订不可跨生命周期使用。

- `FactsRevision` 从 1 开始，每次后端接受不同事实后递增。组件提交的值为 `EffectiveFacts()`，即项目的 `Facts` 与可选的 `PerceptionFacts` 按位或。相同事实不重排。同一次组件同步前的多次编辑只提交最终值。
- `ConsumedFactsRevision` 从 0 开始，每次实际出队时确认最新事实。首次评估后，`EvaluatedAt` 记录最近一次求值时 AI 世界的累计秒数。重评定时条件时可能只更新时间。
- `Revision` 从 1 开始，只在状态转换时递增。查询消费进度不会改写 ECS 或触发求值。

## 变化传播与成本

`IAIWorld::Tick` 按实际评估顺序返回本次发生状态转换的智能体句柄。每个句柄最多出现一次，视图仅可借用到下一次世界修改或销毁。计时重评可能在没有组件写入时产生转换。仅消费事实、状态未变时不会发出状态变化，是否已消费仍通过 `GetDecision` 查询。

后端保存的变化数组随历史峰值扩展，元素数上限为最大实例数与非零单次决策数限制中的较小者。创建实例时准备空间，求值时不分配。Feature 为每个托管实例维护按槽反查实体和完整句柄的记录，将变化与 ECS 候选行合并。只有命中的实体会回读，结果相同则不写。独立实例照常推进且不产生 ECS 行。

`FAIFeature::GetLastSyncStats()` 给出最近一次成功更新中检查的退役候选、变更块内输入行、后端评估次数、回读和实际写回行数。未挂载或本次失败返回零值。分区可见性变化及删除记录溢出仍可触发全体绑定检查。指标不含 ECS 查询匹配的块头和分配器成本。

[决策与动画压力用例](../Tests/Integration/DecisionFeatureTests.cpp) 在两个世界施加相同编辑，其中一侧每轮标记全部组件输入可写，以强制完整核对。检查 16,384 个对象连续 128 轮的公开输出，记录两侧 Tick 时间和稀疏检查峰值。计时排除输入准备与结果比较，直接使用后端的智能体也参与定时评估。

## 取舍与依据

[Maho2 的 AI 接口](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/AI/Public/AI/IAI.h)集中管理状态树、行为树、感知、查询和任务回调。本次保留共享决策描述和每实例状态，改用世界持有的不可变表和纯数据输出，避免可卸载插件互存业务回调。这个后端覆盖有优先级的有限状态机、共享条件和延时转换。完整层级状态树、通用行为树编辑执行器、感知和环境查询仍由使用方按需求选择。

状态、条件与转换分开的做法参考 [Epic 的 StateTree 说明](https://dev.epicgames.com/documentation/en-us/unreal-engine/overview-of-state-tree-in-unreal-engine)。事实变化触发重新评估的依据见 [Epic 的事件驱动行为树](https://dev.epicgames.com/documentation/unreal-engine/behavior-tree-in-unreal-engine-overview?application_version=5.9)。本实现只使用标准 C++ 和 Maho。仅有待决的延时条件、事实变化和刚进入的新状态需要再次评估。

## 行为契约

- 同一世界由一个驱动方串行使用，不同世界可并行推进。程序注册会复制状态和转换。世界名也会复制。服务凭证必须覆盖全部访问，销毁前先停止驱动。不跨服务重载保留句柄。
- 同一世界内所有存活的智能体共享槽位索引空间，含独立创建及 Feature 托管的实例。活跃索引唯一。复用时必须换代，32 位代次用尽就永久退役该槽位。世界与程序标识耗尽后拒绝对应创建。默认与替代实现遵守相同约束。
- 事实是项目约定的 64 位集合。规则按声明顺序检查全部必需位、任一禁用位和进入状态后的最短时间。首条满足的规则生效。目标为当前状态时保持动作和计时。每次 Tick 最多转换一次，避免零延时环路阻塞。
- 逻辑时间取自 `FSimulationClock::DeltaTime`。负值、非有限值及加法溢出会标记无效时钟并保留待办。更新同一智能体的事实会合并。待评估队列保存索引，删除和复用不留旧任务。程序仍被使用时无法销毁。
- 驱动按先进先出推进，先处理至少一个智能体，再检查软时间预算。复现或锁步场景设 `ThinkBudgetMs = 0`，通过 `MaxDecisionsPerTick` 选择确定的数量上限。两者都为零表示本轮处理所有已排队实例。可通过 `GetLastTickStats()` 查看预算、处理数和积压。
- 停止后拒绝建世界、注册、建实例和写入。已有借用可查询与清理。默认实现使用连续槽位和哈希表。测试使用构建时替代目标 `SegmentedAI`，改用分段存储和有序表，两者共用状态转换实现和同一消费者。

[公共接口](../Plugins/Gameplay/Features/AIFeature/Public/Backend/AI/IAI.h)与[契约测试](../Tests/Integration/AITests.cpp)包括完整调用顺序。性能样本覆盖 8192 个同时发生状态变化的实例，每轮统计 128 次 Tick，仅计时决策，另验证空闲时的评估数为零。吞吐量随转移表长度和硬件变化。
