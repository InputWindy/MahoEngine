# 在 Maho 中跑通第一个世界

[项目开发指南](GameDevelopment.md) · [按任务查文档](README.md) · [项目规范](../AGENTS.md)

本页使用 Windows x64、Visual Studio 2022 的 C++20 桌面工具集、Windows SDK、CMake 3.30+ 和 PowerShell。从 Maho 源码根目录执行。两条路线都不需要窗口、GPU、联网或美术资产。

- **接手已有游戏**先查它的构建清单和启动参数。想单独确认引擎工作正常，可运行第一节。
- **新建项目**可直接从第二节开始。示例把应用放在引擎目录外。
- **共用工作区**给各项目指定不同的 `-B` 并传入 `-DMAHO_OUTPUT_IN_BUILD_TREE=ON`。应用、模块、[同步的 Assets](../cmake/StageDesktopAssets.cmake) 和包随构建树隔离，下面的命令演示这种用法。默认值仍是 OFF，仅传 `-B` 会沿用源码根的 [Binaries 和 Packages](../cmake/MahoConfig.cmake)。同一构建树换项目仍会替换旧资产。

## 跑现有样例

以下两项分别验证两个世界隔离、取消后重试，以及按需裁剪的二维玩法。需要不同测试时先看[注册条件](../Tests/Integration/CMakeLists.txt)。

```powershell
$build = 'Build/agent-tests'
cmake --preset windows-shipping -B $build -DBUILD_TESTING=ON -DMAHO_BUILD_SAMPLES=OFF `
    -DMAHO_OUTPUT_IN_BUILD_TREE=ON -DMAHO_TEST_EXTERNAL_PROVIDERS=OFF -DMAHO_BUILD_ASSET_COMPILER=OFF `
    -DMAHO_TEST_GAME_TRANSPORT=OFF -DCMAKE_DISABLE_FIND_PACKAGE_Vulkan=ON `
    -DFETCHCONTENT_FULLY_DISCONNECTED=ON
if ($LASTEXITCODE) { throw 'Configure failed' }
cmake --build $build --config Shipping --target ComputeWorldSample MahoGameplayPruned2DTests
if ($LASTEXITCODE) { throw 'Build failed' }
ctest --test-dir $build -C Shipping -R '^(Compute[.]World|Gameplay[.]Pruned2D)$' `
    --no-tests=error --output-on-failure -V
if ($LASTEXITCODE) { throw 'Headless tests failed' }
```

核对输出中确实有两项通过，并且没有跳过。`--no-tests=error` 只拦住零匹配，无法发现预期两项却只注册一项。

| 用例 | 预期证据 | 接着看 |
|---|---|---|
| `Compute.World` | `Compute.World PASS worlds=2 frames=6 steps=8 retry=1 events=3,2` | [升降门的输入、状态、两个读者](../Samples/ComputeWorld/Main.cpp) |
| `Gameplay.Pruned2D` | `MahoGameplayPruned2DTests: ALL PASSED` | [精简世界与多实例](../Tests/Integration/GameplayPruned2DTests.cpp) |

**第一次读日志，先看连续两行第 5 步。** 两行应当相同。

```text
Compute.World step=5 A=20mm B=40mm main=180 detail=360
Compute.World step=5 A=20mm B=40mm main=180 detail=360
```

显示帧推进了，固定步没有推进。按 40 毫米的通过阈值，只有房间 B 可通行。两台相机都读房间 A，分别得到 `200 − 20` 和 `400 − 2 × 20`。如果只是改变相机比例，门的高度、能否通行和已消费的事件数都应保持不变。这就是一个可以独立检查的玩法与表现边界。

样例使用数学投影计算屏幕坐标，未绘制像素。若目标是验证画面，选用[离屏沙地](../Samples/ComputeDunes/Rendering/README.md)等具备真实设备输出的宿主。

## 新建独立的 GateCheck

在与 Maho 平级的新目录 `GateCheck/` 内创建下面两个文件。这个程序验证宿主启动、ECS 加载、场景挂载、实体生成、一次 Tick 和世界关闭。完成后继续用自己的玩法输入验证行为。

**GateCheck/CMakeLists.txt**

```cmake
maho_add_application(NAME GateCheck SOURCES Main.cpp)
target_link_libraries(GateCheck PRIVATE Maho::SceneFeature)
maho_link_plugins(GateCheck ECS)
```

**GateCheck/Main.cpp**

```cpp
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>
#include <GameplayFramework/GameplayFramework.h>
#include <SceneFeature/SceneFeature.h>
#include <cstdio>

class FGateCheck final : public Maho::FEngineBase
{
    int OnRun() override
    {
        using namespace Maho;
        constexpr auto Dim = ESpaceDimType::Space3D;
        TGameplayWorld<Dim> Game;
        auto* Scene = Game.AddFeature<TSceneFeature<Dim>>();
        if (!Scene || !Game.Initialize({"GateCheck"})) return 1;
        const auto Gate = Scene->SpawnNode(FEntityGuid::FromName("Gate"), FTransform3D{});
        if (!Gate.IsValid()) return 2;
        if (Game.Tick({}) != EGameplayTickResult::Success) return 3;
        Game.Shutdown();
        std::puts("GateCheck PASS");
        return 0;
    }
};

MAHO_IMPLEMENT_ENGINE(FGateCheck)
```

**从 Maho 根目录构建与运行**

```powershell
$app = (Resolve-Path ../GateCheck).Path
foreach ($config in 'Development','Shipping') {
    $preset = 'windows-' + $config.ToLowerInvariant()
    $build = "Build/GateCheck-$config"
    cmake --preset $preset -B $build "-DMAHO_APPLICATION_DIR=$app" -DMAHO_OUTPUT_IN_BUILD_TREE=ON `
        -DBUILD_TESTING=OFF -DMAHO_BUILD_SAMPLES=OFF -DMAHO_BUILD_ASSET_COMPILER=OFF `
        -DCMAKE_DISABLE_FIND_PACKAGE_Vulkan=ON -DFETCHCONTENT_FULLY_DISCONNECTED=ON
    if ($LASTEXITCODE) { throw "Configure failed ($config)" }
    cmake --build $build --config $config --target GateCheck
    if ($LASTEXITCODE) { throw "Build failed ($config)" }
    & "./$build/Binaries/Windows/x64/$config/GateCheck.exe"
    if ($LASTEXITCODE) { throw "GateCheck failed ($config)" }
}
```

两个进程应各输出一次 `GateCheck PASS`，退出码为 0。示例返回 1 表示挂载或初始化失败，2 表示创建节点失败，3 表示 Tick 失败。更早的启动错误先查模块加载日志。

## 理解这两份文件

1. [根 CMakeLists](../CMakeLists.txt) 通过 `MAHO_APPLICATION_DIR` 加入应用目录。这里的项目清单由引擎引入，配置命令从引擎根执行。[应用助手](../cmake/MahoApplication.cmake) 已添加平台入口和 Runtime，应用只定义一次 `MAHO_IMPLEMENT_ENGINE`。同一个桌面构建树只用这个助手装配一个应用。
2. `target_link_libraries` 提供使用 Feature 所需的目标。`maho_link_plugins` 为该宿主选择运行模块，集中声明一次。增加空间索引需同时选用 `SpatialAccel` 并启用 `FSceneFeatureDesc::bSpatialIndex`。可参考[Gameplay 装配](../Plugins/Gameplay/README.md)。
3. [按维度创建世界](../Plugins/Gameplay/GameplayFramework/Public/GameplayFramework/GameplayFramework.h)用 `TGameplayWorld<Dim>`。需要组合固定步等策略时用 `TGameplayFramework<FPolicy>`。场景功能通过 `AddFeature` 挂到具体世界。没有绘制需求的宿主可只启动玩法。
4. 这个示例为了验证原生接线使用 C++。新增玩法优先看 [Lua 组件与行为](GameplayLua.md)，涉及原生接入和实测热点再考虑项目 C++。

## 遇到错误先查哪里

| 症状 | 优先检查 |
|---|---|
| 找不到目标、脚本测试或 CTest 返回空列表 | 核对构建目录里的 `CMakeCache.txt`、`BUILD_TESTING` 和测试注册条件。用 `ctest --test-dir Build/agent-tests -C Shipping -N` 列举。这份精简配置关闭了外部提供者，运行 [Gameplay.Scripts](GameplayLua.md) 须另配启用它们的测试树。 |
| 头文件能编译，服务却不可用 | 检查宿主的插件清单、初始化次序及服务借用是否有效。[模块生命周期](Modules.md) |
| 启动了旧程序或加载了错误资产 | 从构建输出确认实际 EXE 路径、配置与源码根。核对桌面 Assets 来源及 VFS 挂载。 |
| 想无头运行图形测试 | 先确认应用实际支持无头模式。全量 CTest 包含窗口用例。查[无呈现表面的 GPU 宿主](../Samples/ComputeDunes/Rendering/DunesRendering.cpp)，只运行明确的测试名。 |
| 加入另一个 Feature 后行为改变 | 定位第一次发生差异的已确认步，检查读写权、执行阶段与快照版本。用固定输入重演，见[开发指南](GameDevelopment.md)。 |
