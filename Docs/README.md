# Maho 文档索引

选技术路线前先查[跨品类能力验收](GameReadiness.md)。这里列出已复现的失败、已验证的使用范围、升级动作和仍要实测的边界。

**第一次开发游戏**　从[项目开发指南](GameDevelopment.md)了解开发边界，按[无头起步](FirstGame.md)跑一个世界。已有项目可以直接按下表选一行，先看调用方式，再看能证明行为的样例或测试。

[项目与构建](#项目与构建) · [玩法与场景](#玩法与场景) · [联机与复制](#联机与复制) · [模拟与烘焙](#模拟与烘焙) · [美术与渲染](#美术与渲染) · [调试与性能](#调试与性能) · [平台适配](#平台适配) · [设计与历史](#设计与历史)

| 想确认什么 | 对照什么 |
|---|---|
| 能改到哪里 | 开发者本次授权、项目约定、[AGENTS.md](../AGENTS.md) 的 R0 和 R1、[架构冻结基线](ArchitectureBaseline.md) |
| 当前版本能怎样调用 | 当前分支公共头、CMake 目标、实际调用点。先查可用的专项目标，例如基础动画、IK 和姿态匹配分开装配 |
| 某个组合是否跑过 | 验收文档中具体平台、配置、数据规模和失败分支，再对照当前分支注册的测试。可用 `ctest --test-dir <构建目录> -C <配置> -N` 查清单 |
| 文档与代码不一致 | 保留最小反例，记录版本和影响。区分文档过期、实现违约、契约缺口。按[处理规则](../AGENTS.md#何时需要重开架构讨论)决定改动范围 |

## 项目与构建

| 任务 | 先看 | 调用或验证 |
|---|---|---|
| 新建宿主、配置项目与运行入口 | [无头起步](FirstGame.md) · [根构建清单](../CMakeLists.txt) · [应用助手](../cmake/MahoApplication.cmake) | [最小宿主](../Samples/MinimalApp/Main.cpp) · [构建配置](../CMakePresets.json) |
| 模块依赖、替换、服务借用与退出 | [模块与服务](Modules.md) · [插件选择](../cmake/MahoPlugin.cmake) | [引擎验收](EngineAcceptance.md) · [构建提供方检查](../Tests/BuildProfiles/Verify.cmake) |
| 配置、路径、日志、反射、归档、VFS | [Common 各插件](../Plugins/Common/README.md) | [Common 验收](CommonAcceptance.md) |
| 帧任务、批量计算、专用线程、跨线程交付 | [Async](Async.md) · [状态演化](GameplayEvolution.md) | [批次实现与测试入口](../Plugins/ComputeGraph/README.md) |
| 选桌面构建与验证配置 | [Windows 构建说明](../README.md#windows-构建与测试) · [平台适配](#平台适配) | [无头测试筛选](../Tests/ComputeAcceptance.cmake) |

## 玩法与场景

| 任务 | 先看 | 调用或验证 |
|---|---|---|
| 建世界、放组件、挂载 Feature | [Gameplay 模块](../Plugins/Gameplay/README.md) · [世界与策略](../Plugins/Gameplay/GameplayFramework/Public/GameplayFramework/GameplayFramework.h) | [精简 2D 世界](../Tests/Integration/GameplayPruned2DTests.cpp) · [独立 ECS](../Tests/Integration/ECSStandalone.cpp) |
| Lua 写规则、调用原生行为、存档重放 | [Lua 玩法](GameplayLua.md) · [脚本后端](../Plugins/Gameplay/Features/ScriptFeature/README.md) | [脚本契约](../Tests/Integration/GameplayLuaContracts.cpp) · [录制与恢复](../Tests/Integration/GameplayScriptReplayTests.cpp) |
| 预制体、角色绑定、换模型保留进度 | [场景装配](SceneAssembly.md) · [场景资产格式](SceneAssetFormat.md) | [木门](../Tests/Integration/WoodenDoorTests.cpp) · [资产重载](../Tests/Integration/SceneAssetLoadTests.cpp) |
| 层级变换、空间索引、世界分区 | [SceneFeature](../Plugins/Gameplay/Features/SceneFeature/README.md) · [分区接口](../Plugins/Gameplay/Features/SceneFeature/Public/Backend/WorldPartition/IWorldPartition.h) | [分区与卸载](../Tests/Integration/GameplayWorldTests.cpp) |
| 物理、碰撞、重叠事件 | [物理范围](Physics.md) · [按世界接入](../Plugins/Gameplay/Features/PhysicsFeature/README.md) | [物理测试](../Tests/Integration/PhysicsTests.cpp) · [重叠事件](../Tests/Integration/PhysicsOverlapTests.cpp) |
| 寻路、感知和决策 | [导航](Navigation.md) · [AI](AI.md) · [感知](AIPerception.md) | [导航测试](../Tests/Integration/NavigationTests.cpp) · [感知验收](Freeze/AIPerception.md) |
| 动画、挂点、蒙皮、角色接触 | [基础动画](Animation.md) · [IK](IK.md) · [Motion Matching](MotionMatching.md) | [蒙皮](../Tests/Integration/AnimationSkinTests.cpp) · [IK](../Tests/Integration/IKTests.cpp) · [姿态检索](../Tests/Integration/MotionMatchingTests.cpp) |
| 输入、控件、音频反馈 | [动作映射](WindowInput.md) · [声明式 UI](UI.md) · [音频](../Plugins/Gameplay/Features/AudioFeature/README.md) | [UI 绘制](../Plugins/Graphics/Features/UIRenderFeature/README.md) · [UI 行为](../Tests/Integration/GameplayUITests.cpp) |

## 联机与复制

| 任务 | 先看 | 调用或验证 |
|---|---|---|
| 选择通信方式、区分服务端和客户端 | [通信服务](../Plugins/Network/README.md) · [复制 Feature](../Plugins/Gameplay/Features/ReplicationFeature/README.md) | [按端构建](../Tests/Integration/ReplicationRoles/README.md) · [双进程测试](../Tests/Integration/NetworkProcessTests.cpp) |
| 决定谁能看、谁能写、谁确认 | [复制声明与权限](ReplicationSchema.md) · [引用和子对象](ReplicationReferences.md) | [Lua 命令](../Tests/Integration/ReplicationLuaTests.cpp) · [观察者](../Tests/Integration/ReplicationInterestTests.cpp) |
| 预测、重连、异常顺序与负载 | [复制扩展](ReplicationExtensions.md) · [网络验收与边界](NetworkAcceptance.md) | [预测](../Tests/Integration/ReplicationPredictionTests.cpp) · [异常输入](../Tests/Integration/ReplicationAdversarialTests.cpp) |

## 模拟与烘焙

| 任务 | 先看 | 调用或验证 |
|---|---|---|
| 判断是否需要计算图 | [从特例推导](SceneComputation.md) · [冻结设计](ComputationFreeze.md) · [计算图接口](../Plugins/ComputeGraph/README.md) | [两个世界共用一份计划](../Samples/ComputeWorld/README.md) |
| 纯函数、按输出裁剪、遍历数据列 | [表达式](../Plugins/ComputeGraph/Expression/README.md) · [按行求值](../Plugins/ComputeGraph/Rows/README.md) | [电量模拟](../Samples/ComputeFunction/README.md) · [设备对照](../Tests/Integration/ComputeExpressionDevice/README.md) |
| 粒子出生、状态演化、子事件、重放 | [粒子与容量](../Plugins/ComputeGraph/Particles/README.md) · [设备列](../Plugins/ComputeGraph/Particles/Device/README.md) | [有状态发射器](../Tests/Integration/ComputeEmitter/README.md) · [设备粒子](../Tests/Integration/ComputeGPUParticles/README.md) |
| 模拟结果进入绘制 | [渲染适配与限制](../Plugins/ComputeGraph/Rendering/README.md) · [设备状态与读回](../Plugins/ComputeGraph/Device/README.md) | [粒子直绘](../Tests/Integration/ComputeGeometry/README.md) · [水波读回](../Tests/Integration/ComputeRDG/DeviceBake.cpp) |
| 地表形变、天气与多视图 | [动态沙地](../Samples/ComputeDunes/README.md) · [天气](../Samples/ComputeWeather/README.md) | [驻留与恢复](../Samples/ComputeDunes/Rendering/Resident.md) · [多精度采样](../Tests/Integration/ComputeWeather/README.md) |
| 生成资产、加载快照、从检查点续算 | [离线烘焙](../Tools/ComputeBake/README.md) · [运行时快照](../Plugins/ComputeGraph/Asset/README.md) | [跨进程重放](../Tests/Integration/ComputeFunction/RoundTrip.cmake) · [交付反例与回归](ComputationDeliveryAcceptance.md) |

## 美术与渲染

| 任务 | 先看 | 调用或验证 |
|---|---|---|
| 世界快照、绘制管线和每个实例的参与方式 | [Gameplay 渲染交付](../Plugins/Gameplay/Features/RenderFeature/README.md) · [RenderFramework](../Plugins/Graphics/RenderFramework/README.md) · [管线选择](../Plugins/Graphics/Features/README.md) | [实例参与规则](RenderParticipation.md) · [框架测试](../Tests/Integration/RenderFrameworkTests.cpp) |
| 精灵、朝向相机的几何、前向路径 | [Sprite](../Plugins/Graphics/Features/SpriteRenderFeature/README.md) · [Billboard](Billboard.md) · [Forward](../Plugins/Graphics/Features/ForwardRenderFeature/README.md) | [双视图像素验证](../Tests/Integration/ComputeEmitter/Canvas.cpp) |
| GPU Driven、网格、地形和顶点修正 | [几何输入](../Plugins/Graphics/Features/GeometryRenderFeature/README.md) · [组合修正](GPUDrivenGeometryOperations.md) · [地形分层](LandscapeLayers.md) | [NanoMesh](../Plugins/Asset/NanoMesh/README.md) · [形变测试](../Tests/Integration/ComputeDeform/README.md) |
| 美术导入、表面程序和材质变体 | [从导入到绘制](ArtMaterials.md) · [MaterialX](MaterialX.md) · [Shader 参数](ShaderParameters.md) | [表面输出与依赖](../Tests/Integration/ComputeSurface/README.md) · [成品渲染](../Tests/Integration/MaterialXRenderTests.cpp) |
| 光照、阴影、接收与缓存 | [表面光照](SurfaceLighting.md) · [阴影 Feature](../Plugins/Graphics/Features/ShadowRenderFeature/README.md) · [VSM](../Plugins/Graphics/VirtualShadowMap/README.md) | [表面缓存](../Plugins/Graphics/SurfaceCache/README.md) · [大场景](LargeSceneLighting.md) · [投影采样](ShadowSamplingAcceptance.md) |
| 运动、历史、后处理和输出 | [历史身份](RenderHistory.md) · [时域](../Plugins/Graphics/Features/TemporalRenderFeature/README.md) · [HZB](../Plugins/Graphics/Features/HZBRenderFeature/README.md) | [后处理](../Plugins/Graphics/Features/PostProcessRenderFeature/README.md) · [终端输出](../Plugins/Graphics/Features/OutputRenderFeature/README.md) · [窗口表面](WindowSurface.md) |
| 资源、Pass、同步和设备错误 | [RDG](../Plugins/Graphics/RDG/README.md) · [RHI](../Plugins/Graphics/RHI/README.md) | [后端审查](GraphicsBackendReview.md) · [设备可靠性](RHIReliability.md) |

## 调试与性能

| 想定位的问题 | 入口 |
|---|---|
| 实时查询世界、帧尖峰、渲染目标、离线快照 | [Inspect MCP 使用说明](../Tools/InspectMCP/README.md) · [接入测试](../Tests/Integration/InspectTests.cpp) |
| 成品加载、驻留预算、数据过期 | [Asset 接口](../Plugins/Asset/Public/Asset/IAsset.h) · [StreamingCore](../Plugins/Asset/StreamingCore/README.md) · [材质热更新](MaterialReliability.md) |
| 哪次编辑触发重建、上传、失效 | [从一棵树看优化](RenderingPractices.md) · [失效与预算](RenderInvalidationBudget.md) · [图形可靠性](GraphicsReliability.md) |
| 优化是否有效、怎么选对照组 | [性能手册](GraphicsPlaybook.md) · [露台实验](GraphicsTerrace.md) · [渲染与玩法压测](GraphicsGameplayStress.md) |

## 平台适配

- **游戏接入**　[Android](Android.md) · [Apple](Apple.md) · [窗口与输入](WindowInput.md) · [移动端范围](HAL-MobileGaps.md)
- **平台边界**　[HAL 总览](HAL.md) · [系统信息](HAL-System.md) · [路径](HAL-Paths.md) · [进程](HAL-Process.md) · [网络](HAL-Network.md) · [窗口与输入后端](HAL-WindowInput.md)。先查现成公共能力，平台实现仍受 [R0](../AGENTS.md#r0--强制开发约束) 约束。

## 设计与历史

这些材料解释约束的由来、曾验证的组合及其局限。较早文档里的路径、构建开关和数字对应当时版本。复制命令前先确认当前分支有对应目标和资源。

| 问题 | 阅读路径 |
|---|---|
| 哪些内容已经冻结 | [总基线](ArchitectureBaseline.md) · [玩法](GameplayAcceptance.md) · [图形](GraphicsAcceptance.md) · [按领域的冻结清单](Freeze/) |
| 场景计算从哪些用例得出 | [原实现计划](SceneComputationPlan.md) · [几何交付](GeometryDeliveryDesign.md) · [内联执行](GeometryInlineEvaluation.md) · [领域边界](SceneEvaluationDomains.md) · [两层 IR](SceneComputationIR.md) |
| 哪些是测试过的实现 | [场景计算 P0–P5](SceneComputationAcceptance.md) · [分层计算 P0–P7](ComputationAcceptance.md) · [交付 P8–P12](ComputationDeliveryAcceptance.md)。不同阶段记录的范围有交集 |
| 美术和材质怎样验收 | [早期表达](ArtMaterialAcceptance.md) · [公共前端](MaterialFrontendAcceptance.md) · [程序与投影](MaterialProgramsAcceptance.md) · [外部场景历史实测](ArtSceneAcceptance.md) |
| 旧文档为什么会说某项功能缺失 | [早期世界后端](Phase1Reliability.md) · [RHI 接入前的交接](RenderingHandoff.md)。当前接入请回到上面的专题和公共头 |

维护文档时，把调用约定放在对应专题，把实测条件与限制放在验收记录。示例变更后检查链接、编译片段和用例注册名。保留历史记录的日期和适用范围，避免复制多份容易分叉的规范。
