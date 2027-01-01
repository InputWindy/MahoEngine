# 动态沙丘

这个独立样例用同一份地表数据驱动无图形查询和离屏绘制。项目定义风、足迹、湿度和扬沙的规则，使用公开的计算图、粒子、资产和渲染接口。无需外部场景、贴图或网络。

## 使用

构建桌面目标时，单独开启 `MAHO_BUILD_COMPUTE_DUNES=ON` 即可选择样例。只构建服务端可同时设置 `BUILD_TESTING=OFF`、`MAHO_BUILD_SAMPLES=OFF` 和 `MAHO_BUILD_ASSET_COMPILER=OFF`，然后构建 `ComputeDunesServer`。它使用 Runtime、Asset、VFS、计算图和地表规则，不链接扬沙、图形后端或离线编译器。

生成初态时启用 `MAHO_BUILD_ASSET_COMPILER=ON` 并构建 `ComputeDunesBake`。在两个可执行文件所在目录运行以下命令。

```text
ComputeDunesBake Derived 8 0
ComputeDunesServer Derived/Content/Dunes.masset 8 0
ComputeDunesServer Derived/Content/Dunes.masset 8 0 8.5 8
```

前两个数依次表示沙脊的 X 格坐标和初始含水百分比，范围分别为 0 到 16、0 到 100。服务端可额外传入一对浮点坐标，不传时取中心格。部署只需复制 `Content/Dunes.masset`。文件名对应固定的资产虚拟路径 `/Content/Dunes.masset`，源文件及缓存无需部署。默认模式输出初态和推进一步后的高度与湿度后退出。

默认输入中心高度为 0.75 米，风和中心足迹作用后约为 0.434375 米。初始含水率为零，演化一步不降雨。改变查询坐标无需重新烘焙。改变初态配方时，旧文件会被拒绝，需要重新烘焙。

## 持续运行和中途加入

输入 `ComputeDunesServer Derived/Content/Dunes.masset 8 0 --stream - Step2.dchk`，等待 `ready step=0` 后，从标准输入逐行发送命令。可用管道或重定向文件运行。

```text
tick 1 0.8 0 1 8 8 0.3
probe 2 8.5 8.5 8 8
tick 2 0 0 0
```

第一步的格心和顶点高度分别约为 0.53139651 和 0.43437499 米。第二步没有新增足迹，先前产生的 9 粒扬沙仍然存活。标准输入结束时保存 `Step2.dchk`。在新进程中使用 `ComputeDunesServer Derived/Content/Dunes.masset 8 0 --stream Step2.dchk -`，可从第 3 步继续推进。两个位置依次指定读入和保存路径，`-` 表示跳过。两个位置都可省略。保存目标须为新文件。

| 命令 | 规则 |
|---|---|
| `tick 步号 风 雨 足迹数 [X Y 深度]...` | 只能推进到下一步，风在 [-1, 1]，雨在 [0, 1]，每步 0 到 8 个足迹。坐标是整数格点，深度单位为米，范围 (0, 0.5] |
| `probe 查询数 X Y ...` | 读取已确认的同一份快照，不推进时间。每批 1 到 64 个浮点坐标对 |
| `walk 步数` | 运行 1 到 4096 步可复现负载。每 256 步的前半段是单足迹，后半段有风雨和八个足迹 |

每条命令收到后立即处理并刷新输出。命令行最多 4095 字节，输入非法会终止会话。该进程通过标准输入输出驱动，未实现网络协议。

[运行时](Public/ComputeDunes/Runtime.h) 由单个所有者串行调用，保留已编译的计算图。`Prepare` 交付待确认快照，`Confirm` 或 `Cancel` 接收原对象。旧世界、取消、重试前的结果无法确认。读取者可以持有独立的只读快照，`History()` 则只借用至下次发布、重置或恢复。内部保留 5 个已确认时刻、一个候选和最近 4 步的输入，外部消费者持有的快照由其自行释放。

独立的运行时检查点为小端 `DNUR` v1。44 字节头标记配方版本、格数、寿命、窗口起点和目标步号，随后是起点地表、至多四步输入和 8 字节校验值。当前满载 2796 字节，读取上限 4096 字节。加载时先重放窗口，成功后一次替换旧状态。更改演化规则或回放语义须更新检查点版本。校验用于检测损坏，仅加载可信本地数据。

扬沙消费者冷启动可直接接收第一步。中途加入时先调用 `FDust::Restore(World.History(), *World.Current())`，之后沿用 `Advance`。该发射器没有子发射和粒子反馈，当前所有活粒子都在最近四步出生，因而能由短窗口重建。若有长时依赖，需要保存额外状态。服务端无需链接粒子模块。

## 数据和职责

- [地表](Public/ComputeDunes/Dunes.h) 是 17 × 17 个行优先采样点，格距一米。每格按行排列 A、B 和 C、D，沿 B–C 对角线拆分。[三角面采样](../../Plugins/ComputeGraph/Field/Public/ComputeField/SamplingGrid.h) 给高度和湿度提供相同的索引与重心权重。越界失败。高度和湿度限制在闭区间 [0, 1]。
- [模拟](Private/Dunes.cpp) 先把湿度乘以 15/16，再加上降雨量并饱和。沿 X 方向使用周期边界，风的符号选择相邻格。每条边输送的沙量由风强的四分之一、原格高度、目标格剩余空间、两格干燥比例相乘得到。所有边从上一步的高度求值。足迹单独压实地表，中心、相邻格和斜角的压低比例为 1、1/2 和 1/4，边界外不回绕。无足迹时每行沙量守恒，足迹压实后无需守恒。这是离散交互模型，未模拟真实颗粒堆积力学。
- [扬沙](Private/Dust.cpp) 通过 `TSimulation` 和 `ProjectRows` 从已完成的地表产生绘制行。每步最多八个足迹和一个风源，每个源至多八粒，存活四步，总容量 288。干燥程度控制出生数量，风影响漂移，强降雨使已生粒子退场。同一步重复提交相同输入不会重复出生，冲突和跳步保留旧结果。
- [烘焙](Private/Bake.cpp) 通过 `CookOutput` 只请求第 0 步，利用 `CookData` 生成 `.mdata` 和 `.masset`。内容版本包含格式、生成算法修订、网格、步号、单位、布局和全部配方。风、足迹和视图属于动态输入。小端 `DUNE` v1 为 48 字节头、289 对 binary32 高度和湿度、8 字节校验值。仅表示初态，不能恢复运行中的粒子历史。
- [加载入口](PublicLoad/ComputeDunes/Load.h) 由服务端和绘制端共用。它通过 `TSnapshot` 加载资产，核对 GUID、类型、分块、内容版本、长度、数值范围和校验值。加载失败不会隐式生成替代场地。宿主需链接 `Maho::ComputeDunesLoad` 并在插件清单中选择 Asset 和 VFS。
- [服务端](Private/Server.cpp) 确认初态后，通过 `TTimeline` 推进带风和足迹的演化节点，并在同一计算图查询目标位置。
- [绘制](Rendering/) 无参数时使用项目生成的地表与扬沙数据，不需要烘焙器。提供 `--initial Derived/Content/Dunes.masset` 时从默认干配方的烘焙包加载初态。

## 反向验证

| CTest | 前置条件 | 可证伪的预期 |
|---|---|---|
| `Compute.Dunes` | `BUILD_TESTING=ON` | 512 个三角形，4096 步地表与扬沙逐步比较，取消重试、中途加入、换配方、旧快照释放、越界和重算校验值后的损坏数据 |
| `Compute.DunesProcess` | 额外启用离线编译器 | 分进程冷烘焙和缓存命中，独立消费者在第 2 步恢复 9 粒，运行 143 步后重启续算 113 步与连续 256 步的检查点逐字节相同。拒绝错误配方、越界、损坏包和损坏检查点 |
| `Graphics.ComputeDunes` | 额外启用 `MAHO_TEST_EXTERNAL_PROVIDERS` | 通过真实离屏绘制验证项目数据的图形消费 |
| `Graphics.ComputeDunesBaked` | 同时启用离线编译器与外部提供方 | 先烘焙并由服务端查询，再由离屏程序加载同一文件。核对内容版本和两帧读回值。换配方后，服务端按新配方加载，绘制端拒绝旧配方请求 |
| `Graphics.ComputeDunesResident` | 额外启用 `MAHO_TEST_EXTERNAL_PROVIDERS` | 共用 `WalkStep` 的 256 步双视图离屏运行，取消重试和检查点重载，异步采样核对地表高度 |

测试分别由 [Cases.cpp](Private/Cases.cpp)、[RoundTrip.cmake](RoundTrip.cmake) 和 [Rendering](Rendering/) 提供。
