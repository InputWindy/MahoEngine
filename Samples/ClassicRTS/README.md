# ClassicRTS

这个示例用同一套 Maho Gameplay 代码运行小型确定性对局和完整的图形遭遇战。最短的入口是 [QuickStart.cpp](Private/Tests/QuickStart.cpp)。沿着一次建造指令，可以看到 C++ 界面、Lua 电脑对手、固定步模拟与画面快照怎样配合。

## 先跑一局

以下命令在仓库根目录执行。已验证的配置为 Windows x64、Visual Studio 2022 的 C++ 工具链、CMake、PowerShell 和 Vulkan SDK。需要设置 `VULKAN_SDK`，构建时会从它的 `Bin` 目录复制着色器编译动态库。首次配置使用 Maho 的依赖管理。已有依赖缓存时，可以追加 `-DependencyCache <缓存目录> -Offline`。

```powershell
./Samples/ClassicRTS/Build.ps1 -Verify
```

`-Verify` 会构建 Shipping 目标，并用仓库自带的 Lua 脚本在内存中运行两局。无需额外的游戏数据或桌面交互。输出位于 `Build/ClassicRTS/quick-start.log`。也可直接运行已经构建的程序。

```powershell
$game = './Binaries/Windows/x64/ClassicRTS/ClassicRTS.exe'
& $game --quick-start
```

在 20 × 20 的小地图上，双方各有一辆移动基地和 720 资金。玩家先尝试在展开前下单，展开后再生产一座风力发电机。完成生产后先尝试重叠放置，随后移到可用的地块。示例检查订单保留、分步扣款、放置供电、建成后解锁科技条件、电脑建设及两局结果的一致性。成功时打印 `PASS ClassicRTS quick start`。

## 从输入追到结果

| 入口 | 要观察的行为 |
| --- | --- |
| [Main.cpp](Private/Main.cpp) | 引擎宿主装配资源、窗口与帧循环，选择无头或图形入口 |
| [Session.cpp](Private/Gameplay/Session.cpp) | 建立独立世界，登记玩法组件与 Lua 指令，提交玩家指令，取得固定步快照 |
| [Commander.lua](Content/Commander.lua) | 读取前一个完成帧，按电脑阵营的状态请求展开、生产、放置和进攻 |
| [Battle.cpp](Private/Gameplay/Battle.cpp) | 统一执行和验证玩家与电脑指令，更新实体、资源和胜负状态 |
| [Production.cpp](Private/Gameplay/Production.cpp) | 更新进度和扣款，处理出口、排队与延迟交付 |
| [Controller.cpp](Private/UI/Controller.cpp) 与 [Footer.cpp](Private/UI/Footer.cpp) | 将输入事件转换成选择、编队、路线和生产命令 |
| [Painter.cpp](Private/UI/Painter.cpp) 与 [Display.cpp](Private/Platform/Display.cpp) | 将完成帧和 UI 状态投影到逻辑画布，经 Maho 精灵批处理和渲染框架呈现 |
| [Saves.cpp](Private/UI/Saves.cpp) | 保存玩家命令与校验数据，按种子回放，确认结果后再替换当前世界 |

可在 [QuickStart.cpp](Private/Tests/QuickStart.cpp) 调整发电机的价格或产能，重新构建观察结果。发电机放置后就计入电力，建造动画结束后才能满足其他项目的科技前置条件。重叠放置会保留已经付费的订单。

## 运行完整图形模式

分支包含应用源码、电脑脚本与测试。完整图形模式另需一套兼容的本地数据包，含规则、场景、图集、拾取掩码、声音和测试样本。素材与发行包不在此仓库。参数指向解压后直接包含 `rules.tsv` 的目录，程序始终使用随示例构建的 `Commander.lua`。

```powershell
$content = (Resolve-Path -LiteralPath './MyLocalData/Skirmish').Path
& $game --content $content
```

把示例路径替换为实际的本地数据目录。图形模式从单人游戏进入遭遇战。选择移动基地，按 D 展开。点击电厂，等生产完成后按 Q 并点选可放置位置。右键拖动镜头，P 选择部队，按住 Z 规划路径。示例使用独立的 `org.maho.classicrts` 用户目录保存设置和存档。

本次兼容验证使用第 51 版数据。可用相同的数据目录运行完整回归，包括两种阵营底栏、快捷键、地图、生产、胜负、存读档和窗口缩放。

```powershell
./Samples/ClassicRTS/Build.ps1 -Verify -ContentRoot $content
```

日志和离屏帧位于 `Build/ClassicRTS`。窗口回归使用屏幕外的本机窗口。损坏存档和缺失存档属于预期失败用例，执行结果以测试进程的退出码为准。完整模式当前支持一名玩家与一台电脑对战。

## 工程装配

构建脚本将 `Samples/ClassicRTS` 传给 `MAHO_APPLICATION_DIR`，生成独立的 `ClassicRTS` 目标。程序的插件选择见 [CMakeLists.txt](CMakeLists.txt)。普通引擎构建仍走原有入口。
