# ComputeWorld

这个无窗口示例让两个房间共用一份升降门计算图。压力板事件决定门的运动方向，机器人查询通行间隙，两台相机把同一个门底位置换算成像素坐标。第二个房间只做玩法查询，计算图会跳过相机和展示节点。

## 运行

将 CMake 变量 `MAHO_APPLICATION_DIR` 指向本目录的绝对路径，将 `BUILD_TESTING`、`MAHO_BUILD_SAMPLES` 和 `MAHO_BUILD_ASSET_COMPILER` 设为 `OFF`，构建和运行 `ComputeWorldSample`。程序只加载 ECS 插件，无需图形设备、资产文件或离线编译工具。启用测试的桌面构建可运行 `ctest -R "^Compute[.]World$" --output-on-failure`。

## 接入自己的玩法

1. 在 [Main.cpp](Main.cpp) 的 `FMechanism` 中声明前态、按步提供的命令和 `Evolve` 输出。将每个世界的初始样本和事件源传给 [TGameplayTimeline](GameplayTimeline.h)。同一步重试应读到相同的命令。
2. 由宿主推进 `TaskSystem` 和 Gameplay。每次 `OnFixedTick` 先按尝试票据和 `CompletedFixedSteps` 确认前一步，再调度当前步的候选并保存新票据。失败时取消对应票据。相同步号重试不会接受旧票据。只有 `WithCompletedTick` 成功才将样本交给外部消费者。
3. 展示和玩法查询使用另一份 `FInstance`，绑定已发布的只读样本。重复查询不会消耗事件。即使下一个固定步已经开始，先前持有的样本仍然有效。

六帧结束时，两世界累计固定步均为 0、1、4、5、5、8。第三帧中，第一步成功，后续 Feature 在第二步拒绝候选。Gameplay 会锁定失败状态。示例先保留已成功的前缀和 `PendingFixedTime`，再重新初始化世界、挂回 Feature，并补齐剩余时间。恢复期间外部读者仍持有上一帧的样本。

此例的全部持久玩法状态都在门的样本里，压力板按绝对步号取值。另有实体状态、随机流或外部副作用的世界需要自行保存相应检查点和输入记录。重建 Gameplay 会清空原 ECS 注册表与局部时钟。
