# AI 默认后端

应用通过 `maho_link_plugins(Host AI)` 选用默认实现，消费者只链接 `Maho::AI`。在服务借用期间创建世界，向世界注册不可变状态表，再为各实体建立实例。玩法在模拟前写入事实位，模拟后按动作 ID 和版本号消费决策。2D、2.5D 和 3D 共用同一份逻辑。距离、遮挡、移动和动画分别由项目选用的空间、导航和动画模块提供。AI 插件没有对这些模块的硬依赖。

需要 ECS 驱动时，链接 `Maho::AIFeature`，清单选用 `ECS AI`。用 `Game.AddFeature<FAIFeature>()` 挂载，初始化后按资产标识调用 `RegisterProgram`，并为实体添加 [FAIAgentComponent](../Plugins/Gameplay/Features/AIFeature/Public/Components/AIComponent/AIComponent.h)。项目写入事实位，在 Tick 之后读取状态、动作和版本。示例见[决策与动画联合测试](../Tests/Integration/DecisionFeatureTests.cpp)。

## 取舍与依据

[Maho2 的 AI 接口](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/AI/Public/AI/IAI.h)集中管理状态树、行为树、感知、查询和任务回调。本次保留共享决策描述和每实例状态，改用世界持有的不可变表和纯数据输出，避免可卸载插件互存业务回调。这个后端覆盖有优先级的有限状态机、共享条件和延时转换。完整层级状态树、通用行为树编辑执行器、感知和环境查询仍由使用方按需求选择。

状态、条件与转换分开的做法参考 [Epic 的 StateTree 说明](https://dev.epicgames.com/documentation/en-us/unreal-engine/overview-of-state-tree-in-unreal-engine)。事实变化触发重新评估的依据见 [Epic 的事件驱动行为树](https://dev.epicgames.com/documentation/unreal-engine/behavior-tree-in-unreal-engine-overview?application_version=5.9)。本实现只使用标准 C++ 和 Maho。仅有待决的延时条件、事实变化和刚进入的新状态需要再次评估。

## 行为契约

- 同一世界由一个驱动方串行使用，不同世界可并行推进。程序注册会复制状态和转换。世界名也会复制。服务凭证必须覆盖全部访问，销毁前先停止驱动。不跨服务重载保留句柄。
- 事实是项目约定的 64 位集合。规则按声明顺序检查全部必需位、任一禁用位和进入状态后的最短时间。首条满足的规则生效。目标为当前状态时保持动作和计时。每次 Tick 最多转换一次，避免零延时环路阻塞。
- 逻辑时间取自 `FSimulationClock::DeltaTime`。负值、非有限值及加法溢出会标记无效时钟并保留待办。更新同一智能体的事实会合并。待评估队列保存索引，删除和复用不留旧任务。程序仍被使用时无法销毁。
- 驱动按先进先出推进，先处理至少一个智能体，再检查软时间预算。复现或锁步场景设 `ThinkBudgetMs = 0`，通过 `MaxDecisionsPerTick` 选择确定的数量上限。两者都为零表示本轮处理所有已排队实例。可通过 `GetLastTickStats()` 查看预算、处理数和积压。
- 停止后拒绝建世界、注册、建实例和写入。已有借用可查询与清理。默认实现使用连续槽位和哈希表。测试使用构建时替代目标 `SegmentedAI`，改用分段存储和有序表，两者共用状态转换实现和同一消费者。

[公共接口](../Plugins/Gameplay/Features/AIFeature/Public/Backend/AI/IAI.h)与[契约测试](../Tests/Integration/AITests.cpp)包括完整调用顺序。性能样本覆盖 8192 个同时发生状态变化的实例，每轮统计 128 次 Tick，仅计时决策，另验证空闲时的评估数为零。吞吐量随转移表长度和硬件变化。
