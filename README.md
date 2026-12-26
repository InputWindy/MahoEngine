# MahoEngine · OpenWorld 与 ClassicRTS 模板

`OpenWorld` 从 `phase1/rdg-integration` 建立。[OpenWorld](Samples/OpenWorld/README.md) 由同一宿主驱动三维开放世界模拟和 `GPUDriven` 渲染框架。当前只推进一次空模拟并提交离屏空图。模板与 ClassicRTS 分开构建。

`feat/classic_rts` 在 `gameengine` 基础上提供运行时音频、UI 绘制和 [ClassicRTS 文件读取示例](Samples/ClassicRTS/README.md)。示例当前没有可玩的对局。

> **分支地图（面向人类开发者与 AI 代理）**
> - **`master`**：已冻结的通用微内核基线（`Engine/Core` + `Engine/Runtime` + `Common` 8 插件 + `Window` + `Input`）。
> - **`gameengine`**：完整模块化游戏引擎主干（RHI/RDG/Material/`TRenderFramework`、ECS/SpatialAccel/WorldPartition/`TGameplayFramework`、`UI`、`Asset`、`Inspect`、语言无关 `Script` + Lua 5.4.7 默认后端）。
> - **`feat/classic_rts`** 在 `gameengine` 之上新增以下内容。
>   1. **运行时音频插件 `Plugins/Gameplay/Features/AudioFeature/Backends`**（多总线混音、2D 空间衰减、`.masset` `AudioClip`、`miniaudio` 私有隔离 + 无设备 Null 回退）；
>   2. **图形 UI 渲染插件 `Plugins/Graphics/UIRenderFeature`**（消费声明式 UI 生成的只读绘制包，输入与交互由 UI 的默认 ImGui 实现处理）；
>   3. **`Samples/ClassicRTS`** 的最小宿主、地图和配置解析、资源格式解码。
> - **`OpenWorld`** 将 Gameplay 框架、ECS、预设组件与可选 Feature 集中到 [Plugins/Gameplay](Plugins/Gameplay/README.md)。

---

## 1. 开发入口

1. **硬性规范**：先阅读 [AGENTS.md](AGENTS.md) 的 **R0（原生/第三方库隔离、自研审批、线程与停止规范）** 与 **R1（12 条架构原则）**；严禁改动已冻结的 `Engine/Core`、`Engine/Runtime`、`Plugins/Common`、`Plugins/App/Window` 与 `Plugins/App/Input`。
2. **ClassicRTS** 将项目代码留在样本目录内，不将商业游戏资产放入仓库。宿主无游戏插件，不执行模拟、AI、渲染或音频播放。
3. **本分支核心入口文件**
   - [宿主](Samples/ClassicRTS/Source/Main.cpp)、[配置与地图](Samples/ClassicRTS/Source/RA2Data/)、[资源解码](Samples/ClassicRTS/Source/RA2Assets/README.md)
   - 运行时音频契约：[Plugins/Gameplay/Features/AudioFeature/Backends/Public/Audio/IAudio.h](Plugins/Gameplay/Features/AudioFeature/Backends/Public/Audio/IAudio.h)
   - 图形 UI 绘制契约：[Plugins/Graphics/UIRenderFeature/Public/UIRenderFeature/IUIRenderFeature.h](Plugins/Graphics/UIRenderFeature/Public/UIRenderFeature/IUIRenderFeature.h)
   - 脚本扩展能力（已从 `gameengine` 继承）：[Plugins/Gameplay/Features/ScriptFeature/Backends/Public/Script/IScript.h](Plugins/Gameplay/Features/ScriptFeature/Backends/Public/Script/IScript.h)
4. **验收** 在 Windows 上分别构建 `windows-development` 和 `windows-shipping` 并运行 CTest。ClassicRTS 的测试范围是文件读取与启动行为。

---

## 2. 本分支增量目录结构

```text
Maho/ (OpenWorld)
├── Plugins/
│   ├── Gameplay/
│   │   ├── ECS/                     # 独立的实体存储和查询插件
│   │   ├── GameplayFramework/       # 世界生命周期与 Feature 编排
│   │   ├── Components/              # 可独立引用的值类型
│   │   └── Features/                # 每个领域的行为和 Backends/
│   └── Graphics/
│       └── UIRenderFeature/         # 通用 UI 绘制特性，支持多图与多采样目标
├── Samples/
│   ├── OpenWorld/                   # 3D 模拟和 GPUDriven 框架宿主
│   ├── MinimalApp/                  # 零插件最小示例
│   └── ClassicRTS/                  # 最小宿主与纯文件读取
│       ├── CMakeLists.txt
│       ├── README.md
│       └── Source/
│           ├── RA2Data/             # INI、CSF、地图记录及 AI 数据表
│           ├── RA2Assets/           # 文件解码与离线检查
│           └── Main.cpp             # 宿主入口
└── Tests/
    ├── Integration/
    │   ├── AudioTests.cpp           # [新增] 多总线混音、2D 衰减、抢占与 .masset AudioClip 测试
    │   ├── UIRenderFeatureTests.cpp # 图集版本、多图复用、GPU 像素回读与多采样测试
    │   └── ClassicRTSFormatsTests.cpp
    └── E2E/ClassicRTSBaseline.cmake # 验证宿主退出码和旧模式参数
```

---

## 3. Windows 构建与测试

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

公共接口始终可用。配置时，任一宿主的 `maho_link_plugins` 清单选中默认实现才会查找对应依赖。`OVERRIDES` 仅选择替代实现时跳过原实现。默认 RHI 需要 Vulkan，默认 ShaderCompiler 需要 Vulkan SDK 和目标平台 shaderc，Asset、Audio、Script 分别需要 LZ4、miniaudio、Lua。缺少选定实现所需的依赖会使配置失败。Linux 上 Core HAL 仍需要系统 X11、Xi 和 XRandR。

离线工具独立控制。`MAHO_BUILD_ASSET_COMPILER=AUTO` 仅在桌面完整测试时配置工具和离线依赖。`ON` 在桌面显式启用，`OFF` 排除工具及依赖它的资产流水线测试。可通过 `MAHO_DEPS_CACHE_DIR` 指定预置的第三方源码目录。不同构建树共用同一平台和配置的输出目录，请勿并发构建相同配置。

### ClassicRTS 启动行为

```powershell
.\Binaries\Windows\x64\Development\ClassicRTS.exe
```

无参数运行会打印当前状态并退出。旧的模式、地图和帧数参数会返回错误码 2。详细验证说明见 [ClassicRTS 基线](Samples/ClassicRTS/README.md)。

---

## 4. 文档导航

| 文档 | 说明 |
|---|---|
| [第一阶段可靠性验收](Docs/Phase1Reliability.md) | 实测、故障处理、已知边界和复测命令 |
| [图形冻结与验收](Docs/GraphicsAcceptance.md) | [PC 2D 和 3D Forward 样例](Samples/GraphicsPC/README.md)、材质热更新、性能数据和限制 |
| [通用 Shader 参数](Docs/ShaderParameters.md) | C++ 声明、着色器、RDG Pass、材质和 UI 绘制 |
| [RHI 公共契约](Plugins/Graphics/RHI/README.md) | 能力、录制、提交、呈现与停止语义 |
| [Physics](Docs/Physics.md) / [Navigation](Docs/Navigation.md) / [Animation](Docs/Animation.md) / [AI](Docs/AI.md) | 2D、2.5D 和 3D 世界的独立默认后端 |
| [Samples/ClassicRTS/README.md](Samples/ClassicRTS/README.md) | ClassicRTS 文件读取和启动验证 |
| [Gameplay](Plugins/Gameplay/README.md) | 独立 ECS、GameplayFramework 和七组组件、Feature 与可替换后端 |
| [AGENTS.md](AGENTS.md) | 冻结范围、R0 强制开发约束与 R1 全局架构原则 |
| [Docs/Modules.md](Docs/Modules.md) / [Docs/Async.md](Docs/Async.md) | 模块装卸替换协议与异步 DAG 调度文档 |
| [Docs/UI.md](Docs/UI.md) | 声明式 UI、默认 ImGui 实现、输入会话与图形接入 |
| [Docs/GraphicsReliability.md](Docs/GraphicsReliability.md) | 图形审查修复、故障注入和实测结果 |
