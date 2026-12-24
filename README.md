# MahoEngine (`feat/classic_rts` — ClassicRTS 游戏模板与音画交互扩展分支)

`feat/classic_rts` 是构建在最新 `gameengine` 主干之上的 **MahoEngine 第一款完整可交互游戏品类模板分支**。它在零修改引擎冻结底座与核心框架头文件的前提下，串联起 **`Window` + `Input` + `UI` + `UIRenderFeature` + `Audio` + `Script` + `TGameplayFramework` + `TRenderFramework`** 整条游戏运行链路，交付了可玩的 **2.5D 等距 RTS 样板工程 `Samples/ClassicRTS`**。

> **分支地图（面向人类开发者与 AI 代理）**
> - **`master`**：已冻结的通用微内核基线（`Engine/Core` + `Engine/Runtime` + `Common` 8 插件 + `Window` + `Input`）。
> - **`gameengine`**：完整模块化游戏引擎主干（RHI/RDG/Material/`TRenderFramework`、ECS/SpatialAccel/WorldPartition/`TGameplayFramework`、`UI`、`Asset`、`Inspect`、语言无关 `Script` + Lua 5.4.7 默认后端）。
> - **`feat/classic_rts`（当前分支）**：在 `gameengine` 之上新增：
>   1. **运行时音频插件 `Plugins/Audio`**（多总线混音、2D 空间衰减、`.masset` `AudioClip`、`miniaudio` 私有隔离 + 无设备 Null 回退）；
>   2. **图形 UI 渲染插件 `Plugins/Graphics/UIRenderFeature`**（补齐 `Plugins/App/UI` 绘制后端，标准 `IRenderFeature` 叠加 MSDF 文本与控件并回传点击事件）；
>   3. **2.5D 等距 RTS 游戏模板 `Samples/ClassicRTS`**（双对称框架零侵入特化样板）；
>   4. **目录收拢**：将原 `Samples/SceneReference` 收进 `Samples/MinimalApp/SceneReference`（保持 `Maho::SceneReference` 别名与 `MinimalApp` 零插件契约不变）。

---

## 1. 给 AI Coding Agent 的快速地图（Machine-First Quick Index）

如果你是继续在 `feat/classic_rts` 上扩展 ClassicRTS 玩法或复用本模板结构的 AI 代理，请先掌握以下定位：

1. **硬性规范**：先阅读 [AGENTS.md](AGENTS.md) 的 **R0（原生/第三方库隔离、自研审批、线程与停止规范）** 与 **R1（12 条架构原则）**；严禁改动已冻结的 `Engine/Core`、`Engine/Runtime`、`Plugins/Common`、`Plugins/App/Window` 与 `Plugins/App/Input`。
2. **模板扩展铁律**：
   - `Samples/ClassicRTS` 必须**保持干净、自包含、开源可分发**（不绑定任何第三方版权资产）；所有业务 ECS 组件、玩法规则与等距渲染 Pass 均留在 `Samples/ClassicRTS/Source/` 下，不得污染引擎头文件。
   - 仿真与渲染通过只读快照 `FRTSRenderPacket`（经 `FRenderFrameParams::UserFrameData` 传递）彻底隔离；所有玩法逻辑写在 `IGameplayFeature` 的固定步长 `30 Hz` 仿真里，渲染 Pass 写在 `IRenderFeature` 中并通过 `FRenderBlackboard["SceneColor"]` 与引擎侧 `UIRenderFeature` 协作。
3. **本分支核心入口文件**：
   - 双框架特化与数据模型：[Samples/ClassicRTS/Source/RTSTypes.h](Samples/ClassicRTS/Source/RTSTypes.h)
   - 5 个 RTS 玩法 Feature：[Samples/ClassicRTS/Source/RTSGameplayFeatures.h](Samples/ClassicRTS/Source/RTSGameplayFeatures.h)
   - 2 个等距渲染 Feature：[Samples/ClassicRTS/Source/RTSRenderFeatures.h](Samples/ClassicRTS/Source/RTSRenderFeatures.h)
   - 侧边栏 HUD 与程序化音效：[Samples/ClassicRTS/Source/RTSHudAndAudio.h](Samples/ClassicRTS/Source/RTSHudAndAudio.h)
   - 宿主入口（窗口 + 无头模式）：[Samples/ClassicRTS/Source/Main.cpp](Samples/ClassicRTS/Source/Main.cpp)
   - 运行时音频契约：[Plugins/Audio/Public/Audio/IAudio.h](Plugins/Audio/Public/Audio/IAudio.h)
   - 图形 UI 绘制契约：[Plugins/Graphics/UIRenderFeature/Public/UIRenderFeature/IUIRenderFeature.h](Plugins/Graphics/UIRenderFeature/Public/UIRenderFeature/IUIRenderFeature.h)
   - 脚本扩展能力（已从 `gameengine` 继承）：[Plugins/Script/Public/Script/IScript.h](Plugins/Script/Public/Script/IScript.h)
4. **验收命令**：每次改完必须在 Windows 上验证 `windows-development` 与 `windows-shipping` 全量构建 + CTest（当前 **59/59**，含 `Integration.Audio`、`Integration.UIRenderFeature`、`Integration.Script`、`Integration.ScriptReplacement`、`E2E.ClassicRTS.Headless`），并可执行 `ClassicRTS.exe --max-frames 5` 验证真机窗口 Vulkan 呈现无报错。

---

## 2. 本分支增量目录结构

```text
Maho/ (feat/classic_rts)
├── Plugins/
│   ├── Audio/                       # [新增] 运行时音频插件（Audio 逻辑模块，miniaudio PRIVATE 隔离）
│   ├── Graphics/
│   │   └── UIRenderFeature/         # [新增] 通用图形 UI 绘制后端（IUIFeatureService + IRenderFeature + MSDF）
│   └── Script/                      # [继承自 gameengine] 语言无关脚本抽象层 + Lua 5.4.7 默认后端
├── Samples/
│   ├── MinimalApp/                  # 零插件最小示例（内收 SceneReference/ 参考插件）
│   └── ClassicRTS/                  # [新增] 2.5D 等距 RTS 游戏类型模板
│       ├── CMakeLists.txt
│       ├── README.md                # ClassicRTS 架构与操控详述
│       └── Source/
│           ├── RTSTypes.h           # TGameplayFramework / TRenderFramework 特化、ECS 组件、2:1 等距投影
│           ├── RTSGameplayFeatures.h# 地图/电力/建造队列、框选指令、移动/采矿/BVH、战斗/迷雾、帧提取
│           ├── RTSRenderFeatures.h  # 等距地表/迷雾/阵营换色单位/弹道/框选叠加 + Swapchain 呈现
│           ├── RTSHudAndAudio.h     # 声明式右侧指挥侧边栏 HUD + 程序化战术音效
│           └── Main.cpp             # 交互窗口模式 & --headless-frames / --max-frames 验证模式
└── Tests/
    ├── Integration/
    │   ├── AudioTests.cpp           # [新增] 多总线混音、2D 衰减、抢占与 .masset AudioClip 测试
    │   └── UIRenderFeatureTests.cpp # [新增] UI 排版绘制、MSDF 图集、GPU 像素回读与点击命中测试
    └── E2E/CMakeLists.txt           # [新增] E2E.ClassicRTS.Headless 无头全链路回归
```

---

## 3. 快速构建、试玩与无头验证（Windows）

### 构建与全量测试

```powershell
# Development（动态链接 DLL）
cmake --preset windows-development
cmake --build --preset windows-development
ctest --preset windows-development --output-on-failure

# Shipping（静态链接）
cmake --preset windows-shipping
cmake --build --preset windows-shipping
ctest --preset windows-shipping --output-on-failure
```

### 运行 ClassicRTS

```powershell
# 1. 启动交互式 1280x720 Vulkan 窗口体验
.\Binaries\Windows\x64\Development\ClassicRTS.exe

# 2. 真机窗口呈现短帧冒烟（渲染 5 帧后退出）
.\Binaries\Windows\x64\Development\ClassicRTS.exe --max-frames 5

# 3. 无头全链路自动化验收（15 帧仿真 + RDG 渲染 + UI 排版绘制 + Audio 混音，零 Vulkan 验证错误）
.\Binaries\Windows\x64\Development\ClassicRTS.exe --headless-frames 15
```

### 默认操控说明

| 输入 | 操作 |
|---|---|
| 鼠标左键单击 / 拖拽 | 点选或框选己方单位 |
| 鼠标右键 | 对选中单位下达编队移动指令 |
| `W / A / S / D` 或方向键 | 平移等距相机视角 |
| 鼠标滚轮 | 缩放视野 |
| `1` – `4` 或右侧边栏按钮 | 流式扣款建造电厂 / 步兵 / 坦克 / 矿车 |
| `ESC` | 退出程序 |

---

## 4. ClassicRTS 双对称框架特化一览

| 层次 | 特化与挂载 | 说明 |
|---|---|---|
| **Gameplay** | `TGameplayFramework<ESpaceDimType::Space2_5D, ERTSGameType::ClassicRTS>` | 仅启用 `ECS + SpatialAccel + 30 Hz FixedStep`，编译期零开销裁剪 `WorldPartition / Physics / Navigation / AI / Animation` |
| **Render** | `TRenderFramework<ERTSRenderProfile::IsometricRTS>` | 仅启用 `RHI + RDG + ShaderCompiler + WindowSurface`，无深度缓冲 2.5D 画家序渲染 |
| **UI 叠加** | `Plugins/Graphics/UIRenderFeature`（Order `900`） | 读取 `FRenderBlackboard["SceneColor"]` 绘制右侧指挥侧边栏与 MSDF 字体并处理鼠标点击 |
| **音频输出** | `Plugins/Audio`（`IAudioService`） | 选中/移动/建造/开火程序化战术音效，多总线混音，无声卡自动回退 Null 混音器 |

---

## 5. 文档导航

| 文档 | 说明 |
|---|---|
| [Samples/ClassicRTS/README.md](Samples/ClassicRTS/README.md) | ClassicRTS 模板模块组织与运行细节 |
| [Samples/MinimalApp/SceneReference/README.md](Samples/MinimalApp/SceneReference/README.md) | 收拢后的项目侧参考 Scene 插件说明 |
| [AGENTS.md](AGENTS.md) | 冻结范围、R0 强制开发约束与 R1 全局架构原则 |
| [Docs/Modules.md](Docs/Modules.md) / [Docs/Async.md](Docs/Async.md) | 模块装卸替换协议与异步 DAG 调度文档 |
| [Docs/UI.md](Docs/UI.md) | 声明式 UI 布局与 MSDF 字体图集架构 |
