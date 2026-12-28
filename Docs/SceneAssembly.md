# Scene Asset、Prefab 与场景装配

美术可以独立预览一扇门，玩法可以先验证开锁规则。两边只需约定门轴在哪、怎样转、谁负责写它。项目用一份组合定义把两者放进同一间屋子。换一套外观、修改钥匙或复制到另一个房间，都不需要修改引擎。

## 木门怎样分工

| 交付物 | 负责方 | 约定 |
|---|---|---|
| 美术定义 | DCC 导出端 | 保留节点本地键。门框下有标记为 `Pivot` 的门轴，门扇相对轴心偏移，引用网格资产。初始局部旋转为单位旋转 |
| 玩法定义 | 项目 | `Door` 有一个 `KeyCode` 和必需角色 `Hinge`，目标必须有 `Pivot`。玩法写门轴局部旋转 |
| 组合预制体 | 项目 | 挂载点 10 放表现，20 放规则。将路径 `[20,1]` 的 `Hinge` 绑定到 `[10,2]` |
| 房间定义 | 关卡装配 | 同一预制体各放一次，键为 100 和 200。第二扇门在 X = 10，单独覆盖钥匙 11 |
| 运行时 | 世界 | 规则输入随定义更新。锁定状态和角度由 Lua 写入。项目 Feature 将角度转换成局部旋转，Scene 传播层级，再由 Render 发布代理 |

木门示例的完整项目代码在 [WoodenDoorTests.cpp](../Tests/Integration/WoodenDoorTests.cpp)。用同一套接口覆盖了以下工作流。

- 美术预览只装配外观，独立得到一扇关闭的门。
- 玩法先行时项目显式选用只有门框和轴心的替身。输入 42 无效，输入 7 只打开第一扇门。开到 30° 时接入美术，两个门扇出现，下一帧继续转到 60°。
- 美术把橡木换成胡桃木，门扇中心距轴从 0.5 改到 0.75，并倒排节点。玩法把默认钥匙从 7 改到 23。两种提交顺序都让第一扇门最终停在 90°，中心为 (0, 0.75)，第二扇门仍关闭，中心为 (10.75, 0)，只认钥匙 11。前一版渲染快照仍保存橡木和旧姿态。
- 将角色误绑到门扇、把钥匙改为非法值，两次都拒绝更新。恢复后第二扇门可正常打开。卸载后 ECS 和下一份渲染快照都不再包含门。

示例用程序构造 DCC 应交付的定义并执行二进制往返。验收读到 `IRenderScene` 的只读代理、网格 GUID 和位置。没有引入 Blender 插件、GPU 像素比对或物理铰链。需要物理约束的项目由物理领域负责位姿裁决，不应同时使用示例中的旋转写入器。

## 从定义到世界

1. [Asset 的定义](../Plugins/Asset/Public/Asset/SceneAsset.h) 是纯数据。`FSceneAsset` 作为根使用时是场景，被另一个节点挂载时是 Prefab。直接在内存中构建，或用[持久格式](SceneAssetFormat.md)生成 `.masset`。使用 Asset 服务时，检查请求身份，准备齐嵌套引用后再组合。示例见 [VFS 与 Asset 真实加载](../Tests/Integration/SceneAssetLoadTests.cpp)。
2. [ComposeScene](../Plugins/Gameplay/Features/SceneFeature/Public/SceneFeature/SceneComposition.h) 只读取定义。解析回调返回的对象要在这次调用期间保持存活和不变。输出是持有自身数据的只读 `FScenePlan`，可在工作任务准备后交给驱动线程。失败保留上一版输出。
3. [TSceneAssembly](../Plugins/Gameplay/Features/SceneFeature/Public/SceneFeature/SceneAssembly.h) 对应一个世界里的一次放置。在驱动线程等待结构访问结束后再 `Apply` 或 `Unload`。世界由 `TGameplayFramework` 管理，场景索引和实体由 `TSceneFeature`、ECS 维护。没有额外的世界、调度器或服务。
4. 组件适配由项目提供。它只读取单行和显式的只读配置，把值拷贝进 `FSceneRow`。绑定的跨节点引用保存目标 GUID，真正访问时用当前世界的 `FindEntityByGuid` 解析。遇到未知类型、版本、非法值或不满足的领域条件就返回失败。禁止在适配过程中写世界、提前发布代理、持有服务指针或重入装配。
5. 建立资产组合只需链接 `Maho::SceneFeature`，它公开引用 `Maho::Asset` 的头文件。世界需要 ECS。只有实际读取文件、运行脚本或发布代理的宿主才选用相应服务和依赖。可参考 [测试构建清单](../Tests/Integration/CMakeLists.txt)。

```cpp
// 项目拥有 Room、Placement、Resolve、BindNode 和记录实例的 Doors。
Maho::FScenePlan Plan;
std::string Error;
if (!Maho::ComposeScene(Room, Placement, Resolve, Plan, Error)) { return false; }
if (!Doors.Apply(Scene, Plan, BindNode, Error)) { return false; }
// 按宿主节奏执行 Game.Tick。收到新一版定义后重新组合，复用同一个 Doors。
// 离开世界前按需读取存档，然后执行 Doors.Unload(Scene, Error) 并检查返回值。
```

## 身份、组合与所有权

- 节点身份由 `SceneNodeGuid(放置 GUID, 挂载键序列 + 末端本地键)` 决定。变换父键、显示名称、数组顺序、姿态和资产版本都不参与。移动到另一个挂载作用域会换身份。同一世界的两个活跃控制器不能共用根放置 GUID，即使局部键完全不同。不同世界可以使用同一份计划。
- 替换预制体时，保留同一个路径意味着声明其语义连续。若新对象与旧对象无关，必须换键。变更状态布局要换版本并由项目显式迁移。删除节点会结束该实体的生命周期，存档需要在删除前自行提取。跨重载只用稳定 GUID 对应，不能缓存旧句柄。
- 变换父子、组合归属、语义引用彼此独立。路径相对声明它的定义，经过挂载键再到末端节点。内层默认值先应用，外层可覆盖已有同类型字段或重新指定已声明的角色。同层重复写入会失败。可选角色缺失得到无效 GUID，必需角色在全部层处理后检查。目标类型声明只约束目标上有该组件，具体字段、版本和用途由项目验证。
- `Set` 给定义独占一整列。项目把运行时可写数据分到 `Seed` 列，只在该列首次创建时提供初值。兼容更新保留状态。已归属状态列的移除、改版或改为定义列必须先迁移。外部移除受管列、破坏身份或改动层级会导致更新拒绝。适配策略改变时提高 `PolicyVersion`，否则相同定义可以直接复用。
- 局部变换与本地半尺寸按旧定义、当前值、新定义三方比较。定义没动就保留当前值。两边都改且结果不同时拒绝整批。比较单位是完整局部姿态和完整有效半尺寸。2D 忽略半尺寸的 Z 分量，拒绝无法表达的空间姿态。2.5D 单独检查楼层合成溢出。
- 一次装配先准备全部编辑、父句柄修补和索引容量，再由 `ApplyBatchRaw` 一次提交。ECS 与场景索引在同一个驱动线程同步点发布。失败时上次成功的实体、输入和统计仍有效。该边界不涵盖外部 I/O 或其他 Feature 随后的异步工作。需要处理无关外部删除时，在单独的 Scene 同步点执行。
- 实例独占其变换子树。拓扑变化和卸载前先解除外接子节点。外置 Scene 在持有活跃装配时拒绝分离。控制器析构只释放记账和放置标识，世界仍拥有实体。普通项目先 `Unload` 再销毁控制器。分区模式由桥接统一销毁组，在卸载回调中保存状态并丢弃对应控制器。项目组件类型须活到世界退出。

## 成本和边界

组合默认最多展开 100 万个节点、400 万个组件等条目、256 MiB 字符串。根深度为 0，最多 128 条父子边。编译后的计划共享只读存储。相同计划按 ECS 生命周期和列版本判断是否需要重新校验所有权。新计划需要逐行比较。纯字段变化只适配和提交变化行，空间或拓扑变化可能遍历整棵树。销毁前预留实体索引归还空间，额外容量随峰值槽位数增长。

正式流送按[分区预算](../Plugins/Gameplay/Features/SceneFeature/README.md)拆分。把解析、组合放在加载任务，单个分区的装配在驱动线程原子完成。装配回调返回 `false` 可拒绝该次加载并继续处理其他分区。异常仍向上报告。跨分区状态持久化由项目承担，见[流送验收](../Tests/Integration/SceneAssemblyStreaming.cpp)。

## 可复现的验收

在 Maho 目录使用 Windows 两套预设，常规回归启用外部提供方和 GameTransport。安装既有依赖后执行以下 PowerShell 命令。完整套件包含实际窗口和 GPU 测试，采用串行执行。

```powershell
foreach ($preset in 'windows-development', 'windows-shipping') {
    cmake --preset $preset -DMAHO_TEST_EXTERNAL_PROVIDERS=ON -DMAHO_TEST_GAME_TRANSPORT=ON
    cmake --build --preset $preset --parallel 8
    ctest --preset $preset -j 1 --output-on-failure
    ctest --preset $preset -R 'SceneAssembly|SceneAsset|SceneComposition|WoodenDoor' -V
}
```

| 检查 | 主要反例 |
|---|---|
| [持久化](../Tests/Integration/SceneAssetCodecTests.cpp)与[真实资产加载](../Tests/Integration/SceneAssetLoadTests.cpp) | 截断、错误标签、损坏长度、重复块、依赖不一致、缺失间接依赖、释放所有资产借用后继续使用计划 |
| [组合](../Tests/Integration/SceneCompositionTests.cpp) | 预制体循环、父子循环、同层冲突、无效绑定、深度和资源预算、换序和不同实例命名空间 |
| [装配契约](../Tests/Integration/SceneAssemblyContracts.cpp) | 跨世界误用、重入、提前分离、托管列丢失、运行时冲突、64 列超限触发实际 ECS 回滚、重挂与 2.5D 楼层溢出 |
| [差分测试](../Tests/Integration/SceneAssemblyDifferential.h) | 固定种子驱动 320 轮增删、重排、换父、姿态与组件变化。比较增量更新和空世界重建的结果，分别在发布后与 Tick 后检查。另验证存活句柄不变、旧句柄失效和 26 次失败重试 |
| [分区](../Tests/Integration/SceneAssemblyStreaming.cpp) | 预载隔离、激活和失活、失败同帧继续处理邻格、旧代完成、重新载入恢复开度、仍有驻留实例时关停 |
| [木门](../Tests/Integration/WoodenDoorTests.cpp) | 独立美术、独立规则、脚本驱动、两种迭代顺序、旧快照隔离与代理撤出 |
| [批量压测](../Tests/Integration/SceneAssemblyStress.cpp) | 逐一核对全部实例的层级、字段、姿态、引用和状态。核对无变化时无 ECS 写入，单门变化只写一行，批量换材质资源时旧状态不变 |

## Windows x64 实测

本轮基于 `ccaa3ec`，在 AMD Ryzen 9 9900X 上验证。Development 动态、Shipping 静态全套分别通过 **181/181**。上面七个专项在每种配置下另连续通过 12 轮。独立 Development 构建用 MSVC `/fsanitize=address` 检查 C++，七项各通过 3 轮。内存检查构建只启用专项所需的提供方。其他平台本轮未实测。

下表来自全量套件结束后的独立 Shipping 运行。每个规模 20 轮，每格是中位数 / P95，单位毫秒。压测模型每扇门包含挂载点、控制节点、门扇共三个实体。Lua 和渲染快照另做正确性测试。

| 操作 | 1,000 扇门，3,000 个实体 | 10,000 扇门，30,000 个实体 |
|---|---:|---:|
| 从内存定义组合计划 | 1.156 / 1.410 | 13.357 / 15.649 |
| 空场景批量创建 | 4.047 / 4.891 | 56.032 / 60.872 |
| 只改运行时开度后复用原计划 | 0.003 / 0.004 | 0.029 / 0.048 |
| 使用已组合的新计划，改一扇门的定义字段 | 0.163 / 0.254 | 2.219 / 2.583 |

计时各自独立。装配耗时不含文件读取、编解码、计划生成、后续 Tick 和绘制。单门修改仍需比较整份新计划。若从新文件开始重导入，还须计入前序工作。修改拓扑或位姿、全局绑定策略换版、ECS 归属重新校验也可能更贵。单份 65,536 节点的独立编解码样本共 7,077,932 字节，内存编码 10.379 ms，解码 7.901 ms。

首轮 Development 的 30,000 实体样本中，仅改一扇门仍重算全部世界变换和包围盒。改用共享不可变计划、连续实例记录、按变化类型区分更新范围和 ECS 版本校验后，同一测试三轮中位数从 22.871 ms 降到 2.229 ms，复用同一份计划从 13.508 ms 降到 0.042 ms。三轮仅作本机对照。

**整批 30,000 个实体首次发布超出 60 Hz 的 16.67 ms 帧预算。** 大场景应按实测成本拆格并预载，给物化和同帧其他工作留出余量。单次原子提交不会被分区预算自动切开。
