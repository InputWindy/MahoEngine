# Gameplay 冻结与验收

## 2026-12-29 场景装配验收与冻结

**Gameplay 和 Asset 重新冻结。** 从 `ccaa3ec` 开放的场景资产专项已结束。冻结范围包括[资产格式](SceneAssetFormat.md)、组合计划、世界装配与协调更新、ECS 槽位回收和分区物化。项目的 `SetCellMaterializer` 回调需明确返回是否接受本次装配。返回 `false` 时清理本次分组，其他完成项仍可继续。异常仍向上传播。

按[冻结清单算法](#冻结清单)核对 `Plugins/Gameplay/` 下的 269 个 Git 文件，含 ECS 10 个、GameplayFramework 14 个、Features 243 个、顶层构建文件和 README 各 1 个。SHA-256 为 `e9d7e9ee9636426b603a55c1a3f4c9da2639dd184edfd99e6667d01a22397cdb`。Asset 和整体清单见[架构基线](ArchitectureBaseline.md)。

Windows x64 两种配置各通过 181/181 项。木门验证达到 Lua 行为和只读渲染代理。320 轮增量装配与空世界重建对照覆盖了 26 次拒绝和重试。首次整批发布 30,000 个实体的 Shipping 中位耗时为 56.032 ms，大场景需按成本拆分预载。完整条件、复测命令和未验范围见[场景装配](SceneAssembly.md)。

## 2026-12-29 复制扩展验收与冻结

**Gameplay 整体重新冻结。** 以 `61fd05d` 为基线的复制、脚本、ECS 批次及应用端构建选择专项已完成，局部解冻授权结束。Network、Engine 和 Graphics 维持冻结。共享候选集、对象引用与父子依赖、服务端事件、移动预测与纠偏、按端代码裁剪的用法及限制见[复制扩展](ReplicationExtensions.md)。

按[冻结清单算法](#冻结清单)核对 `Plugins/Gameplay/` 下的 265 个 Git 文件，含 ECS 10 个、GameplayFramework 14 个、Features 239 个、顶层构建文件和 README 各 1 个。SHA-256 为 `4fd04d9893b009b4175fbb68c66c01c8a14dc7ecaadb5395e55191c09da2a353`。下方历次记录保留对应基线。

- Windows x64 的 Development 动态与 Shipping 静态均启用外部提供方和 GameTransport，分别通过 174/174 项。事件、预测、引用、异常输入、Lua、连接调度和 TCP 重连七项，两配置各连续通过 20 轮。Development AddressSanitizer 下模型、替代模型、空间候选集、事件、预测、异常输入、引用、Lua、编解码、ECS 批次、连接调度和 TCP 重连十二项各通过三轮。
- 冻结前在两套 Windows 配置分别复跑 `Gameplay.Replication.*` 和 `Network.Policy`，各通过 26/26 项。[角色测试](../Tests/Integration/ReplicationRoles/README.md)覆盖配置错误、C++ 源清单、链接符号、二进制标记和双世界运行。代码裁剪只覆盖显式声明的源文件和 Lua 模块。复制专项还验证了首次应用与授权缺失、1,200 层父链、授权撤回、失败重试、乱序、断线保留日志、过期事件、重建分包以及快照与有序消息竞争发送额度。
- Android arm64 API 26 Development 仅交叉编译 ECS、复制后端、Schema、模型、脚本 Feature、领域绑定和 Lua 后端。未打包上机。Linux、macOS 和 iOS 本轮未运行。

### 候选集与移动预测开销

Windows x64 Shipping 在同一台机器上独立运行九轮，以下为各轮中位数的中位数。[空间对照](../Tests/Integration/ReplicationInterestTests.cpp)每轮使用 10,000 个实体、32 个观察者、两个共享查询组，分别在两个世界执行全量遍历和空间筛选。每个观察者仍检查同一份权限谓词，校验每个状态包的字节一致性。计时包含发布与空间索引同步，不含世界 Tick、实体移动、收包、确认或网络传输。每种场景预热一轮，稀疏与移动各计 15 轮，密集计 7 轮。

| 负载 | 全量遍历 | 空间候选集 |
|---|---:|---:|
| 每组覆盖 64 个静态对象 | 3.847 ms | 0.101 ms |
| 每轮交换两组的 128 个对象 | 4.196 ms | 0.430 ms |
| 每组覆盖全部 10,000 个对象 | 15.687 ms | 16.734 ms |

稀疏区域每轮的逐观察者访问数从 320,000 降为 2,048。若绝大多数对象始终可见，全量遍历能省去空间查询和建表成本。项目通过是否配置 `SetCandidates` 决定路径，计时不作为不同机器上的硬阈值。

[预测压力测试](../Tests/Integration/ReplicationPredictionTests.cpp)在两个本地世界间处理 1,024 个固定步输入，分成 128 批，包含倒序送达、重复命令、延迟快照及状态和裁决交错。逐批断言预测值与权威位置相等，待确认输入清空。九轮耗时中位数为 **5.727 ms**，包含模拟、编解码、应用和裁决，不含网络传输。

## 2026-12-28 语言无关的 Replication Schema

**Gameplay 整体重新冻结。** 以 `e8b2182` 为基线的复制契约专项已完成，相关局部解冻授权结束。调整范围为公共字段描述、世界外部解绑检查、ECS 原子批次、ReplicationFeature 与 ScriptFeature，以及配套构建、测试和文档。冻结范围为整个 `Plugins/Gameplay/`。Network、Engine、Graphics 未解冻。

操作示例、会话和回调边界见[复制契约](ReplicationSchema.md)。[编解码](../Tests/Integration/ReplicationCodecTests.cpp)覆盖固定字节样本、版本、枚举和量化。[ECS 批次](../Tests/Integration/ReplicationECSTests.cpp)覆盖混合换型、失败回滚、别名与版本。[异常输入](../Tests/Integration/ReplicationAdversarialTests.cpp)覆盖部分状态、身份冲突、待派发通知撤权、关闭同步点和多字段失败。[Lua 互通](../Tests/Integration/ReplicationLuaTests.cpp)覆盖纯 Lua 以及 C++、Lua 互换角色，含原生命令写权。[TCP 回环](../Tests/Integration/ReplicationModelLinkTests.cpp)覆盖断线、命令重发、迟到裁决、授权与对象换代。[多观察者和负载](../Tests/Integration/ReplicationModelTests.cpp)由默认与替代状态流运行同一套测试。

- Windows x64 Development 动态、Shipping 静态开启外部提供方与 GameTransport，各通过 166/166 项。上述七项新增测试在 Development AddressSanitizer 下各通过三轮。除两个负载测试外，另五项在 Windows 两配置下各通过十二轮。独立宿主直接提取[文档](ReplicationSchema.md)的两个代码块，验证 C++ 权威端与 Lua 客户端从启动到裁决。
- 独立 ECS 失败注入使用构建时替换的内存后端，依次让 51 个 16 KiB 块分配点返回空，检查原状态不变和重试成功。未逐项注入标准库分配失败。
- Android arm64 API 26 Development 交叉编译了 ECS、Schema、复制模型、复制后端、脚本 Feature、领域绑定和 Lua 5.4 后端静态库。未打包或上机。Linux、macOS 和 iOS 本轮未实测。

按[冻结清单算法](#冻结清单)核对 `Plugins/Gameplay/` 的 256 个 Git 文件，含 ECS 10 个、GameplayFramework 14 个、Features 230 个、顶层构建文件和 README 各 1 个。SHA-256 为 `f5620c0c849ff9b003fe32f369fab49dcfcd61ae9cb785676ce1d5b83f48e27d`。下方历次记录保留对应基线。

### 一万实体的 CPU 成本

Windows Shipping 单进程、两个 3D 世界、一个观察者、每个实体只同步一个 Int32。为测量全量路径，报文上限放宽至 2 MiB。计时包含 `Publish`、`Apply` 和 `Confirm`，排除创建源实体、修改源数据、世界 Tick、网络往返和 Lua 回调。每种负载运行 36 次，各执行五轮，表中为各轮 p50 与 p95 的中位数。字节数为状态报文，另有确认和传输开销。

| 每次变化 | 重编码行数 | 状态字节 | 默认 p50 / p95 | 替代 p50 / p95 |
|---|---:|---:|---:|---:|
| 仅推进 Tick | 0 | 80 | 0.274 / 0.307 ms | 0.266 / 0.283 ms |
| 改一行 | 314 | 112 | 0.647 / 0.962 ms | 0.626 / 0.980 ms |
| 改全部 | 10,000 | 320,080 | 5.718 / 7.169 ms | 5.010 / 6.130 ms |

首次投影并新建一万个副本的五轮中位数，默认为 8.079 ms，替代为 7.287 ms。ECS 在块级记录变化，单行写入会重新编码所在块，线上只更新变化记录。身份索引按生命周期、可见性与身份列版本复查。每个观察者仍需筛选候选对象，数据量与玩家数量不能由本表线性外推。该测试不覆盖多机公网、并发万人或大型动态容器。

```powershell
cmake --preset windows-development -DMAHO_BUILD_SAMPLES=ON -DMAHO_TEST_EXTERNAL_PROVIDERS=ON -DMAHO_TEST_GAME_TRANSPORT=ON
cmake --build --preset windows-development
ctest --preset windows-development --output-on-failure
cmake --preset windows-shipping -DMAHO_BUILD_SAMPLES=ON -DMAHO_TEST_EXTERNAL_PROVIDERS=ON -DMAHO_TEST_GAME_TRANSPORT=ON
cmake --build --preset windows-shipping
ctest --preset windows-shipping --output-on-failure
ctest --preset windows-shipping -V --repeat until-fail:5 -R '^Gameplay\.Replication\.(Model|PackedModel)$'
```

## 2026-12-28 网络同步

**Gameplay 整体重新冻结。** 以 `13333a4` 为基线，新增 [ReplicationFeature](../Plugins/Gameplay/Features/ReplicationFeature/README.md) 与 `WithCompletedTick` 世界交接点。领域继续拥有投影、写权和回放策略。验证范围为已授权会话内的状态、命令和重连连续性。复审覆盖调度、重发资格、确认历史与编码基线。Windows 两配置各通过 159/159 项，当时的 245 文件清单、平台限制及复现方式见[网络同步验收](NetworkAcceptance.md#结果与冻结清单)。

## 2026-12-28 Lua 玩法 P0 至 P5

**Gameplay 整体重新冻结。** 自 `f640441` 开始的局部授权已结束。冻结范围覆盖 `Plugins/Gameplay` 下的 ECS、GameplayFramework、各领域组件、Feature、后端、依赖与构建接线。本次纳入 Lua 动态组件、Feature 装配与权限、九个领域的脚本绑定、批量与增量查询、存档与回放适配。项目侧示例[荷灯夜渡](../Samples/LuaGame/README.md)和测试用于验收，位于冻结目录之外。

Windows x64 的 Development 和 Shipping 各通过 144/144 项全量测试，冻结前各重跑 32/32 项 Gameplay 测试。脚本契约、Lua 游戏流程及窗口呈现各重复五轮，两种配置均通过。Development 的脚本契约另通过三轮 AddressSanitizer 检查。Shipping 十万实体单字段整列更新的中位数为 22.493 ms，超过 60 Hz 的单帧预算。性能口径、接口边界与复现步骤见 [Lua 玩法开发](GameplayLua.md)。本轮未在其他平台实测。

按[冻结清单算法](#冻结清单)核对 `Plugins/Gameplay/` 下的 227 个版本库文件，含 ECS 10 个、GameplayFramework 10 个、Features 205 个、顶层构建文件和 README 各 1 个。SHA-256 为 `c628b699710698acbec8acb244daf45de8aadd55d802261f2668114df4eacb34`。下文保留历次验收与当时的清单。

## 2026-12-28 Gameplay 状态演化 P0 至 P2

**Gameplay 整体重新冻结。** 以 `1ecf8f0` 为基线，纳入写权、时间、连续性、交付、增量传播、预算、装配顺序校验、回放与恢复。冻结范围包括 ECS、GameplayFramework、各领域组件、Feature、后端及构建接线。回放限于显式支持重建的 Feature 和项目声明的观测值。

Windows x64 的 Development 和 Shipping 各通过 141/141 项全量测试。每个配置另选 41 项各重复 5 轮，均通过。Development 的 AddressSanitizer 专项 8 项各重复 3 轮，均通过。3D 场景 8,192 节点的单点移动耗时中位数从 13.243 µs 增至 14.183 µs，保留为性能观察项。其他平台本轮未验证。详见[状态演化与验证](GameplayEvolution.md)。

按[冻结清单算法](#冻结清单)核对 `Plugins/Gameplay/` 下 212 个版本库文件，含 ECS 10 个、GameplayFramework 10 个、Features 190 个、顶层构建文件和 README 各 1 个。SHA-256 为 `9c359b1e675e8deadc4b9c425e7463d5f6df3e3b964f0dcb7d9e220031820524`。下文保留历次验收记录。

## 2026-12-28 渲染场景增量快照

**Gameplay 整体重新冻结。** 自 `af3f493` 开始的 RenderFeature 专项已结束。RenderScene 在相邻快照间提供新增、修改、移除和压紧搬迁后的索引。原点独立比较。无法确认前驱时由消费者检查全量输入。具体历史有效性和工作预算由[图形后端](GraphicsAcceptance.md)处理。

Windows Development 与 Shipping 各通过 138/138 项 CTest，包含默认与替代后端、无变化、稀疏修改、批量替换和失败恢复。2D 和 3D 各 32,768 个代理，连续 64 次各改一个实例意图，各发布 64 条变更。详见[增量与压力测试](RenderInvalidationBudget.md#本轮验收)。Android arm64-v8a API 26 两种配置仅交叉编译相关目标。本轮未在 Android 真机、Linux、macOS 或 iOS 上运行。

按[冻结清单算法](#冻结清单)核对 `Plugins/Gameplay/` 下的 207 个版本库文件，SHA-256 为 `a395472a85e325e6d020d7ab72e71e1299ab40cc91365e0454975cbeeae260c3`。下文保留历次验收与当时的清单。

## 2026-12-28 实例渲染意图与图形适配

**Gameplay 整体重新冻结。** RenderFeature、RenderScene 的数据与图形适配专项已结束。同一批次的实例可以分别继承、允许或禁止主视图、捕获、投射、接收、间接光贡献和材质顶点位移。可见层独立收窄。Gameplay 负责发布快照，实际参与哪些绘制由各个图形 Feature 针对具体视图和光源决定。详见[用法与验收](RenderParticipation.md)和[图形端冻结记录](GraphicsAcceptance.md)。

Windows Development 与 Shipping 各通过 138/138 项 CTest，覆盖 46,656 组继承与覆盖组合、失效输入回滚、稀疏更新、后端替换及 GPU 像素结果。Android arm64-v8a API 26 两种配置交叉编译相关目标，未做真机验收。本轮未在 Linux、macOS 或 iOS 运行。

按[冻结清单算法](#冻结清单)核对 `Plugins/Gameplay/` 下的 207 个版本库文件，SHA-256 为 `9d2c5e0ff00f536cf0cd2fd2fba0af32ac569230da736d798d341967ce2bd62b`。下文保留历次验收与当时的清单。

## GPU Driven 所需的只读空间导出

局部开放限定在 SceneFeature 的 SpatialAccel 导出契约和默认动态 BVH 实现。Windows Development 和 Shipping 各通过 124/124 项，包含 `Gameplay.WorldE2E` 和 `Gameplay.WorldBackends`，该范围已恢复冻结。见 [ISpatialAccel](../Plugins/Gameplay/Features/SceneFeature/Public/Backend/SpatialAccel/ISpatialAccel.h) 与 [DynamicBvh](../Plugins/Gameplay/Features/SceneFeature/Private/SpatialAccel/DynamicBvh.h)。

- 调用方按空间索引原有串行访问契约调用 `ExportHierarchy`。结果为调用方独立持有的深度优先数组，`End` 指向子树后第一项。内部节点使用保守包围盒，叶节点保留精确包围盒、代理句柄、用户数据和层掩码。空树导出空数组，失败不覆盖旧结果。
- [GameplayWorldTests](../Tests/Integration/GameplayWorldTests.cpp) 检查空树、单叶、600 个代理插入触发的树旋转、子树边界和旧快照。图形侧 [BuildHierarchy](../Plugins/Graphics/Features/GeometryRenderFeature/Public/GPUDriven/Hierarchy.h) 负责按场景候选构建和重拟合，GPU 缓冲、可见性与渲染策略留在 Graphics。其余 Gameplay 契约未扩展。

空间导出验收后，按下方冻结清单算法复核，`Plugins/Gameplay/` 共 206 个文件，SHA-256 为 `10582e1d1668861efb69d3ce0da20a1ba854b88339993fc26f80550314e5de4d`。

## 2026-12-27 冻结范围

冻结 `Plugins/Gameplay/` 的公共协议、默认实现、后端选择、依赖和构建接入。允许验收、测试、缺陷修复和文档维护。扩展能力或改变契约前须由开发者明确解冻相应范围。项目可以在目录之外使用现有公共接口实现新组件、Feature 和可替换后端。

| 范围 | 保持的边界 |
|---|---|
| [ECS](../Plugins/Gameplay/ECS/) | 独立存储和 Registry 工厂。实体、组件和快照的值类型可独立引用 |
| [GameplayFramework](../Plugins/Gameplay/GameplayFramework/) | 按世界组织 Registry、时钟、更新顺序、任务同步和退出，不依赖具体 Feature |
| [九个领域](../Plugins/Gameplay/Features/) | Scene、Render、Physics、Navigation、Animation、AI、Audio、Script、UI。组件随所属 Feature 分发，后端仍可独立使用及替换 |
| [RenderFeature](../Plugins/Gameplay/Features/RenderFeature/README.md) | 消费世界变换，向可替换的 RenderScene 提交代理，发布只读快照。图形侧逐图解析资源，选择 LOD、Section、材质和绘制方式 |
| [UIFeature](UI.md) | 负责界面声明、交互、输入及逻辑后端，向 UIRenderFeature 交付可复用的只读绘制包 |

## 网格数据迁移

网格组件保留整个网格引用。资产的材质槽记录默认材质，Section 按槽索引关联，实例在其上覆盖。实例化静态网格和植被共用实例数据协议。测试覆盖 12 类代理的组合、挂载与移除、分区再激活、实体复用、无效批次回滚和跨图快照访问。

**旧网格需重新编译。** 本轮配套的 [AssetFormat](../Plugins/Asset/Public/Asset/AssetFormat.h) 将网格元数据升级为 Schema 2。用 [AssetCompiler](../Tools/AssetCompiler/) 从源文件重建旧版网格，避免复用旧编译缓存。独立的 Asset、资产工具和项目样例不在本目录冻结范围内。

## Windows x64 验收

Development 动态链接和 Shipping 静态链接均通过全量 CTest 121/121。启用外部提供方与样例，覆盖组件独立引用、默认与替代后端、世界隔离、ECS 单独使用、2D 裁剪、世界端到端、图形交接、资产管线和压力测试。同期 [Graphics 验收](GraphicsAcceptance.md)含九种通用 VertexFactory 的 GPU 回读。

[RenderFeatureStress](../Tests/Integration/RenderFeatureStress.cpp) 每组 32,768 个代理，快照共 256 页。空闲时复用同一快照，单点变更只更新一页。材质用例为每个实例配置 64 个覆盖项，逐次更改一个实例，随后批量替换全体实例的覆盖表，再替换一半实体，核对新旧快照及未继承覆盖的重建实例。

| Shipping 工况 | 2D | 3D |
|---|---:|---:|
| 空闲同步 | 19.70 µs | 18.20 µs |
| 单个变换写入后同步 | 64.90 µs | 106.45 µs |
| 全体变换写入后同步 | 14.28 ms | 15.21 ms |
| 替换半数实体后同步 | 37.44 ms | 33.12 ms |
| 单实例修改一个材质槽，含写入 | — | 169.30 µs |
| 全体批量替换覆盖表，含写入 | — | 31.25 ms |

以上为本机一次全量运行中各工况的中位数。同步耗时包含 `Game.Tick` 和快照发布。材质总耗时另包含写入操作。计时均不含 GPU 绘制，不作为跨设备性能保证。其他操作系统、真实开放世界规模的流送及长时间无人值守运行未在本轮验收。

### 重复测试

Shipping 对下方筛选的 13 项用例串行执行三轮，39 次均通过。三轮中 3D 单实例修改一个材质槽的含写入中位数为 112.35 至 153.30 µs，全体替换覆盖表为 27.85 至 30.82 ms。全体替换的耗时超过 60 Hz 的单帧时间预算，项目应按实际负载评估批量更新规模。

## 复测

在仓库根目录执行。保留样例和外部提供方，串行运行两个配置。

```powershell
foreach ($cfg in 'windows-development','windows-shipping') {
    cmake --preset $cfg -DMAHO_BUILD_SAMPLES=ON -DMAHO_TEST_EXTERNAL_PROVIDERS=ON
    cmake --build --preset $cfg --parallel 6
    ctest --preset $cfg --output-on-failure --no-tests=error
}
ctest --preset windows-shipping --no-tests=error --repeat until-fail:3 -V -R '^(Integration[.](Material|RDGGraphStress|RDGQueueStress|AssetPipeline|PCCanvas[.]Stress|PCForward[.]Stress)|Graphics[.]RenderScene(E2E)?|Gameplay[.](RenderFeature(Stress|Replacement)?|RenderScene(Replacement)?))$'
```

## 冻结清单

早期基线的 `Plugins/Gameplay/` 下共 206 个版本库文件，含 ECS 10、GameplayFramework 6、Features 188、顶层构建文件与 README 各 1。已纳入版本库的第三方源码和许可随目录计入。SHA-256 为 `a4c53ad8d91a93181c15404d34dbd2d2d2bbef28eb19cc1f6322c95542f83fdc`。当前清单见本页顶部。

每个冻结目录单独计算。使用目录下的 Git 文件，去掉开头的 UTF-8 BOM，将 CRLF 规范为 LF，其余字节不变。按使用 `/` 的仓库相对路径逐字符升序排列，每行依次写文件 SHA-256 小写十六进制、两个空格、相对路径和 LF，对这份 UTF-8 清单再计算 SHA-256。
