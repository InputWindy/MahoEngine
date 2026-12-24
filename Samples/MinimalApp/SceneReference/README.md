# SceneReference（项目侧参考 Scene 插件）

`Samples/MinimalApp/SceneReference` 是一个**项目侧参考插件**，而非 Maho 引擎内置核心插件。

## 为什么不在 `Plugins/World` 中

Maho 引擎的 `Plugins/World` 仅提供**无具体 ECS Component 绑定的纯机制插件**（`ECS`、`SpatialAccel`、`WorldPartition`、`SpatialLease` 以及编排脚手架 `GameplayFramework`）。
实体的数据模型（如 Transform 精度/定点数 vs 浮点、拆分 Position/Rotation/Scale vs 聚合 Transform、父子层级、包围盒与 2D 排序字段）属于具体游戏项目关心的策略，由项目自行定义。

## 使用方式

项目可以按需选择以下三种方式之一：

1. **直接拷贝改写（推荐）**：把本目录复制到你的游戏项目仓库，自由增删/替换 Component（例如改为定点数 Transform、加入骨骼挂点或脏标记增量更新）；
2. **直接作为参考插件链接**：在项目 `CMakeLists.txt` 中 `add_subdirectory(.../Samples/MinimalApp/SceneReference EXCLUDE_FROM_ALL)`，链接 `Maho::SceneReference`，并在 `maho_link_plugins` 中启用逻辑模块 `Scene`；
3. **完全不用**：直接基于 `Maho::GameplayFramework` + `Maho::ECS` + `Maho::SpatialAccel` + `Maho::WorldPartition` 注册你自己的 ECS Component，通过实现 `IGameplayFeature` 并挂入 `TGameplayFramework`（配合 `FTaskSystem` 自动 DAG 编排）以及泛型 `TSpatialSyncBridge<TBoundsComp, TExtractFn>` 和 `FPartitionStreamingBridge` 桥接空间索引与流送。
