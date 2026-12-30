# MahoEngine · classicRTS

本分支提供 [ClassicRTS 即时战略示例](Samples/ClassicRTS/README.md)。在仓库根目录运行 `./Samples/ClassicRTS/Build.ps1 -Verify` 可构建并运行两局无头模拟。图形遭遇战使用本地数据包，接入方式见示例说明。

`gameengine` 是通用 C++20 游戏引擎的开发基线。这里维护跨项目插件、框架、公共样例和契约测试。具体游戏的宿主、资产和项目特化留在各自的模板分支。

引擎架构已冻结，见[基线与验收范围](Docs/ArchitectureBaseline.md)。新增游戏功能默认在项目内通过已有契约扩展。开发前阅读 [AGENTS.md](AGENTS.md) 中的 Agent 开发范式、冻结范围和 R0、R1。宿主继承 `FEngineBase`，由框架统一管理插件生命周期。应用在构建时选择实现，消费方只链接公共接口。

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
| 渲染 | [TRenderFramework](Plugins/Graphics/RenderFramework/Public/RenderFramework/RenderFramework.h) 组合绘制特性，参考 [PC 2D 和 3D 前向样例](Samples/GraphicsPC/README.md) |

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
    TGameplayFramework<Dim> Game;
    auto* Scene = Game.AddFeature<TSceneFeature<Dim>>();
    if (!Scene || !Game.Initialize()) { return false; }
    return Game.Tick({}) == EGameplayTickResult::Success;
}
```

在宿主启动插件后调用上述函数。增加空间索引时，在清单里声明 `SpatialAccel` 并显式启用 `FSceneFeatureDesc::bSpatialIndex`。后端替换用 `OVERRIDES` 指定目标，参考 [ECS 替换测试](Tests/Integration/GameplayIsolationTests.cmake)和[脚本替换测试](Tests/Integration/ScriptReplacementTests.cpp)。

需要渲染时，用项目 Traits 分别实例化 Gameplay 和 Render 框架。先启动模拟再启动渲染，退出时反向清理。逻辑和渲染之间交接只读快照，接线示例见[渲染框架测试](Tests/Integration/RenderFrameworkTests.cpp)。

## Windows 构建与测试

### 前置依赖
- Visual Studio 2022（C++20 桌面工具集）+ Windows SDK + CMake 3.25+
- Vulkan SDK（提供 Vulkan 头文件、验证层与 `shaderc`）
- [音频](Plugins/Gameplay/Features/AudioFeature/README.md)、[脚本](Plugins/Gameplay/Features/ScriptFeature/README.md)和 [UI](Docs/UI.md) 的默认后端分别使用随仓库提供的 miniaudio 0.11.21、Lua 5.4.7 和 Dear ImGui。源码与许可位于各自 Feature 的 `Private/ThirdParty/`，选用对应实现时按需编译，无需下载这三项依赖。
- 资产流送及离线资源工具的外部依赖由 [cmake/MahoThirdParty.cmake](cmake/MahoThirdParty.cmake) 管理，可复用 `.cache/deps/<name>` 或 `MAHO_DEPS_CACHE_DIR` 指定的本地缓存。

### 构建并运行全量回归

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
