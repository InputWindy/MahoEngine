# Lumen Hop · 荷灯夜渡

在三片池塘间为小青蛙规划一条路线。每按一次方向键，青蛙跳到相邻荷叶并收下一盏灯。离开的荷叶会沉入水下，收齐本关的灯才能跳到旗帜上。走入死路可直接重试。

| 按键 | 操作 |
| --- | --- |
| 空格或回车 | 开始、失败重试、前往下一关或通关后重玩 |
| 方向键或 WASD | 上下左右跳一格 |
| R | 重开当前关 |
| Esc | 退出 |

## 运行

在 Maho 仓库根目录使用带外部插件测试的 Windows 桌面配置。默认窗口 960 × 600，可调整大小。图形管线需要可用的桌面与 Vulkan 设备。

```powershell
cmake --preset windows-development -DMAHO_BUILD_SAMPLES=ON -DMAHO_TEST_EXTERNAL_PROVIDERS=ON
cmake --build --preset windows-development --target MahoLuaGame
.\Binaries\Windows\x64\Development\MahoLuaGame.exe
```

构建会把 [Game.lua](Scripts/Game.lua) 复制到可执行文件旁的 `LuaGame/Game.lua`。可传入自己的文件，修改后重启即可验证，无须重新编译宿主。

```powershell
.\Binaries\Windows\x64\Development\MahoLuaGame.exe --script .\Samples\LuaGame\Scripts\Game.lua
```

## 数据与执行顺序

- [Game.cpp](Private/Game.cpp) 在 `FEngineBase` 中加载一次脚本，把各个 Feature 挂到独立的二维 Gameplay 世界，按 60 Hz 固定步推进。宿主传入按键动作和递增序号。同帧多个按键按重开、开始、左、右、上、下选择一个。零步帧保留输入，补步不会重复消费。
- 脚本在 ECS 中定义路线 `Route`、青蛙 `Frog` 与每片荷叶 `Pad`。地图里的 `S` 表示起点，`#` 表示带灯的荷叶，`G` 表示旗帜，`.` 表示水面。
- `Pond` 创建关卡，记录跳跃意图，重开时销毁旧荷叶并生成新布局。飞行期间最多预存一个方向，以最后一次输入为准。`Hop` 处理起跳、落点、沉没、余灯、困局和胜负。`Lanterns` 只读查询组件，生成每帧的动画、文字和图块清单。
- [Display.cpp](Private/Display.cpp) 用 Window 和 Input 收集按键。渲染只消费脚本输出的快照，在 320 × 200 逻辑画布上等比显示。图块与像素字形见 [Atlas.h](Private/Atlas.h)。`SpriteRenderFeature` 在显示线性空间合批，`OutputRenderFeature` 负责呈现。渲染框架先退出，然后释放世界、脚本虚拟机和服务借用。

## 验证

```powershell
ctest --preset windows-development -R '^Gameplay\.LuaGame(\.Window)?$' --output-on-failure
```

- `--smoke` 使用与交互模式相同的 Lua 文件和真实 ECS 世界，无须打开窗口。固定输入路线验证越界、沉没、提前抵达旗帜、死路、重开、逐关通关和从头再玩。关卡布局变化时需同步更新测试路线。
- `--window-smoke` 打开实际窗口，通过 Input 服务回放空格和右方向键的按下、抬起事件，要求成功呈现 24 帧、青蛙移动且精灵绘制非空。无法创建窗口时，CTest 把该项标为跳过。物理键盘操作可通过交互模式验证。
- `--capture pond.ppm` 复用精灵画布生成 960 × 600 首帧，通过 RDG 读回 GPU 的 sRGB 输出并写成二进制 PPM。该模式无需窗口，仍需图形设备。
- 可将配置名改为 `windows-shipping` 验证静态链接。
