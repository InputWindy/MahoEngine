# ClassicRTS — 经典等距 RTS 游戏类型模板

`Samples/ClassicRTS` 是 Maho 引擎的第一个**完整游戏类型模板**，展示如何在零修改引擎头文件的前提下，左右对称地特化 `TGameplayFramework` 与 `TRenderFramework`，并串联 `Window`、`Input`、`UI`、`UIRenderFeature`、`Audio` 与 `Script` 构建现代化的 2.5D 等距 RTS 架构。

## 目标五层解耦架构（Serial-First ECS + World-Scoped 懒加载模块 + 数据/脚本隔离）

![Maho 现代化 ClassicRTS 分层架构图](Docs/architecture-layers.png)

> **核心设计原则（面向人类与 AI 协作开发）**
> 1. **Layer 5 → Layer 4（数据与脚本不直写世界内存）**：静态配置（单位/建筑/地形通行矩阵/三层战斗模板链 `Weapon → Projectile + Warhead[Verses]`）加载期烘焙为稠密 `uint16` 句柄只读 Catalog；`Plugins/Script`（Lua 5.4.7 沙箱）关卡脚本只订阅事件总线，所有修改世界的意图统一以标准 `FRTSCommand` 注入 Layer 4，与玩家输入、遭遇战 AI、录像回放、Inspect MCP 平权。
> 2. **Layer 3（Serial-First 16 KB SoA ECS 确定性主模拟）**：固定 `30 Hz` 步长，全部无阶段 `IGameplayFeature` 按 `Order` 升序直接串行 `Query().ForEach(...)`——**零线程池微任务调度开销、零锁、天然 100% 确定性**；依赖**动静分离 Archetype**（建筑不挂移动/寻路组件）+ `WithChanged<T>` 稀疏过滤 + `FLifecycleEventRing` 增量 Tombstone + `Fat-AABB` 动态 BVH 控制复杂度；仅在毫秒级重算岛（大地图批量 FlowField/HPA* 或高分辨率迷雾）实测超标时才按需下放 `FWorkerPool`。
> 3. **Layer 3 状态归属（World-Scoped 懒加载项目模块，严禁 `static` 全局单例）**：所有对局级状态（`IMapGridModule` / `IFogShroudModule` / `IFactionEconomyModule` / `IAIDirectorModule` / `ISimEventBusModule`）均拆为独立的项目模块，向 `TGameplayFramework` 作用域容器注册工厂（`RegisterLazy<T>()`）；**首次 `Require<T>()` 时按需懒加载构造**（未启用的模式零内存、零构造开销），并在 `TGameplayFramework::Shutdown()` 时**先逆序卸载 `IGameplayFeature`、再按创建逆序销毁全部已激活模块**，彻底避免生命周期脱离 `GameplayFramework` 或多 World / 重开对局状态污染。
> 4. **Layer 3 → Layer 2（单向只读 Sim / Render 物理隔离）**：模拟层尾部仅导出只读 `Prev/Curr FRTSRenderSnapshot`（供 `60–240 Hz` 渲染端插值）与 `FSimEventRing`（驱动 `Plugins/Audio` 总线/EVA 排队、小地图预警与 HUD），无头模式可整层剥离实现高倍速仿真与回放校验。
> 5. **Layer 1（Maho R0/R1 可替换底座）**：所有引擎插件仅通过公共接口与逻辑模块名依赖，支持构建期 `OVERRIDES` 整机替换。

> **实现进度说明（M2 Phase 1 已落地）**：
> - **Layer 5（Lua 5.4.7 只读 Catalog 烘焙）**：`Data/*.lua`（`factions.lua` / `terrain.lua` / `warheads.lua` / `projectiles.lua` / `weapons.lua` / `buildings.lua` / `units.lua`）在加载期经严格沙箱 `Plugins/Script` 校验并烘焙为稠密 `uint16_t` 句柄只读表（[RTSCatalog.h](Source/RTSCatalog.h)），运行时零脚本开销、零字符串哈希。
> - **Layer 4（统一指令闸门 `FCommandStream`）**：玩家输入、AI、脚本与回放均通过标准 `FRTSCommand` 注入 `ICommandStreamModule`（[RTSCommandStream.h](Source/RTSCommandStream.h)），提供 `WhatAction` 上下文动作解析与指令录制日志。
> - **Layer 3（5 个 World-Scoped 懒加载模块 + 动静分离 POD ECS + 三层战斗链）**：零 `static` 全局单例，拆分 `IMapGridModule` / `IFogShroudModule` / `IFactionEconomyModule` / `ISimEventBusModule` / `IAIDirectorModule`（[RTSSubmodules.h](Source/RTSSubmodules.h)）；静态建筑与移动单位严格动静分离以发挥 `TSpatialSyncBridge` 稀疏同步；实现 `Weapon → Projectile（Hitscan/Ballistic/Missile/Beam）→ Warhead[Verses]`、溅射衰减、独立炮塔转向、星级晋升与 Order 60 确定性 ECB 冲刷。
> - 后续演进（M3–M4）：A*/FlowField 寻路与连续避障、建造选址预览、雷达小地图、数据驱动遭遇战 AI、双帧渲染插值与确定性回放校验。

## 当前已落地架构特化一览

| 维度 | 特化类型 | 编译期裁剪 / 启用插件 |
|---|---|---|
| **Gameplay** | `TGameplayFramework<ESpaceDimType::Space2_5D, ERTSGameType::ClassicRTS>` | 仅启用 `ECS + SpatialAccel + 30 Hz FixedStep` + World-Scoped 懒加载模块；`WorldPartition / SpatialLease / Physics / Navigation / AI / Animation` 全部编译期裁剪 |
| **Render** | `TRenderFramework<ERTSRenderProfile::IsometricRTS>` | 仅启用 `RHI + RDG + ShaderCompiler + WindowSurface`；无深度缓冲、无 `Material` 开销 |
| **数据与脚本** | `Plugins/Script`（Lua 5.4.7 默认后端） | 严格沙箱加载 `Data/*.lua` 烘焙只读 Catalog（支持 VFS 与构建目录分发），烘焙完成后即销毁临时 VM |
| **UI 渲染** | `Plugins/Graphics/UIRenderFeature` | 外部挂载 `IRenderFeature`（Order 900），读取 `FRenderBlackboard["SceneColor"]` 绘制侧边栏与 MSDF 文本并回传点击事件 |
| **音频** | `Plugins/Audio` | 多总线混音（`Master / BGM / Voice / SFX / UI`）+ 2D 空间衰减 + `miniaudio` 扬声器输出（无设备时自动回退 Null 混音器） |

## 模块组织

- [Data/](Data/)：Layer 5 Lua 5.4.7 静态配置表（`factions.lua` / `terrain.lua` / `warheads.lua` / `projectiles.lua` / `weapons.lua` / `buildings.lua` / `units.lua`）。
- [Source/RTSTypes.h](Source/RTSTypes.h)：项目侧 `ERTSGameType` / `ERTSRenderProfile`、`TGameplayTraits` / `TRenderTraits` 特化、稠密句柄与 16 个纯 POD 动静分离 ECS 组件（`CComponent`）、2:1 等距投影与只读帧提取数据包 `FRTSRenderPacket`。
- [Source/RTSCatalog.h](Source/RTSCatalog.h)：`IRTSCatalogModule` 与 `FRTSLuaCatalogModule`（Lua 5.4.7 沙箱加载、跨表引用校验与稠密 `uint16_t` 烘焙）。
- [Source/RTSSubmodules.h](Source/RTSSubmodules.h)：5 个 World-Scoped 懒加载对局模块（`IMapGridModule` / `IFogShroudModule` / `IFactionEconomyModule` / `ISimEventBusModule` / `IAIDirectorModule`）。
- [Source/RTSCommandStream.h](Source/RTSCommandStream.h)：Layer 4 统一指令闸门 `FRTSCommand`、`ICommandStreamModule` 与 `ResolveWhatAction` 上下文动作解析器。
- [Source/RTSGameplayFeatures.h](Source/RTSGameplayFeatures.h)：6 个可插拔 Serial-First `IGameplayFeature`（Order 5 世界引导与经济生产 / Order 10 指令摄入 / Order 30 移动采矿与稀疏 BVH 同步 / Order 50 三层战斗链与星级晋升 / Order 60 确定性 ECB 冲刷与战争迷雾 / Order 90 只读帧快照提取）。
- [Source/RTSRenderFeatures.h](Source/RTSRenderFeatures.h)：2 个可插拔 `IRenderFeature`（等距地表/迷雾/阵营换色单位/独立炮塔/星级徽章/弹道/框选叠加 + Swapchain 呈现移交），与引擎侧 `UIRenderFeature` 通过 `FRenderBlackboard` 协作。
- [Source/RTSHudAndAudio.h](Source/RTSHudAndAudio.h)：声明式右侧指挥侧边栏（金钱、电力条、建造按钮与进度条）以及程序化战术音效库。
- [Source/Main.cpp](Source/Main.cpp)：应用入口，支持实时窗口交互与 `--headless-frames N` 无头自动验证模式。

## 运行方式

```powershell
# 交互式窗口模式
.\Binaries\Windows\x64\Development\ClassicRTS.exe

# 无头自动冒烟验收（运行 15 帧仿真 + RDG 渲染 + UI 排版绘制 + Audio 混音）
.\Binaries\Windows\x64\Development\ClassicRTS.exe --headless-frames 15
```

默认操控：左键点选/框选单位，右键下达编队移动指令，`WASD`/方向键平移视角，滚轮缩放，`1–4` 或右侧边栏按钮建造电力厂/步兵/坦克/矿车，`ESC` 退出。
