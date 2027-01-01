# Graphics 美术场景验收 · 2026-12-28

目标是让自动化宿主用可复查的材质、相机和渲染管线演绎外部场景。对应 [AGENTS.md](../AGENTS.md) 的五项验收目标。测量平台为 Windows x64、NVIDIA GeForce RTX 5070、Vulkan、两个飞行槽。下面分开记录资产正确性、GPU 像素读回、时域表现、资源统计和性能。

## 1　材质表达

[程序示例与导入契约](ArtMaterials.md) 给出同一个 DefaultLit 下的两种算法和实例编辑。表面程序只有一份，几何工厂提供顶点属性。可见性解析从工厂拉取量化顶点，恢复插值和显式梯度。遮罩与形状由独立数据决定，深度和阴影不执行无关的表面着色。GPU Driven、Forward、Forward+ 和 Sprite 的能力及差异按各自的输入表声明。

- [GPUDrivenSurfaceTests.h](../Tests/Integration/GPUDrivenSurfaceTests.h) 将 32 段不同程序分配给 4,096 个实例行，在一张图上绘制 8,192 个场景实例。预热 72 图，测 64 图。完整图像中每行恰好命中四个像素。连发两图，先将全部实例参数清零，再恢复。旧槽读回纯黑，新槽逐字节恢复。新增 Shader 编译 0 次。最终 Shipping 轮次每图 CPU 平均提交 566 µs，4,096 行批量清零和恢复的 CPU 编辑耗时分别为 664 µs、233 µs，编辑计时不含后续 GPU 绘制。另测同模型双色、直接与可见性解析、分桶、ORM 高光、遮罩等号、透明排序和覆盖率。
- [GPUDrivenTests.cpp](../Tests/Integration/GPUDrivenTests.cpp) 验证错误透明模板在挂载时拒绝，检测直接访问 Pass 参数和着色器导数。合法表达式中引用不存在的标识符，编译器将失败定位到 `Variant1` 第 2 行。解除挂载后查询返回 Unavailable。错误日志来自故意注入的输入。
- [GPUDrivenMotionTests.h](../Tests/Integration/GPUDrivenMotionTests.h) 验证材质接缝分点、无效骨骼权重和切线、损坏索引、顶点修改与覆盖率。两条光栅路径均保留烘焙后形成的缝隙。速度测试在读取 GPU 数据前完成诊断图读回，不能只等 CPU 侧提交。
- [ForwardAtlasCases.h](../Tests/Integration/ForwardAtlasCases.h) 覆盖移动档和 PC 档的图集边界、两级 mip、色彩空间、切线手性、发光和透明混合。以 320×180、2,048 个实例和 32 盏灯运行 96 图，默认和图集两档均达到稳态零创建、零销毁。移动档由 Windows 主机执行。Shipping 的移动图集与 Forward+ 图集的 Forward 区间中位数分别为 43.62 µs、97.50 µs。Sprite 另测 8,192 个候选、1,024 个可见精灵，单批绘制。

## 2　时域稳定

[TemporalRenderFeature](../Plugins/Graphics/Features/TemporalRenderFeature/README.md) 消费场景线性 HDR、深度、相机投影与可选物体速度。历史归相机所有。内部尺寸变化不触发窗口重建。光栅抖动与物体运动分开。读回同一物体的速度分量为 (+1/8, −1/16)，反向测试的 Y 为 +1/16，恢复后回到 −1/16，误差上限为一个半精度舍入间隔。

[时域测试](../Tests/Integration/TemporalPipelineTests.cpp) 覆盖遮挡、切镜、多视图交换、取消、录制失败和恢复。27 对抖动帧的测试边缘累计绝对差由 3,401 降至 189 个八位码值。固定输出 1920×1080，内部尺寸在 50% 与 75% 之间交替，预热 32 图后观测 64 图，临时纹理创建、销毁和尺寸回调均为零。Shipping 下该时域 Pass 的 64 个 GPU 样本中位数为 0.078 ms，P95 为 0.079 ms。真实窗口连续呈现五图，只有一次实际尺寸调整。相机补偿无法替代未提供的逐像素运动，尤其是透明物体和缺少上一时刻姿态的变形。

## 3　美术场景还原

图形集成测试 提供无窗口回放。仓库内置校准场景以解析几何计算独立像素参考。它排除亚像素边缘和透明条，透明由独立用例覆盖。本地浮空岛包来自既有离线导出，包含 1,009 个分段、16,562,697 个顶点、19,750,468 个三角形、126 份材质和 96 张纹理。测试 13 个固定机位、回切、8 步连续位移和撤销恢复。美术数据和机位图像保留在本地。

历史对照维持 1800×1200、排序 Alpha、无时域、透明背景。将输出逆转 sRGB 编码后，13 个固定机位线性 RGB8 平均绝对误差为 0.117 至 0.304。单通道最大差 84，单个机位任一通道误差超过 8 的像素最多 12 个，占 216 万像素的 0.00056%。没有把排序 Alpha 与加权 OIT 当作相同结果。可见背景演绎由 `--isle-sky` 显式采用原世界清单中两个半球的颜色，环境光仍使用原回放的天空球谐系数。测试另外覆盖大平移正交视图和无背景视图。

该回放使用静态网格、实时 VSM 和方向光。没有在该实景中测骨骼动画、卡片间接光、局部灯、NanoMesh 流送或实际交换链。专项测试分别覆盖这些能力。历史对照衡量版本差异，不能证明对原始美术软件的完全还原。

## 4　大场景性能与预算

材质纹理去重后为 193,460,684 字节，设备本地常驻几何为 502,097,688 字节。两种预算分别缩减一字节均拒绝该图，恢复预算后使用已确认的版本。这是常驻载荷，不含暂存、显存对齐、其他槽位和驱动额外分配。`FView::Residency` 提供准入控制，项目负责决定如何流送或驱逐。

[卡片、局部光和阴影](LargeSceneLighting.md) 给出独立测试口径。4,099 个稀疏对象的光照图逐字节匹配。最终 Shipping 轮次中，线性扫描 6 个样本平均 3,771.6 µs，空间索引 13 个样本平均 27.83 µs。MegaLights 双缓冲的样本从每像素两份各 16 字节减为各 8 字节。4K 两份约 126.6 MiB，明确禁用空间复用时一份约 63.3 MiB。卡片索引有额外内存与发布成本，光照耗时受相交分布影响。

### 浮空岛实测

以下为最终 32 线程分组版本，使用 Shipping。所有时间单位为毫秒。表中 `RenderFrame` 为 CPU 调用中位数，提交确认为该调用开始到宿主观察到提交结果的中位数，包含排队和回压。最后三列是 RDG 图形队列已测区间之和的最近秩分位。稳态测量期间不做画面读回。异步计算单列，未计入图形区间，因此不能把它与单队列的差值当成加速量，也不能从表中推算整机帧率。

| 机位 leaflet 稳态 | GPU 样本 | RenderFrame | 提交确认 | GPU P50 | GPU P95 | GPU P99 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1800×1200，历史排序 Alpha | 95/96 | 0.485 | 3.127 | 3.010 | 3.245 | 3.487 |
| 1800×1200，排序 Alpha 和天空 | 95/96 | 0.404 | 3.114 | 3.008 | 3.204 | 3.282 |
| 1800×1200，加权 OIT、天空、时域 | 95/96 | 0.438 | 3.234 | 3.123 | 3.508 | 3.540 |
| 同上，启用异步计算 | 95/96 | 0.446 | 3.620 | 2.515 | 2.725 | 2.835 |
| 3240×2160，加权 OIT 和天空，第一轮 | 63/64 | 0.466 | 5.791 | 5.664 | 6.056 | 6.251 |

3240×2160 第一轮的资产导入为 1,877 ms，渲染初始化为 3,416 ms。第一张图的 CPU 调用为 541 ms，GPU 图形区间合计 27.73 ms。资源装入与首次管线准备仍有明显开销。表中切镜数据分开列出，不并入稳定近景。回切 `leaflet` 后可见阴影页由首次 545 页恢复为 545 页。

| 3240×2160 首轮机位 | VSM 页 | VSM 合计 ms | 图形区间合计 ms |
| --- | ---: | ---: | ---: |
| leaflet 冷启动 | 545 | 1.358 | 27.732 |
| filament | 415 | 1.079 | 6.102 |
| floret | 394 | 0.926 | 5.611 |
| grain | 483 | 2.720 | 7.624 |
| alluvium | 424 | 1.124 | 6.399 |
| fleur | 175 | 0.710 | 4.920 |
| field | 461 | 3.239 | 9.945 |
| bough | 647 | 2.964 | 10.413 |
| grove | 621 | 1.680 | 7.175 |
| summits | 323 | 0.511 | 3.321 |
| shore | 649 | 4.277 | 11.893 |
| verge | 601 | 2.757 | 8.847 |
| landscape 全岛 | 172 | 5.003 | 10.110 |

VSM 以同一组 13 个机位做三轮分组、三轮线性测试。每轮精测簇由 3,218,540 减至 870,648，三角数均为 83,811,530。各轮 13 个机位的阴影总和再取中位数，线性 28.78 ms、分组 28.97 ms。其中页光栅分别为 21.57 与 21.30 ms。**实景没有证明阴影总耗时下降。** 切镜时继续关注大三角形在多页上的覆盖面积。`MinSpatialClusters=0` 可保留线性投影。

## 5　自动验收与复现

> 以下命令和测量结果对应当时的场景回放工程。通用引擎分支不包含完整的 `GraphicsValidation` 宿主和场景数据。需要可直接运行的无窗口图形验证时，参见[动态沙地诊断](../Samples/ComputeDunes/Rendering/README.md)和[计算验收](ComputationDeliveryAcceptance.md)。

Windows Development 动态链接通过 137/137，耗时 78.20 s。Shipping 静态链接通过 137/137，耗时 64.69 s。在 `Maho` 根目录分别执行下列命令。测试包括 CTest 内置校准和真实窗口用例。外部场景需要已转换的文件，路径约定见场景回放说明。

```powershell
cmake --preset windows-development
cmake --build --preset windows-development --parallel 8
ctest --preset windows-development --output-on-failure -j 1
cmake --preset windows-shipping
cmake --build --preset windows-shipping --parallel 8
ctest --preset windows-shipping --output-on-failure -j 1

$exe = '.\Binaries\Windows\x64\Shipping\MahoSceneReplayTests.exe'
$common = @('--scene', $scene, '--width', '1800', '--height', '1200', '--frames', '96', '--require-timings')
& $exe @common --single-queue --sorted-alpha --reference-linear $old --output Saved/Alpha
& $exe @common --single-queue --isle-sky --sorted-alpha --output Saved/Sky
& $exe @common --single-queue --isle-sky --temporal --output Saved/Temporal
& $exe @common --isle-sky --temporal --reference Saved/Temporal --output Saved/Async
$stress = @('--scene', $scene, '--width', '3240', '--height', '2160', '--frames', '64', '--require-timings',
            '--isle-sky', '--single-queue')
& $exe @stress --output Saved/Stress
& $exe @stress --linear-casters --reference Saved/Stress --output Saved/Linear
```

共十轮，四轮 1800×1200，每轮 194 张成功图。六轮 3240×2160，每轮 162 张成功图。总计 1,748 张成功图、393 项图像检查。每轮另含两次预算拒绝和一次主动撤销。异步与单队列对照的 13 个固定视角和两步运动图像逐像素一致。多轮 3240×2160 存在极少数不同像素，按原回放工程 `Metrics.cpp` 的双阈值检查。图像验证与绝对时延分开，报告通过只说明满足列出的条件。

- **资源退役。** 首轮短预热在异步模式下观察到旧资源延后销毁。RDG 的闲置回收周期为 64 个执行序号。当前保留 6 张预热和 66 张退役观测，后者禁止创建并记录回收数。最终异步组回收 46 个对象，其他组为零。随后所有稳态图临时资源零增删、常驻上传和设备拷贝为零。
- **计时覆盖。** 在已有提交确认后读取 RDG 已回收的样本，按原图 ID 匹配。固定机位经历槽轮转后才开始故障注入。要求每个固定机位时间戳完整。逐图复核有数据的区间数等于实际执行 Pass 数减去异步计算 Pass 数。稳态最后一个在途样本未计入分布。对缺失数据不作补零。最终额外在报告中剔除设备容量截断的区间，逐图验证上述十轮原始数据均符合此规则。随后另跑 Shipping 异步时域与 Development 高分辨率对照，分别通过 44 项检查，验证错误与警告为零。
- **平台。** Android NDK 27.2.12479018、ARM64、API 26 两种配置交叉编出 RHI、Material、VSM、SurfaceCache、时域及相关 Feature 静态库。Forward、ForwardOverlay、Sprite、GPUDriven、Temporal 五个测试翻译单元另做语法检查。默认移动样例没有选择图形后端，验证目标显式选择 Paths、Log、Config 和 RHI。CMake 通过 `MAHO_VMA_INCLUDE_DIR` 查找现有 VMA 单头，不把宿主 Vulkan 头覆盖到 NDK。未在 Android 真机上运行，未完成 Linux、macOS、iOS 原生验收。
- **适用边界。** 结果支持本次 Graphics 冻结。量产仍要按项目验证真实材质程序规模、原作语义映射、长时稳定性、设备族、功耗、冷启动和切镜预算。本机的像素与时间数据不能替代这些验收。
