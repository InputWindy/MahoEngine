# MahoEngine (`gameengine` — 模块化 C++20 游戏引擎主干)

`gameengine` 是构建在 `master` 冻结微内核之上的 **MahoEngine 完整模块化游戏引擎主干**。它严格遵循 **“引擎提供纯机制、项目决定数据模型与玩法/渲染策略”** 的设计哲学，核心亮点是**左右对称、零固定阶段、编译期可裁剪的双框架**：`TGameplayFramework` + `TRenderFramework`。

> **分支地图（面向人类开发者与 AI 代理）**
> - **`master`**：已冻结的通用微内核基线（`Engine/Core` + `Engine/Runtime` + `Common` 8 插件 + `Window` + `Input`），不绑定任何游戏引擎概念。
> - **`gameengine`（当前分支）**：**完整模块化游戏引擎主干**——集成图形渲染栈（Vulkan RHI / RDG / ShaderCompiler / Material / `TRenderFramework`）、世界与玩法栈（ECS / SpatialAccel / WorldPartition / SpatialLease / `TGameplayFramework`）、声明式 `UI`、离线与运行时 `Asset` 管线、Agent-First `Inspect` 自省与 MCP 桥接，以及语言无关 `Script` 抽象层（默认 Lua 5.4.7 后端）。
> - **`feat/classic_rts`**：基于本分支构建的**游戏品类模板与扩展分支**——新增运行时 `Audio` 插件、`UIRenderFeature` 图形 UI 绘制后端，以及 2.5D 等距 RTS 模板 `Samples/ClassicRTS`。

---

## 1. 给 AI Coding Agent 的快速地图（Machine-First Quick Index）

接手本分支任务时，请先核对以下边界与架构铁律：

1. **强制规范**：先阅读 [AGENTS.md](AGENTS.md) 的 **R0（第三方库/原生 API 隔离、自研事前审批、异步与卸载规范）** 与 **R1（12 条架构原则）**。
2. **严禁修改冻结区**：`Engine/Core`、`Engine/Runtime`、`Plugins/Common`（除纯头文件 `Math` 外的 8 个模块）、`Plugins/App/Window` 与 `Plugins/App/Input` 均已冻结，禁止扩接口或绕过公共契约。
3. **两大对称编排框架（严禁硬编码阶段枚举或组件类型）**：
   - **Gameplay 侧**：`TGameplayFramework<SpaceDim, GameType>`（[GameplayFramework.h](Plugins/World/GameplayFramework/Public/GameplayFramework/GameplayFramework.h)）通过 `TGameplayTraits` 编译期裁剪不需要的世界插件；业务拆为可插拔 `IGameplayFeature`，按 `GetOrder()` 向 `FTaskSystem` + `FMemoryAccessLedger` 提交任务自动推导并行 DAG。**引擎侧不定义具体 `Transform`/`Scene` ECS 组件**，项目侧参考见 [Samples/SceneReference](Samples/SceneReference/README.md)。
   - **Render 侧**：`TRenderFramework<Profile>`（[RenderFramework.h](Plugins/Graphics/RenderFramework/Public/RenderFramework/RenderFramework.h)）零固定 `ERenderStage`、零内置 Shader；渲染 Pass 拆为可插拔 `IRenderFeature`，通过每帧清空的 `FRenderBlackboard` 交换 RDG 句柄与瞬态数据。
4. **插件三分离与替换**：每个插件分离 **接口目标**（如 `Maho::Script`）、**逻辑模块名**（如 `Script`）与 **默认实现**（如 `MahoScriptLua54`），宿主用 `maho_link_plugins(App ... [OVERRIDES Mod=Target])` 静态装配与替换。
5. **Agent-First 运行时观测**：通过 `Plugins/Inspect` 与 [Tools/InspectMCP](Tools/InspectMCP/README.md) 可在不修改业务代码的前提下查询引擎各子系统快照、任务图关键路径、Chrome Trace 与渲染像素健康指标。
6. **双配置验收标准**：常规提交须在 Windows 上同时通过 `windows-development`（DLL 动态链接）与 `windows-shipping`（静态链接）全量构建与 CTest（当前 **56/56**），Vulkan Validation Errors = 0。

---

## 2. 引擎模块全景图

```text
Maho/ (gameengine)
├── Engine/
│   ├── Core/                        # 冻结：五平台 HAL、FMemory、FModuleManager、FServiceRegistry
│   └── Runtime/                     # 冻结：FEngineBase、Runtime/Async (TaskGraph/Ledger/ThreadedServer/Mailbox/TaskTrace)
├── Plugins/
│   ├── Common/                      # 冻结 8 模块 + 纯头文件 Math (IMath / SpaceTraits)
│   │   └── Log, Paths, Config, VFS, Name, Reflect, Archive, Transaction, Math
│   ├── App/                         # 应用交互层
│   │   ├── Window/                  # 冻结：多窗口与跨帧呈现表面保护
│   │   ├── Input/                   # 冻结：多消费者帧快照与动作映射
│   │   └── UI/                      # 声明式布局、焦点/事件与 MSDF 字体图集（渲染后端可外挂）
│   ├── Graphics/                    # 图形渲染层
│   │   ├── RHI/                     # 后端无关 GPU 契约 + Vulkan 1.1+/1.3 默认实现（含移动端降级链）
│   │   ├── ShaderCompiler/          # GLSL -> SPIR-V 反射与编译（shaderc PRIVATE 隔离）
│   │   ├── RDG/                     # 两阶段编译 RAII Render Dependency Graph（Barrier/Aliasing/AsyncCompute）
│   │   ├── Material/                # 可扩展材质 IR、DDC、ShaderMap 与 PSO 离线烘焙/预热
│   │   └── RenderFramework/         # 无阶段 TRenderFramework + IRenderFeature + FRenderBlackboard
│   ├── World/                       # 世界与玩法机制层（零硬编码组件）
│   │   ├── WorldTypes/              # ESpaceDimType、句柄与基础世界类型
│   │   ├── ECS/                     # Archetype ECS 与类型安全 Query
│   │   ├── SpatialAccel/            # 动态 BVH 空间加速结构与 TSpatialSyncBridge
│   │   ├── SpatialLease/            # 空间区域并发读写租约
│   │   ├── WorldPartition/          # 大世界单元流送状态机与 FPartitionStreamingBridge
│   │   ├── GameplayFramework/       # 无阶段 TGameplayFramework + IGameplayFeature + 自动 DAG
│   │   └── Physics, Animation, Navigation, AI  # 公共机制接口预留（供项目或后续实现接入）
│   ├── Asset/                       # 运行时异步资产流送与 .masset/.mpak 载入（LZ4 PRIVATE 隔离）
│   ├── Script/                      # 语言无关脚本抽象层（IScriptRuntime / IScriptVM / IReflect 桥接）
│   │   └── Backends/Lua54/          # 默认后端：Lua 5.4.7（FMemory 接管、严格沙箱、VFS require、热重载）
│   └── Inspect/                     # Agent-First 全引擎状态自省、性能剖析、像素体检与 Live IPC
├── Tools/
│   ├── AssetCompiler/               # 单阶段离线资产编译器（Mesh/Texture BC7&ASTC/Audio/DataAsset -> .masset/.mpak）
│   └── InspectMCP/                  # 连接 Plugins/Inspect Live IPC 的薄 MCP 服务桥接
├── Samples/
│   ├── MinimalApp/                  # 零插件最小底座示例与五端打包回归
│   └── SceneReference/              # 项目侧自定义 Scene/Transform/Hierarchy ECS 插件参考示例
└── Tests/                           # 单元测试、跨模块集成/替换契约测试与 E2E 测试（56 项）
```

---

## 3. 快速构建与测试（Windows）

### 前置依赖
- Visual Studio 2022（C++20 桌面工具集）+ Windows SDK + CMake 3.25+
- Vulkan SDK（提供 Vulkan 头文件、验证层与 `shaderc`）
- 第三方依赖通过 [cmake/MahoThirdParty.cmake](cmake/MahoThirdParty.cmake) 自动管理（若存在 `.cache/deps/<name>` 将自动离线复用，无需联网）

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

---

## 4. 如何基于 `gameengine` 组装游戏

### 4.1 声明游戏宿主与插件清单

在 `CMakeLists.txt` 中只选用你需要的插件（未选用的模块零运行时开销）：

```cmake
maho_add_application(NAME MyGame SOURCES Main.cpp)
target_link_libraries(MyGame PRIVATE
    Maho::Runtime Maho::Log Maho::VFS Maho::Reflect
    Maho::Window Maho::Input Maho::UI
    Maho::GameplayFramework Maho::RenderFramework Maho::Script)

# 静态确定插件集合；可用 OVERRIDES 替换任意后端（如把 Lua54 换成自研 Python/JS/C# 后端）
maho_link_plugins(MyGame
    Log Paths Config VFS Reflect
    Window Input UI
    ShaderCompiler RHI RDG
    ECS SpatialAccel Script)
```

### 4.2 特化对称的 Gameplay 与 Render 框架

项目无需修改任何引擎头文件，只需特化 Traits 并挂载自己的 `IGameplayFeature` 与 `IRenderFeature`：

```cpp
// 1. 编译期裁剪的 Gameplay 框架（按 FMemoryAccessLedger 自动推导并行 DAG）
using FMyGameplay = Maho::TGameplayFramework<Maho::ESpaceDimType::Space2D, EMyGameType::Action>;
// 2. 零固定阶段的 Render 框架（Feature 间通过 FRenderBlackboard 交换 RDG 纹理句柄）
using FMyRender   = Maho::TRenderFramework<EMyRenderProfile::Forward2D>;
```

- 项目侧组件定义与空间/流送桥接参考：[Samples/SceneReference](Samples/SceneReference/README.md)
- 无阶段编排与编译期裁剪测试示例：[GameplayPruned2DTests.cpp](Tests/Integration/GameplayPruned2DTests.cpp)、[RenderFrameworkTests.cpp](Tests/Integration/RenderFrameworkTests.cpp)

### 4.3 接入语言无关脚本层（默认 Lua 5.4.7）

```cpp
if (auto Script = Maho::GetScriptRuntime())
{
    Maho::FScriptVMDesc Desc;
    Desc.SandboxMode            = Maho::EScriptSandboxMode::Strict;
    Desc.MaxMemoryBytes         = 4u * 1024u * 1024u; // 由 FMemory 硬限流
    Desc.MaxInstructionsPerCall = 100000u;            // 防死循环
    auto Vm = Script->CreateVM(Desc);
    // 支持 VFS require、ReloadModule 热重载、宿主 C++ 函数与 IReflectRegistry 实时结构体代理
}
```

如需在未来切换为 Python、JavaScript 或 C# 后端，只需实现 `Maho::IScriptRuntime` / `Maho::IScriptVM` 并通过 `OVERRIDES Script=<YourBackendTarget>` 替换即可，详见 [ScriptReplacementTests.cpp](Tests/Integration/ScriptReplacementTests.cpp)。

---

## 5. 当前已知缺口与扩展方向

- **运行时音频与图形 UI 绘制后端**：已在 `feat/classic_rts` 分支中实现（`Plugins/Audio` 与 `Plugins/Graphics/UIRenderFeature`），验证成熟后合入主干。
- **World 四大策略接口**：`Physics`、`Animation`、`Navigation`、`AI` 当前为公共契约头文件预留，便于不同品类按需接入或替换默认实现。
- **移动端与 macOS 渲染后端**：当前 RHI 默认实现为 Vulkan 1.1+/1.3（覆盖 Windows / Linux / Android，含移动端三级降级链）；macOS / iOS 后续可扩展 Metal RHI 后端。

---

## 6. 核心文档导航

| 文档 | 说明 |
|---|---|
| [AGENTS.md](AGENTS.md) | 冻结范围、R0 强制开发约束与 R1 全局架构原则 |
| [Docs/Modules.md](Docs/Modules.md) | 模块装卸、构建期替换、服务借用凭证与安全停止 |
| [Docs/Async.md](Docs/Async.md) | 帧任务图 `FTaskGraph`、内存读写账本与专用线程 |
| [Docs/UI.md](Docs/UI.md) | 声明式 UI 布局、事件系统与字体图集说明 |
| [Docs/WindowInput.md](Docs/WindowInput.md) / [Docs/WindowSurface.md](Docs/WindowSurface.md) | 窗口呈现表面跨帧保护与输入动作映射 |
| [Samples/SceneReference/README.md](Samples/SceneReference/README.md) | 项目侧 ECS 组件与 Scene 插件参考写法 |
| [Tools/InspectMCP/README.md](Tools/InspectMCP/README.md) | Agent-First 运行时观测与 MCP 桥接指南 |
