# MahoEngine (`master` — 冻结基线与跨平台微内核框架)

MahoEngine 是一个 **C++20 跨平台、机制与策略彻底分离的模块化应用程序与引擎底座**，统一支持 **Windows、Linux、macOS、Android、iOS** 五端构建与打包。

> **分支地图（面向人类开发者与 AI 代理）**
> 本仓库按层次划分为三个主要分支，请按需选用：
> - **`master`（当前分支）**：**已冻结的通用微内核基线**——包含 `Engine/Core`（含五平台 HAL）、`Engine/Runtime`（统一入口与 `Async` 调度，已同步最新 `FTaskTrace` 观测回调）、8 个冻结 `Plugins/Common` 插件，以及冻结的通用应用插件 `Window` 与 `Input`。**不绑死游戏引擎架构**，适合桌面/移动应用、工具链、编辑器，或作为定制引擎的干净底座。
> - **`gameengine`**：在 `master` 基线上扩展的**完整模块化游戏引擎主干**——新增 `Graphics`（Vulkan RHI / RDG / ShaderCompiler / Material / `TRenderFramework`）、`World`（ECS / SpatialAccel / WorldPartition / SpatialLease / `TGameplayFramework`）、`UI`、`Asset` + `AssetCompiler`、`Inspect`（Agent-First 观测与 MCP）与语言无关 `Script`（默认 Lua 5.4.7 后端）。
> - **`feat/classic_rts`**：在 `gameengine` 之上构建的**游戏品类模板与扩展分支**——新增运行时 `Audio` 插件、`UIRenderFeature` 图形 UI 绘制后端，以及第一个 2.5D 等距 RTS 模板 `Samples/ClassicRTS`（并将 `SceneReference` 收拢进 `Samples/MinimalApp`）。

---

## 1. 给 AI Coding Agent 的快速地图（Machine-First Quick Index）

如果你是接手本仓库的 AI 代理，请按以下顺序建立最小上下文：

1. **硬性约束**：先阅读 [AGENTS.md](AGENTS.md) 中的 **R0（原生/第三方库边界、自研审批、生命周期/线程规范）** 与 **R1（12 条架构原则）**。
2. **本分支已冻结范围（只允许验收、测试、修 Bug 与文档维护；扩展接口前须先请求解冻）**：
   - `Engine/Core`（`Maho::Core`）：内存协议 `FMemory`、诊断断言、模块加载器 `FModuleManager`、服务借用表 `FServiceRegistry`、五平台 HAL（[Docs/HAL.md](Docs/HAL.md)）。
   - `Engine/Runtime`（`Maho::Runtime`）：统一入口 `FEngineBase` / `MAHO_IMPLEMENT_ENGINE`、线程池与 DAG `FTaskGraph` / `FMemoryAccessLedger` / `FTaskTrace`（含 `SetTaskObservers` / `SetServerTaskObserver`）、`FThreadedServer`、`TMailbox<T>`（[Docs/Async.md](Docs/Async.md)）。
   - `Plugins/Common`（8 个已冻结逻辑模块）：`Log`、`Paths`、`Config`、`VFS`、`Name`、`Reflect`、`Archive`、`Transaction`（[Plugins/Common/README.md](Plugins/Common/README.md)）。
   - `Plugins/Window` & `Plugins/Input`：多窗口与跨帧呈现表面（[Docs/WindowSurface.md](Docs/WindowSurface.md)）、多消费者输入快照与动作映射（[Docs/WindowInput.md](Docs/WindowInput.md)）。
3. **关键构建与验收规则**：
   - 插件清单在构建期通过 `maho_link_plugins(Target Mod1 Mod2 ... [OVERRIDES Mod=AltImpl])` 静态确定；运行期禁止动态扫目录或热插拔插件（R1-12）。
   - 日常验收在 Windows 上同时验证 `windows-development`（动态链接 DLL）与 `windows-shipping`（静态链接）双配置并全量跑通 CTest。
   - **零插件保证**：`Core` 与 `Runtime` 必须始终能在空插件清单下独立启动、诊断并退出（由 [Samples/MinimalApp](Samples/MinimalApp/) 回归保障）。

---

## 2. 目录结构

```text
Maho/
├── Engine/
│   ├── Core/               # 跨平台微内核 + 五平台 HAL + FMemory + 模块/服务注册表（已冻结）
│   └── Runtime/            # FEngineBase 统一入口 + Runtime/Async (TaskGraph/ThreadedServer/Mailbox/TaskTrace)（已冻结）
├── Plugins/
│   ├── Common/             # 8 个冻结通用插件：Log, Paths, Config, VFS, Name, Reflect, Archive, Transaction
│   ├── Window/             # 通用窗口与跨帧呈现表面契约（已冻结）
│   └── Input/              # 多消费者输入快照、动作映射与无窗口回放（已冻结）
├── Samples/
│   └── MinimalApp/         # 零插件最小应用示例与随附资源打包验证
├── Tests/                  # 跨模块集成测试、生命周期/回滚/替换契约测试与 E2E 测试
├── cmake/                  # 构建预设、模块/插件宏、五端打包与签名脚本
├── Docs/                   # HAL、Async、Modules、WindowSurface、五端指南与冻结验收记录
└── AGENTS.md               # 冻结声明与 R0/R1 强制协作规范
```

---

## 3. 快速上手（Windows）

环境要求：Visual Studio 2022（C++20 桌面工具集）、Windows SDK、CMake 3.25+（使用 MSI 打包需 CMake 3.30+ 与 WiX 4）。

```powershell
# 1. 配置、构建并运行全量测试（Development 动态链接）
cmake --preset windows-development
cmake --build --preset windows-development
ctest --preset windows-development --output-on-failure

# 2. 运行零插件最小示例
.\Binaries\Windows\x64\Development\MinimalApp.exe "Hello Maho"

# 3. 验证 Shipping 静态链接配置
cmake --preset windows-shipping
cmake --build --preset windows-shipping
ctest --preset windows-shipping --output-on-failure
```

安装 WiX 4 后，可使用一体化工作流完成配置、编译、测试与安装包生成：

```powershell
cmake --workflow --preset windows-development
cmake --workflow --preset windows-shipping
```

---

## 4. 编写你的第一个 Maho 应用

在仓库同级创建目录（如 `../Hello`），只需两个文件即可获得五端统一入口与内置异步调度：

**`Main.cpp`**
```cpp
#include <EntryPoint.h>
#include <Log/ILog.h>

class FHelloApp final : public Maho::FEngineBase
{
protected:
    int OnRun() override
    {
        if (auto Log = Maho::GetLog())
        {
            Log->Info("Hello", "MahoEngine started cleanly.");
        }
        return 0;
    }
};

MAHO_IMPLEMENT_ENGINE(FHelloApp)
```

**`CMakeLists.txt`**
```cmake
maho_add_application(NAME Hello SOURCES Main.cpp)
target_link_libraries(Hello PRIVATE Maho::Log)
maho_link_plugins(Hello Log)
```

在仓库根目录指定外部应用目录编译：

```powershell
cmake --preset windows-development -DMAHO_APPLICATION_DIR=../Hello
cmake --build --preset windows-development
```

*(切回内置示例只需传入 `-DMAHO_APPLICATION_DIR=`。若完全不需要插件，可省略 `maho_link_plugins` 或传入空清单，实现真正的零插件运行。)*

### 插件构建期替换（R1-4）

Maho 的每个插件均严格分离 **公共接口目标**（如 `Maho::Log`）、**逻辑模块名**（如 `Log`）与 **具体实现**。替换默认实现无需改动任何消费者代码，只需在宿主的 `maho_link_plugins` 中声明 `OVERRIDES`：

```cmake
maho_link_plugins(Hello Log OVERRIDES Log=MyCustomLogProvider)
```

---

## 5. 五平台构建与核心契约

使用 `cmake --workflow --list-presets` 查看全部桌面与移动端预设：

| 平台 | 构建环境 | 链接模式（Dev / Ship） | 产出与文档 |
|---|---|---|---|
| `windows` | VS 2022、Windows SDK、WiX 4（可选） | DLL / Static | x64 MSI & 便携 ZIP |
| `linux` | C++20 编译器、Ninja、X11/XInput2/XRandR | `.so` / Static | DEB & `.tar.gz` |
| `macos` | Xcode（目标 macOS 13+） | `.dylib` / Static | `.app` & DMG（[Docs/Apple.md](Docs/Apple.md)） |
| `android` | JDK 17、Android SDK/NDK（API 26+）、Ninja | Static / Static | ARM64 APK（[Docs/Android.md](Docs/Android.md)） |
| `ios` | Xcode（目标 iOS 15.0+ ARM64 / 模拟器） | Static / Static | `.app` / IPA（[Docs/Apple.md](Docs/Apple.md)） |

### 诊断宏、内存与模块协议

- `MAHO_CHECK` / `MAHO_CHECKF` / `MAHO_ENSURE` / `MAHO_ENSURE_BREAK` 仅在 `Development` 求值；**任何含副作用的逻辑必须写在普通语句或 `MAHO_VERIFY` 中**（Shipping 仍求值）。
- `FMemory` 统一原始内存分配协议（通过 `MAHO_MALLOC_SOURCE` 构建期替换唯一后端）；释放时须传入原始指针、字节数与对齐值。
- 模块 ABI 版本为 **2**，跨模块服务必须通过 `Services.Acquire<T>()` 持凭证借用并在卸载前归还（[Docs/Modules.md](Docs/Modules.md)）。

---

## 6. 核心文档导航

| 文档 | 内容 |
|---|---|
| [AGENTS.md](AGENTS.md) | 冻结基线声明、R0 开发约束与 R1 十二条架构原则 |
| [Docs/Modules.md](Docs/Modules.md) | 模块装卸、构建期替换、服务借用凭证与安全停止协议 |
| [Docs/Async.md](Docs/Async.md) | `FTaskGraph`、`FMemoryAccessLedger`、`FThreadedServer`、`TMailbox` 与 `FTaskTrace` |
| [Docs/HAL.md](Docs/HAL.md) | 五平台核心 HAL 能力清单与调用边界 |
| [Docs/WindowInput.md](Docs/WindowInput.md) / [Docs/WindowSurface.md](Docs/WindowSurface.md) | 通用窗口、跨帧呈现表面保护与输入动作映射 |
| [Plugins/Common/README.md](Plugins/Common/README.md) | 八个冻结 Common 基础插件接口与依赖表 |
| [Docs/EngineAcceptance.md](Docs/EngineAcceptance.md) / [Docs/CommonAcceptance.md](Docs/CommonAcceptance.md) | 冻结基线验收记录与各平台状态 |

## 许可与致谢

部分 Core 模块约定、Runtime/Async 与 Common 插件移植或改编自 [Maho2](https://github.com/InputWindy/Maho2) 并保留其 MIT 许可（见 [LICENSE.Maho2.txt](LICENSE.Maho2.txt)）。
