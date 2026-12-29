# Maho 引擎架构冻结基线

2026-12-29，`gameengine`。在场景资产基线 `a238f21` 上集成八个专项。Gameplay、Graphics 和 AssetCompiler 的本轮局部授权已结束。Engine 和共享构建保持原基线。新增游戏功能遵循 [Agent 开发范式](../AGENTS.md#架构冻结后的-agent-开发范式)。

## 必须保持的边界

| 领域 | 共同保证 | 项目决定 |
|---|---|---|
| [Core、HAL、Runtime](EngineAcceptance.md) | 零插件启动、原生适配、服务借用、安全停止与失败回滚、统一异步执行 | 宿主、运行方式、插件清单、内存后端与任务输入 |
| [App](WindowInput.md)、[Common](CommonAcceptance.md) | 窗口与输入分工，通用服务可按需组合，使用者只依赖公共契约 | 窗口用途、输入映射、反射登记及存档内容 |
| [Asset](../Plugins/Asset/Public/Asset/IAsset.h)、[Inspect](../Plugins/Inspect/Public/Inspect/IInspect.h) | 逻辑资产身份、格式与加载协议，观测能力可独立裁剪 | 内容、离线生产流程、驻留策略、观测主题 |
| [Gameplay](GameplayAcceptance.md) | 按世界隔离 ECS 与 Feature，明确写权、时间、连续性和交付，向绘制端发布只读事实 | 组件、Lua 或 C++ 行为、后端、模拟与复制规则 |
| [场景资产](SceneAssetFormat.md)与[场景装配](SceneAssembly.md) | 统一场景和预制体定义、稳定的实例路径、显式角色绑定、原子发布、兼容状态保留和分区拒绝处理 | 美术导出、角色语义、组件适配、替身、状态迁移与存档 |
| [Network](NetworkAcceptance.md) | 通信可独立运行。传输、远端应用与玩法生效分别确认 | 拓扑、接收者、授权、预测和按端构建 |
| [Graphics](GraphicsAcceptance.md) | RenderFramework 校验装配，Feature 按实际输入决策，RDG 编排图与同步，RHI 适配图形 API | 管线组合、材质、后端、视图、预算与输出 |
| [构建与模块](Modules.md) | 构建时选择实现，统一装卸契约，公共接口与具体实现分离 | 项目目标、依赖清单、发布内容与部署配置 |

冻结覆盖共享接口、数据语义、依赖方向、所有权、执行顺序约束和失败处理。各领域仍能独立选择，工具无需游戏循环，离线项目无需网络，无头模拟无需图形设备。样例、测试、工具内部流程和独立项目可以继续演进，须遵守所消费的共享协议，包括资产产物、诊断接入和构建接线。

## 清单与复核

本页记录集成版本。[单项清单](Freeze/) 中各项均以 `a238f21` 为起点，保留对应独立提交的摘要、测量和限制。多个专项修改了相同目录，复核集成版本时使用下表。

按[冻结清单算法](GameplayAcceptance.md#冻结清单)读取 Git 中的文件。插件基线使用下方的 `Plugins` 目录树对象，Engine 和共享构建沿用 `ccaa3ec`。每个范围分别排序和计算，合计行将全部文件统一排序后计算。目录内随附的文档、第三方源码及许可一并计入。清单用于发现差异，具体变化按上述契约与模块冻结规则审查。

| 范围 | 文件数 | SHA-256 |
|---|---:|---|
| `Engine/` | 141 | `3bb948bbf5c88340513f0ef12101a4b5b46f0ce6d50a66851bc5dd090e7cb8dd` |
| `Plugins/` | 655 | `3acfcfce8631052a1173871edb23f365f67a60c2ff1cb3ffa00a9aa1ba5688dc` |
| `cmake/`、根 `CMakeLists.txt`、`CMakePresets.json` | 23 | `ffd95b4f0883b0a5c56339229ca20489e4e2f2fb01619e520189fe8799ea674c` |
| 合计 | 819 | `9a5afa94cb960e8c046d943448741f5dacc8de2e0493c4ee69396c27d3b3dc52` |

插件清单包含 App 10、Asset 27、Common 32、Gameplay 288、Graphics 274、Inspect 7 和 Network 17 个文件。下表单列本轮变更范围和多个专项共同改动的子目录。`Tools/AssetCompiler/` 单独核对，不计入上表的引擎、插件和共享构建合计。

| 本次重新冻结的范围 | 文件数 | SHA-256 |
|---|---:|---|
| `Plugins/Gameplay/` | 288 | `e004e7ed93e2633a7f1fb96243bd6ca37208d715a14bcc1dcb173ccc86872ce6` |
| `Plugins/Graphics/` | 274 | `d7553f4789577ac51ae6d5bcb588e9c901c0643a5ace9b7a7d916d70522d05ae` |
| `Plugins/Gameplay/Features/AnimationFeature/` | 20 | `1c1e45a3df39665c548446e35ec4808c88b5b783f4b788c282810543661c6f05` |
| `Plugins/Gameplay/Features/RenderFeature/` | 19 | `4b12ef98a8a15cfd7faa73ac4027bc6f43c05bcabb683fc571734b8ea1de7aa4` |
| `Plugins/Graphics/Features/GeometryRenderFeature/` | 40 | `0de2b8ea14577e299ec4f52c30e8c21ee9335e7a01910adc7deda2f281a86c0a` |
| `Tools/AssetCompiler/` | 9 | `3d3e8ddcd451ac379f64807d33c70317319c091f2dc95682a3e901ec07c8d991` |

从仓库根目录复核时，可将下列命令中的 `HEAD` 换成待查版本。三条命令依次对比插件目录树、引擎与共享构建、资产编译器。

```sh
git diff --stat 7930f58ee6b225b382c0d5d128e4ec7ef7f94739 HEAD:Plugins
git diff --stat ccaa3ec3f9226dc9d3078a0dae718c8494160e82 HEAD -- Engine cmake CMakeLists.txt CMakePresets.json
git diff --stat 79d4bfd HEAD -- Tools/AssetCompiler
```

## 冻结验收

### 八个专项集成

- 动画接入[自动蒙皮](Freeze/AnimationSkin.md)、[逆向运动学](Freeze/IK.md)和[动作匹配](Freeze/MotionMatching.md)。同一网格选择一个姿态来源。
- 玩法接入[传感器重叠](Freeze/PhysicsOverlap.md)和[空间感知](Freeze/AIPerception.md)。[场景编译](Freeze/SceneCompiler.md)贯通场景定义、资产包和运行时加载。
- 绘制接入[多视图 Billboard](Freeze/Billboard.md)和[地形多层材质](Freeze/LandscapeLayers.md)。两者均有 Vulkan 像素读回测试。

同一份集成源码在 Windows x64 干净目录中配置和构建，启用外部提供方和 GameTransport。Development 动态链接通过 196/196 项，用时 154.76 秒。Shipping 静态链接通过 196/196 项，用时 129.94 秒。测试包括新增的 15 项和原有 GPUDriven 场景中的地形、混合代理回归。其他平台本轮未运行。

### 场景资产与装配

Windows x64 Development 动态链接和 Shipping 静态链接各通过 181/181 项，分别用时 140.57 秒和 107.94 秒。两种配置启用外部提供方和 GameTransport。七项专项在两种配置下各连续通过 12 轮，另在独立 Development AddressSanitizer 构建中各通过 3 轮。见[木门验收与性能边界](SceneAssembly.md)。其他平台本轮未运行。

### 首次架构冻结与 Graphics P0、P1

本轮重新配置并构建 Windows x64 的 `windows-development` 和 `windows-shipping`，启用外部提供方与 GameTransport 测试。按[构建说明](../README.md#windows-构建与测试)逐项执行 CTest。Development 动态链接通过 174/174 项，耗时 122.28 秒。Shipping 静态链接通过 174/174 项，耗时 112.62 秒。两套均无失败、禁用或跳过。另以[浮空岛实景回放和窗口呈现](GraphicsAcceptance.md#收尾复验)核对跨图状态及实景输出。

本轮没有在 Linux、macOS、Android 或 iOS 运行。设备支持、资产格式、网络部署、性能和历史验证的范围以相应专项记录为准。架构冻结不扩大平台承诺，也不承诺跨构建二进制兼容。
