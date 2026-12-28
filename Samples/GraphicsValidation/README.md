# GPU Driven 场景回放

## 浮空岛交互预览

在仓库根目录配置 Windows 桌面预设后运行以下命令。`$scene` 指向本机导出的浮空岛 v1 目录，其中包含 `scene.bin`、属性数据和 `cameras.txt`。素材不随源码分发。

```powershell
cmake --build --preset windows-shipping --target MahoIslandPreview
& .\Binaries\Windows\x64\Shipping\MahoIslandPreview.exe --scene $scene
```

默认随完整桌面样例和外部提供方测试构建。关闭测试时，通过 `-DMAHO_BUILD_ISLAND_PREVIEW=ON` 单独启用预览。构建时将脚本同步至可执行文件旁的 `Island/EditorCamera.lua`，可在任意工作目录启动。若需直接修改源码脚本，启动时指定 `--script Samples/GraphicsValidation/Scripts/EditorCamera.lua`，修改后重启。

预览窗口启动时按工作区适配，初始大小最多为 1440×960 个逻辑单位。拖动标题栏移动窗口，拖边框或角点自由缩放，双击标题栏最大化或还原。调整大小后按客户区像素重新计算相机宽高比并重置时域历史，标题栏显示实际渲染分辨率。失焦后暂停交互和后续绘制，重新聚焦后重置时域历史。预览加载 13 个机位和 1009 个分段，从全岛视角开始。数字键 1 至 9 分别切至前九个场景机位，0 回到全岛。R 返回当前机位的初始姿态和速度。标题栏显示机位、实际呈现帧率和世界坐标。

| 操作 | 控制 |
| --- | --- |
| 前进、后退、横移 | W、S、A、D |
| 上升、下降 | E、Q |
| 看向四周 | 按住鼠标右键移动，或按 Tab 锁定及释放 |
| 加速、慢移 | 按住 Shift、Ctrl |
| 调整基础速度 | 滚轮 |
| 退出 | Esc 或关闭窗口 |

[EditorCamera.lua](Scripts/EditorCamera.lua) 控制转向、速度、输入合成与重置。默认移动速度为每秒 6 个世界单位，Shift 为 5 倍，Ctrl 为 0.15 倍。失去焦点时释放鼠标。支持 `--script <文件>` 指定另一份本地受信任脚本。每次启动加载一次。

宿主用独立的 `TGameplayFramework` 创建相机实体并保留已加载的静态场景快照。每次 Tick 读取 Input 的当前输入，交给 Script 后端，再由世界变换和相机组件构建视图。场景回放和交互程序共用 [IslandPipeline.h](Private/IslandPipeline.h) 的 GPU Driven、VSM、时域重建、OIT 与后处理。回放导出像素，交互程序直接呈现到 Window。

- `--camera-test` 运行无外部场景依赖的脚本与相机组件回归。覆盖按键轴、对角线、时间步长、鼠标转向、速度、切镜和非法数值。
- `--scene <目录> --smoke` 创建真实窗口，在输入采集后注入确定轨迹，完成 72 次呈现并退出。期间切换横向、竖向和初始尺寸，检查交换链大小和相机投影。此模式检验相机和呈现路径，物理键鼠需另做交互检查。
- 默认预览对应的离屏回放使用 `--program-materials --animate-materials --soft-sun --isle-sky --single-queue --temporal`。多层材质是测试时添加的程序，复用原场景纹理，包含第二组附加 UV、颜色、数据、采样位移与遮罩。新增通道由测试数据派生，不代表原始场景自带这些语义。


[SceneReplay.h](Public/GraphicsValidation/SceneReplay.h) 提供可复用的离屏入口。[MahoSceneReplayTests](../../Tests/Integration/SceneReplayTests.cpp) 用无窗口的 `FEngineBase` 驱动它。应用在驱动线程借用独占 RHI、同一工作池和 `FTaskSystem`。只启动一台设备，运行期间不切换插件，不依赖编辑器。

## 运行

从 Maho 根目录执行。下例假定已配置 Windows Development，`$scene` 和 `$old` 分别指向本机另存的场景包和历史基准目录。无需外部数据即可运行两个 CTest 用例。

```powershell
cmake --build --preset windows-development --target MahoSceneReplayTests
ctest --preset windows-development -R '^Graphics\.SceneReplay(\.Temporal)?$' --output-on-failure
$exe = '.\Binaries\Windows\x64\Development\MahoSceneReplayTests.exe'
& $exe --output Saved/Calibration
& $exe --reference Saved/Calibration --output Saved/Replay
& $exe --scene $scene --width 1800 --height 1200 --sorted-alpha --single-queue --reference-linear $old --frames 32 --output Saved/Island
& $exe --scene $scene --width 1800 --height 1200 --single-queue --temporal --frames 32 --output Saved/IslandTemporal
& $exe --scene $scene --width 3240 --height 2160 --single-queue --frames 32 --output Saved/Stress
& $exe --scene $scene --width 3240 --height 2160 --single-queue --frames 32 --linear-casters --reference Saved/Stress --output Saved/StressLinear
```

- 默认宽高 384 × 256，按相机画幅固定 3∶2，最小 192 × 128，最大 4095 × 2730。稳定测量默认 16 张图，`--frames` 范围 4 到 2048。
- `--shadow-pool` 设置 VSM 页池边长，默认 32，范围 8 到 64。默认从 1024 簇开始使用空间分组，`--linear-casters` 强制逐簇测试，便于对照。
- `--isle-sky` 为浮空岛启用可见背景。它取原导出 `worldFx.skyLight` 的上下半球颜色，按世界 Y 方向线性插值，不改变天空 SH、曝光或阳光。原包没有独立的天空图像，这里是显式演绎选择。历史参考包含黑底，故该选项与 `--reference-linear` 互斥。报告中的 `isle_sky` 记录选择。校准场景拒绝此参数。
- 默认使用加权 OIT。旧基准使用排序 Alpha，比较时须选 `--sorted-alpha` 并保持相同分辨率和时域开关。半透明云层的合成方式会直接改变像素。
- 报告按图记录 `submit_batches` 和 `cross_graph_wait_batches`。后者计数编译时需要跨图等待的批次，设备上实际等待时长还取决于生产队列进度。移除 `--single-queue` 可在支持的设备上观察异步计算。计时只覆盖图形队列。
- `--defer-rejections` 把四次热态拒图测试移至拍摄后，保留相同的有效图顺序。对比默认运行的同名 PPM 和恢复图阴影页数，验证拒图是否污染历史。详见[历史验收](../../Docs/RenderHistory.md)。
- `--capture-history` 在输出目录额外保存首个机位的第二张图 `stationary`，无材质动画时还保存稳态结束的 `settled`。它使用已有读回结果，不在稳态计时中增加读回。可以结合 `--temporal` 对比切镜和静止累积，见[阴影采样验收](../../Docs/ShadowSamplingAcceptance.md)。
- `--temporal` 开启 Temporal 特化。固定几何使用深度重投影，硬切重置投影采样和历史。动态物体速度另由时域测试验收。
- `--single-queue` 关闭异步计算偏好，适合检查图形队列上的完整计时。默认根据设备启用可用队列。需要支持 Bindless、多绘制间接命令及组合内全部硬件要求的 GPU。
- 图片和 `report.json` 默认写到当前目录的 `Saved/SceneReplay`。输入、参考和输出应放在不同目录。每次运行会覆盖同名产物。批处理应同时检查退出码及报告的 `passed`。开始回放后若中途失败，会留下带 `incomplete` 的失败标志。输出未成功打开或参数解析失败时以非零退出码为准。

## 画面来源与判据

默认校准场景含四块几何，使用正交投影、无光照表面和 Clamp 色调映射。红色区域经 sRGB 纹理解码及最终编码应回到 128。绿色区域通过自定义材质程序读取 UV 和实例常量，在 255 与 137 间切换。中央近处蓝色遮罩验证反向深度。黄色透明条进入真实透明合成。逐像素解析校验跳过透明条、几何和色带边缘的亚像素区，要求背景、蓝、红、绿四类样本都存在，任一 RGB 通道误差不超过 2。这个判据独立于历史截图。

`--scene` 读取本机 外部岛屿校准场景 离线导出 v1 的 `scene.bin` 和 `cameras.txt`。该格式仅用于固定语料回归，导入器校验小端标量、文件长度、材质贴图格式、行数、索引数和投影。包内共 1009 个材质分段、126 份材质、96 张单层纹理、19,750,468 个三角形和 13 个固定机位。平移已烘入顶点和包围盒。只使用导出的几何、UV0、材质贴图、机位和投影，光照沿用历史回放的方向光与天空球谐系数。真实资产、原项目和历史图像不随代码分发。

两套场景都通过 RenderScene 快照、SpatialAccel 层次数据、GPU 可见性、HZB 与复测、材质解析、实时 VSM、天空间接光、延迟光照、透明、可选时域、后处理和 sRGB 输出。浮空岛使用完整静态网格和 ACES，曝光为 −0.5 EV。此回放没有附加局部光源，不评估 NanoMesh、资源流送、光照卡片、骨骼变形或交换链显示。

| 检查 | 通过条件 |
|---|---|
| `coverage` | 每个输出图至少 1% 像素有通道大于 8，峰值大于 24 |
| `reference` | 同分辨率 P6 图，RGB 平均绝对误差 ≤ 1，任一通道绝对误差超过 8 的像素占比 ≤ 1% |
| `linear_reference`、`replay` | 平均绝对误差 ≤ 0.75，超过 8 的占比 ≤ 0.75% |
| `temporal` | 与硬切首样比较，平均绝对误差 < 5，超过 8 的占比 < 25% |
| `cut`、`motion`、`moved` | 首尾固定机位超过 8 的占比 > 1.5%。平移相邻帧平均绝对误差 < 24，超过 8 的占比 < 75%。平移末帧须有变化 |

`--reference` 要求所有同名 RGB8 P6 图，包括运动第 4 和第 8 步。`--reference-linear` 要求每个固定机位有 `probe-<机位>-all.rgba`，历史文件存线性 RGB8，故比较前对当前 sRGB 输出做反变换。两类参考均只读，忽略 alpha。初次生成的同版本截图只能作重复性对照，判定美术正确性仍需经过审核的外部基准。

## 故障与性能

首图记录冷装入预算，后续使用同一精确上限。硬切回首视角后，将几何和纹理两项上限分别缩小 1 字节，各拒绝一张图，再在完整声明后主动取消一张图。随后恢复并对比图像，检查取消时未发布黑板结果，开启时域时还校验历史未推进。外部资源在未决提交完成后才释放。

每次回放包含首图、静止历史、各机位硬切、最后机位的槽轮转、回切和失败恢复、8 步连续平移、6 张预热图、66 张退役观察图、连续测量及最后复检。`retire` 覆盖 RDG 的 64 图闲置回收周期和双槽轮转，要求不新增临时资源。`retirement_destroys` 单列此阶段回收数，所有图逐张保留临时资源变化。稳态不回读，要求常驻上传、设备拷贝和 RDG 临时对象创建与销毁均为零。图像与 VSM 计数器只在诊断图回读。VSM 统计前 20 个字的布局见 [FLiveResult](../../Plugins/Graphics/VirtualShadowMap/Public/VirtualShadowMap/VirtualShadowMap.h)。漏页、未完成投影、发出命令数不匹配、阻塞上传和验证错误或警告都会导致失败。

- `render_ms` 统计 RenderFrame 返回时延，`to_admission_ms` 从同一时点起算至 CPU 提交确认。两者均可能含槽位等待。导入、挂载和诊断回读另外计时。
- `--require-timings` 额外要求 GPU 时间戳有效，每个固定机位有完整的图形队列区间，稳态至少一张图有数据且未返回的图数不超过飞行槽数。记录 `timing_coverage`。驱动在原有提交确认之后读取已回收的时间戳，提交前快照可能仍指向旧图。刻意拒绝构图之前，先让所有固定机位经过一次槽轮转。
- `gpu_graphics_sum_ms` 与 `shadow_graphics_sum_ms` 只累加已返回、GraphId 一致且区间数等于执行 Pass 数减去异步计算 Pass 数的图形队列时间戳。查询容量不足时整张图的计时缺测。另列 `vsm_bin_ms` 投影分桶和 `vsm_raster_ms` 物理页光栅化。异步计算和未回收区间不在其中，缺测时省略，百分位按最近秩统计。样本数以 `count` 为准，不能据此推算整机帧率。
- `device_resident_bytes` 为 GPUDriven 常驻设备几何缓冲，`material_texture_bytes` 为按实际引用纹理去重的紧密 mip 总量，`material_textures` 为对应数量。设备上报的别名堆和其资源估算值可能重叠，不能相加作为总显存占用。

## 浮空岛动态材质验收

先按上文指定 `$exe` 和 `$scene`。原始 v1 文件没有提供第二套 UV、顶点色和风动程序。下列测试使用原始网格、基础贴图和机位，额外的材质是测试层。不开启选项即可回放原始输入。

```powershell
$opts = @('--scene', $scene, '--width', '1800', '--height', '1200', '--frames', '96',
          '--require-timings', '--single-queue', '--isle-sky', '--temporal')
& $exe @opts --output Saved/Original
& $exe @opts --isle-materials --output Saved/Fixed
& $exe @opts --isle-materials --animate-materials --output Saved/Animated
```

- `--isle-materials` 需要浮空岛数据、时域重建和 OIT。对遮罩行与一份不透明行增加位移，遮罩行还执行动态覆盖。UV1 旋转自 UV0，顶点色由叶尖权重推导，附加槽复用原图。时间由宿主明确传入，颜色、Velocity、阴影与剔除共享输入。保持相同机位和抖动，对照 0 与 0.75 秒，再回到 0 秒做逐像素比较，沿用回放容差，同时报告实际变化像素数。另验证取消、预算不足、切镜、回放及镜头运动。
- `--animate-materials` 还要求启用上一项。相机运动及预热、回收、稳态期间每步前进 1/60 秒，随后切镜回到原始时间核对。报告逐图写入当前与前次接纳的材质时间、Velocity 使用情况、上传与驻留量、阴影及图形队列累计耗时。比较新旧版本必须保持选项与帧数相同。

### 材质程序对照与软阴影

下列两次回放保持太阳角度、相机、时间和抖动相同。第一组在片元阶段缩放 UV，第二组在顶点阶段生成 `LayerUV`，用透视插值结果及其梯度采样，并从当前图的只读 `LayerSettings` 中读取目标粗糙度。两者都使用同一套程序调度。`--program-materials` 包含 `--layered-materials` 和 `--isle-materials`。

```powershell
$common = @('--scene', $scene, '--width', '1800', '--height', '1200', '--frames', '96',
            '--isle-sky', '--temporal', '--single-queue', '--require-timings', '--animate-materials')
& $exe @common --layered-materials --output Saved/Layer
& $exe @common --program-materials --output Saved/Programs --reference Saved/Layer
& $exe @common --program-materials --soft-sun --output Saved/Soft
```

`--soft-sun` 将方向光的视直径设为 2.5°，每像素 8 条射线，每条最多 6 步。它改变了遮挡轮廓，须单独留存参考图。离屏回放默认沿用 VSM 标准设置。交互程序 `MahoIslandPreview` 默认启用材质程序和较宽的半影，用 `--reference-sun` 可切回标准光源。该选项只切换采样参数，保留重叠遮挡修复。详见[程序和阴影验收记录](../../Docs/MaterialProgramsAcceptance.md)。

## 浮空岛的预算对照

`--shadow-page-target 128` 将实时阴影的软目标设为 128 个活动页，保留 `--shadow-pool` 配置的物理容量。同一套相机可分别跑默认与受限设置。报告中的 `vsm_counters[18]` 和 `[19]` 是有效目标和超过目标的需求。受限画面应与独立默认组比较，不宜用要求零差异的门槛验收画质变化。指定该选项还会在首次接纳前用零几何预算验证拒绝且不创建设备缓冲。预热后将几何与材质纹理总上限设为比实际小一个字节，验证拒绝后历史和像素恢复。
