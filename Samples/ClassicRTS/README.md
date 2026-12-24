# ClassicRTS — 经典等距 RTS 游戏类型模板

`Samples/ClassicRTS` 是 Maho 引擎的第一个**完整游戏类型模板**，展示如何在零修改引擎头文件的前提下，左右对称地特化 `TGameplayFramework` 与 `TRenderFramework`，并串联 `Window`、`Input`、`UI`、`UIRenderFeature` 与 `Audio` 跑通一个可交互的 2.5D 等距 RTS 脚手架。

## 架构特化一览

| 维度 | 特化类型 | 编译期裁剪 / 启用插件 |
|---|---|---|
| **Gameplay** | `TGameplayFramework<ESpaceDimType::Space2_5D, ERTSGameType::ClassicRTS>` | 仅启用 `ECS + SpatialAccel + 30 Hz FixedStep`；`WorldPartition / SpatialLease / Physics / Navigation / AI / Animation` 全部编译期裁剪 |
| **Render** | `TRenderFramework<ERTSRenderProfile::IsometricRTS>` | 仅启用 `RHI + RDG + ShaderCompiler + WindowSurface`；无深度缓冲、无 `Material` 开销 |
| **UI 渲染** | `Plugins/Graphics/UIRenderFeature` | 外部挂载 `IRenderFeature`（Order 900），读取 `FRenderBlackboard["SceneColor"]` 绘制侧边栏与 MSDF 文本并回传点击事件 |
| **音频** | `Plugins/Audio` | 多总线混音（`Master / BGM / Voice / SFX / UI`）+ 2D 空间衰减 + `miniaudio` 扬声器输出（无设备时自动回退 Null 混音器） |

## 模块组织

- [Source/RTSTypes.h](Source/RTSTypes.h)：项目侧 `ERTSGameType` / `ERTSRenderProfile`、`TGameplayTraits` / `TRenderTraits` 特化、ECS 组件定义、2:1 等距投影与只读帧提取数据包 `FRTSRenderPacket`。
- [Source/RTSGameplayFeatures.h](Source/RTSGameplayFeatures.h)：5 个可插拔 `IGameplayFeature`（地图与建造队列、选择与指令、固定步长移动/采矿/BVH 同步、战斗与战争迷雾、帧快照提取）。
- [Source/RTSRenderFeatures.h](Source/RTSRenderFeatures.h)：2 个可插拔 `IRenderFeature`（等距地表/迷雾/阵营换色单位/弹道/框选叠加 + Swapchain 呈现移交），与引擎侧 `UIRenderFeature` 通过 `FRenderBlackboard` 协作。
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
