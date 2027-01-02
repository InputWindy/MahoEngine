# Maho Engine

`gameengine` 是通用 C++20 游戏引擎的开发基线。这里维护跨项目插件、框架、公共样例和契约测试。具体游戏的宿主、资产和项目特化留在各自的模板分支。

引擎架构已冻结，见[基线与验收范围](Docs/ArchitectureBaseline.md)。新增游戏功能默认在项目内通过已有契约扩展。开发前阅读 [AGENTS.md](AGENTS.md) 中的 Agent 开发范式、冻结范围和 R0、R1。宿主继承 `FEngineBase`，由框架统一管理插件生命周期。应用在构建时选择实现，消费方只链接公共接口。

## 从这里开始开发游戏

| 你要做的事 | 先读这里 |
|---|---|
| 第一次接手项目，决定改动放在哪里 | [写给新 Agent 的项目开发指南](Docs/GameDevelopment.md) |
| 新建一个能跑的游戏宿主，或先跑已有样例 | [无头起步](Docs/FirstGame.md) · [双世界升降门](Samples/ComputeWorld/README.md) |
| 找动画、物理、联机、渲染等能力的接口和验证用例 | [按任务查文档](Docs/README.md) |
| 判断一项功能是否已经交付 | [架构基线](Docs/ArchitectureBaseline.md) · [场景计算交付与反例](Docs/ComputationDeliveryAcceptance.md) |

## 架构指导思想 · 场景计算与渲染

**先问谁在什么条件下需要哪一版结果，再推导必要的计算，最后选择执行方式。** 静态网格可以直接读取资产。骨骼动画从同一份姿态求出武器挂点和蒙皮矩阵。匀速飞行的粒子可以按年龄直接求位置，受连续冲击的波场则需要保留上一步的状态。这些特例揭示了三个可以独立变化的因素。

| 概念 | 设计时要回答的问题 |
|---|---|
| 资源与版本（Resource） | 哪些数据需要跨步保留？哪些结果可以从已有版本重新求出？ |
| 算法（Kernel） | 读取哪些输入和上下文，写出什么结果？哪些部分可以由项目替换？ |
| 需求（Demand） | 谁需要结果，何时需要，允许滞后多久？世界时钟请求下一步状态，视图请求指定时刻的绘制数据。 |

下图保留设计评审时的标注。虚线框中的 [ComputeGraph](Plugins/ComputeGraph/README.md) 已作为可选目标实现。上半图展示结果的去向，下半图展示执行能力。玩法和后续模拟可以直接使用计算结果。需要绘制时，项目用 Traits 装配渲染管线，GPU Driven 是其中一种选择。

![场景计算与渲染总图。时钟、视图和工具提出需求，结果可供玩法、模拟或渲染使用。场景快照和资产也能直接进入 RenderFramework。](Docs/Images/SceneComputation/Overview.svg)

[从特例推导模型，检验新功能的接入边界](Docs/SceneComputation.md) · [现有渲染管线与测试](Plugins/Graphics/Features/README.md)

[分层计算架构冻结稿](Docs/ComputationFreeze.md) · [P0–P7 验收与复现](Docs/ComputationAcceptance.md) · [P8–P12 运行时、烘焙和反例回归](Docs/ComputationDeliveryAcceptance.md) · [动态沙地反向验证](Samples/ComputeDunes/README.md) · [原 P0–P5 验收](Docs/SceneComputationAcceptance.md)

[同源函数](Plugins/ComputeGraph/Expression/README.md) · [组合几何](Tests/Integration/ComputeDeform/README.md) · [材质输出](Tests/Integration/ComputeSurface/README.md) · [CPU 与设备粒子](Plugins/ComputeGraph/Particles/README.md) · [离线烘焙](Tools/ComputeBake/README.md) · [独立回放](Samples/ComputePlayback/README.md)

| 变化的条件 | 分图 |
|---|---|
| 去掉图形设备、绘制或模拟 | [无头专服](Docs/Images/SceneComputation/Server.svg) · [离屏 GPU 模拟](Docs/Images/SceneComputation/ComputeOnly.svg) · [静态场景](Docs/Images/SceneComputation/StaticScene.svg) |
| 换一条渲染路径 | [2D 画布](Docs/Images/SceneComputation/Canvas2D.svg) · [Mobile 3D](Docs/Images/SceneComputation/Mobile3D.svg) · [PC Forward+](Docs/Images/SceneComputation/ForwardPlus.svg) · [PC GPU Driven](Docs/Images/SceneComputation/GPUDriven.svg) |
| 改变结果的来源 | [实时求值与离线烘焙](Docs/Images/SceneComputation/Baking.svg) · [快照与资产的边界](Docs/SceneComputation.md#烘焙与实时求值) |

## 选择模块

| 需求 | 入口 |
|---|---|
| 零插件宿主或一次性工具 | [MinimalApp](Samples/MinimalApp/) |
| 独立 ECS 存储 | [Registry 工厂](Plugins/Gameplay/ECS/Public/ECS/IECSRegistryFactory.h) 和[独立工具测试](Tests/Integration/ECSStandalone.cpp) |
| 2D、2.5D 和 3D 模拟 | [TGameplayFramework](Plugins/Gameplay/GameplayFramework/Public/GameplayFramework/GameplayFramework.h) 管理每个世界的 Registry、时钟与 Feature |
| 通信和世界复制 | [Network](Plugins/Network/README.md) 独立提供原生通信与可选的游戏消息后端。[ReplicationFeature](Plugins/Gameplay/Features/ReplicationFeature/README.md) 负责观察者投影、应用确认和重连恢复。[验收与边界](Docs/NetworkAcceptance.md) |
| 场景、物理、导航、动画和决策 | [预设组件与后端](Plugins/Gameplay/README.md)，项目按需组合 |
| 美术与玩法并行开发 | [Scene Asset、Prefab 和场景装配](Docs/SceneAssembly.md) 用木门演示角色绑定、实例覆盖和保留玩法状态的重导入 |
| 音频与脚本 | [AudioFeature](Plugins/Gameplay/Features/AudioFeature/README.md) 和 [ScriptFeature](Plugins/Gameplay/Features/ScriptFeature/README.md)，后端可独立使用 |
| 窗口、输入和 UI | [Window 与 Input](Docs/WindowInput.md)、[声明式 UI](Docs/UI.md) 由 UIFeature 或独立上下文驱动，项目按图将快照交给 UIRenderFeature |
| 渲染场景 | [Gameplay RenderFeature](Plugins/Gameplay/Features/RenderFeature/README.md) 将 2D、2.5D 和 3D 代理交给独立的 `IRenderScene`，按图共享只读快照 |
| 渲染 | [TRenderFramework](Plugins/Graphics/RenderFramework/Public/RenderFramework/RenderFramework.h) 组合绘制特性，参考 RenderFramework 与集成测试 |

## 装配世界

例如只需二维场景变换和层级时，使用以下宿主配置。

```cmake
maho_add_application(NAME MyGame SOURCES Main.cpp)
target_link_libraries(MyGame PRIVATE Maho::SceneFeature)
maho_link_plugins(MyGame ECS)
```

```cpp
#include <GameplayFramework/GameplayFramework.h>
#include <SceneFeature/SceneFeature.h>

bool RunSimulation()
{
    using namespace Maho;
    constexpr auto Dim = ESpaceDimType::Space2D;
    TGameplayWorld<Dim> Game;
    auto* Scene = Game.AddFeature<TSceneFeature<Dim>>();
    if (!Scene || !Game.Initialize()) { return false; }
    return Game.Tick({}) == EGameplayTickResult::Success;
}
```

在宿主启动插件后调用上述函数。按空间维度创建世界用 `TGameplayWorld<Dim>`，组合了时间步等自定义策略时用 `TGameplayFramework<FPolicy>`。增加空间索引时，在清单里声明 `SpatialAccel` 并显式启用 `FSceneFeatureDesc::bSpatialIndex`。后端替换用 `OVERRIDES` 指定目标，参考 [ECS 替换测试](Tests/Integration/GameplayIsolationTests.cmake)和[脚本替换测试](Tests/Integration/ScriptReplacementTests.cpp)。

需要渲染时，用项目 Traits 分别实例化 Gameplay 和 Render 框架。先启动模拟再启动渲染，退出时反向清理。逻辑和渲染之间交接只读快照，接线示例见[渲染框架测试](Tests/Integration/RenderFrameworkTests.cpp)。

## Windows 构建与测试

### 前置依赖
- Visual Studio 2022（C++20 桌面工具集）与 Windows SDK。根工程要求 CMake 3.25+，Windows 下使用 `maho_add_application` 的应用（含 MinimalApp）在[配置打包目标](cmake/MahoPackage.cmake)时要求 3.30+。
- 需要 Vulkan 后端时准备 Vulkan SDK（头文件、验证层与 `shaderc`）。[最小无头示例](Docs/FirstGame.md)可关闭图形依赖。
- [音频](Plugins/Gameplay/Features/AudioFeature/README.md)、[脚本](Plugins/Gameplay/Features/ScriptFeature/README.md)和 [UI](Docs/UI.md) 的默认后端分别使用随仓库提供的 miniaudio 0.11.21、Lua 5.4.7 和 Dear ImGui。源码与许可位于各自 Feature 的 `Private/ThirdParty/`，选用对应实现时按需编译，无需下载这三项依赖。
- 资产流送及离线资源工具的外部依赖由 [cmake/MahoThirdParty.cmake](cmake/MahoThirdParty.cmake) 管理，可复用 `.cache/deps/<name>` 或 `MAHO_DEPS_CACHE_DIR` 指定的本地缓存。

### 构建并运行全量回归

全量回归包含真实窗口用例。要求无头运行时，先用[无窗口回归命令](Docs/FirstGame.md)或[计算专项](Docs/ComputationDeliveryAcceptance.md)。

```powershell
# Development（动态链接 DLL + 验证层 + 诊断宏启用）
cmake --preset windows-development
cmake --build --preset windows-development
ctest --preset windows-development --output-on-failure

# Shipping（静态链接 + 发布优化）
cmake --preset windows-shipping
cmake --build --preset windows-shipping
ctest --preset windows-shipping --output-on-failure
```

### 按宿主裁剪配置

只构建应用时设置 `BUILD_TESTING=OFF`。零插件宿主、仅用 Window、Input 和 UI 的基础应用，以及只选 ECS 和 SpatialAccel 的服务器，都可以在没有 Vulkan SDK、shaderc 或第三方源码缓存的情况下配置。保留桌面测试时可用 `MAHO_TEST_EXTERNAL_PROVIDERS=OFF` 跳过选择外部实现的测试，替代实现、基础应用与无图形玩法测试仍可运行。完整测试保留默认设置。

```powershell
cmake --preset windows-development -B Build/minimal -DBUILD_TESTING=OFF
cmake --build Build/minimal --config Development --target MinimalApp
.\Binaries\Windows\x64\Development\MinimalApp.exe

cmake --preset windows-development -B Build/pruned -DMAHO_TEST_EXTERNAL_PROVIDERS=OFF -DCMAKE_DISABLE_FIND_PACKAGE_Vulkan=ON -DFETCHCONTENT_FULLY_DISCONNECTED=ON
cmake --build Build/pruned --config Development --target MinimalApp MahoPluginUITests MahoGameplayPruned2DTests MahoAssetReplacementTests MahoScriptReplacementTests
ctest --test-dir Build/pruned -C Development -R '^(Build[.]ProviderSelection|E2E[.]BundledResource|Gameplay[.]Pruned2D|Integration[.](UI|AssetReplacement|ScriptReplacement))$' --output-on-failure
```


## 核心文档导航

完整目录按开发任务和验证范围整理在[文档索引](Docs/README.md)。以下为常用入口。

| 文档 | 说明 |
|---|---|
| [AGENTS.md](AGENTS.md) | 冻结范围、R0 强制开发约束与 R1 全局架构原则 |
| [Docs/Modules.md](Docs/Modules.md) | 模块装卸、构建期替换、服务借用凭证与安全停止 |
| [Docs/Async.md](Docs/Async.md) | 帧任务图 `FTaskGraph`、内存读写账本与专用线程 |
| [Docs/UI.md](Docs/UI.md) | 声明式 UI 布局、事件系统与字体图集说明 |
| [Docs/WindowInput.md](Docs/WindowInput.md) / [Docs/WindowSurface.md](Docs/WindowSurface.md) | 窗口呈现表面跨帧保护与输入动作映射 |
| [Gameplay](Plugins/Gameplay/README.md) | ECS、组件、Feature 和可替换后端 |
| [世界后端](Docs/Phase1Reliability.md) | 物理、导航、动画和 AI 的能力与限制 |
| [MaterialX 材质资产](Docs/MaterialX.md) | 从 DCC 图编译成资产包，按 GUID 异步加载和绑定实例 |
| [Shader 参数](Docs/ShaderParameters.md) | 参数声明、材质、附件和 Pass 接入 |
| [RHI](Plugins/Graphics/RHI/README.md) / [RDG](Plugins/Graphics/RDG/README.md) | 设备抽象、图构建、资源生命周期和执行 |
| [Graphics 验收](Docs/GraphicsAcceptance.md) | 图形冻结基线、VertexFactory GPU 回读和测试方法 |
| [Gameplay 验收](Docs/GameplayAcceptance.md) | ECS、框架和全部领域的冻结基线、网格迁移与压测 |
| [Tools/InspectMCP/README.md](Tools/InspectMCP/README.md) | Agent-First 运行时观测与 MCP 桥接指南 |
| [QQ × Codex](Tools/QQCodex/README.md) | Windows 开发机独立工具，检测并启动 Codex、配置 QQ 机器人、转发会话回复与附件 |
