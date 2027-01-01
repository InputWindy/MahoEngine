# 场景计算 P0–P7 验收

2027-01-01，Windows x64。按[冻结稿 v1](ComputationFreeze.md)验收。共享能力的清单见[冻结基线](ArchitectureBaseline.md)。早期 P0–P5 的[执行和发布契约](SceneComputationAcceptance.md)继续有效。本文记录本轮新增的边界和实测结果。后续的 [P8–P12 交付验收](ComputationDeliveryAcceptance.md) 补充了反例修复、兼容要求以及合并回归入口。

## 可直接用于项目的部分

- 只有纯计算时，链接 [ComputeExpression](../Plugins/ComputeGraph/Expression/README.md) 即可。通过实参传入采样点，通过捕获传入已绑定的数据。一次编译可以供多次调用。批量计算使用 [ComputeRows](../Plugins/ComputeGraph/Rows/README.md)。需要按需交付或跨步状态时，再接入 [ComputeGraph](../Plugins/ComputeGraph/README.md)。
- 需要共享程序时，先选输出和合法宿主，再用依赖摘要接入执行图。主机批次使用 TaskSystem，设备物化使用 RDG，局部计算允许内联到已有宿主。状态确认、资源寿命和 Pass 同步仍各有唯一所有者。
- 需要顶点位移时，通过[组合修正](../Tests/Integration/ComputeDeform/README.md)声明顺序及上界。使用[材质输出接口](../Tests/Integration/ComputeSurface/README.md)选择轮廓或表面。用实际变体的名字绑定，核对宿主固定需要的资源。静态输入仍可以直连。
- 需要离线交付时，用 [CookOutput](../Tools/ComputeBake/PublicGraph/ComputeBake/Graph.h)请求已声明的输出。项目定义哪些状态能恢复、哪些输入必须在运行时重新绑定。部署时通过 [TSnapshot](../Plugins/ComputeGraph/Asset/Public/ComputeAsset/Snapshot.h)读成品。可对照[完整检查点](../Samples/ComputeFunction/README.md)与[仅保存初态](../Samples/ComputeDunes/README.md)两种用法。

## P0 对照与回归

| 原有能力 | 不足以解决的例子 | 本轮验证 |
|---|---|---|
| 执行图能交付版本化结果 | 一个视图只要输出 A，却被另一个输出 B 的设备捕获阻塞。逐个算术操作建节点还会把宿主实参误作全局资源 | P1–P2 按活跃输出生成签名，只有实际捕获形成父边。无 Vulkan、空依赖缓存的主机目标可编译和运行 |
| VF 能取数，材质有单段顶点位移 | 先横移再按新横坐标抬升，两次读取原位置会出错。上一帧的有序覆盖在相机移动时也不能用本帧像素判断 | P3 检查修正顺序、裁剪边界、非线性插值、投影、速度和历史有效性 |
| 原生与 MaterialX 有完整材质程序 | 只要轮廓时不应拉入表面纹理。字面零可安全裁剪的分支，在可覆盖默认值为零时仍要保留 | P4 分阶段选择，旧完整入口与 SURF v1 继续回归 |
| 已能保存端口和加载数据包 | 仅保存一个高度样本无法恢复带速度的波场。读取成品成功也不能证明改输入后能正确续算 | P5 独立进程重载、分叉续算和损坏拒绝。P6–P7 检查事件、多个消费者和领域交互 |

## 逐项证据

| 阶段 | 实际执行和通过判据 | 保留给项目的责任 |
|---|---|---|
| P1 | [表达式和绑定](../Tests/Integration/ComputeExpression/Cases.cpp)覆盖 60 种选择、3,840 组状态、1,024 层表达式。校验类型、语义、效果、目标、跨图误绑、旧函数快照、静态裁剪与修订稳定性 | 原生 Kernel 声明真实访问和副作用，决定采样语义。已绑定函数的图适配限主机数值捕获 |
| P2 | [真实设备执行](../Tests/Integration/ComputeExpressionDevice/Cases.cpp)将同源表达式用于 CPU 和 RDG 计算着色器。6 组参数 × 131 个位置 × 5 个通道，对照独立参考，3,930 项超差为零 | 支持有限单精度标量和 2–4 分量向量。CPU 检查非法值，GPU 输入域与精度由宿主保证。未承诺跨后端逐位相等 |
| P3 | [组合几何](../Tests/Integration/ComputeDeform/README.md)10 帧、40,960 像素，覆盖直绘、VisBuffer、遮罩、独立 CSM、上一帧与剔除。额外对象表为 0 字节。[运动回归](../Tests/Integration/GPUDrivenMotionTests.h)相机平移一像素后，40 个新显露像素均拒绝无效历史 | 固定拓扑和显式位移上界。法线、切线、变拓扑与任意历史纹理由项目提供或主动断开历史 |
| P4 | [材质输出](../Tests/Integration/ComputeSurface/README.md)覆盖 7 种原生组合、63 个字段子集 × 2 种零值语义、10 组底色权重。拒绝跨变体误绑和绕过声明的采样。真实加载并检查热改、直绘、Alpha 和加权 OIT 像素 | 原生表面代码保守地整段保留。MaterialX 为可选离线前端，部分字段选择限已支持表面模型。已有 SURF v1 不保留源图，不能据此恢复任意程序 |
| P5 | [跨进程往返](../Tests/Integration/ComputeFunction/RoundTrip.cmake)逐格核对 37 行，保存第 5 步，换后续输入推进到第 8 步。覆盖冷热缓存、版本失效、损坏拒绝与重建。另测水场 91 格 8 步、设备衔接 377 格，最大绝对误差均为零 | 编码、稳定身份、状态完备性和恢复条件由领域定义。设备句柄、运行时票据不落盘 |
| P6 | [发射器](../Plugins/ComputeGraph/Particles/README.md)测试连续发射、突发、碰撞、下步子事件、容量、取消、退场和重放。六步存活数 3、3、5、4、2、0。双视图 4,608 像素。独立设备粒子 11 步出生和退场各 96，5,896 个字无差异。离线火花 16 行、两个视图 | CPU 与设备路径独立选用。事件含义、列、积分器、排序和渲染方式由项目定义。未实现任意第三方特效资产的自动翻译 |
| P7 | [天气交互](../Samples/ComputeWeather/README.md)把积雪压实、水波和植被位移组合。35 格、4 步、两视图。交换请求顺序、移动相机、改风和改颜色分别重算 0、1、3、1 项。10 帧、40,960 像素核对颜色、深度、投影与回放 | 完整格网参与模拟，离屏画面取单格诊断区域。耦合规则和视觉风格保留在样例中 |

额外回归含 2D、Forward、GPU Driven、RDG 与 RenderFramework。设备列直达绘制的几何回归共 38 帧、202,752 个样本，含 8 次设备路径，模拟数据回读 0 次。验收程序会读回最终结果。规模回归最大 100,000 个静态对象，检查提交、像素、稳态传输与释放。没有把单机计时作为帧率保证。

## 最后反向验证 · 动态沙地

[独立项目](../Samples/ComputeDunes/README.md)程序化生成 17 × 17 格点。风输运、足迹、干湿度、扬沙、着色和编码均位于项目侧。除样例和测试的构建接线外，共享层不引入沙地类型、枚举或专用绘制分支。服务端为一次性无图形查询宿主，使用单独关闭测试、编译器和 Vulkan 的构建。

1. 关闭踩踏后，128 步逐行核对沙量守恒。改风向、边界脚印、重叠压实、降雨抑制和重复投递分别检查。脚印会压实地表，不能套用无踩踏的体积判据。
2. 离线只保存高度和湿度初态。服务端与绘制端读同一份 `Dunes.masset`，本次内容版本 `7990e12d4fc1d922`。中心高度从 0.75 米变为 0.434375 米。过期配方、越界或损坏必须失败。
3. [离屏验收](../Samples/ComputeDunes/Rendering/README.md)在同一设备比较直接生成与烘焙载入。初始帧和踩踏含扬沙帧的颜色、三路深度、虚拟阴影判断和计数完全一致。干湿对照有 304,644 个像素明显变暗，首步扬沙有 7,829 个像素变亮。两个对照各自的三路深度逐像素不变。六步留下六处凹陷，33 粒扬沙在场。
4. 画面使用单级 CSM。VSM 单独验证遮挡，每帧 16 页、262,144 对上下探针，缺页与未完成页均为零。与 CPU 独立投影相比，取深度误差 0.001 时，主视最多 2 像素超差，顶视 0，CSM 最多 2，均小于覆盖数的千分之一。烘焙用例 7 帧无 Vulkan 校验错误。

反例推动了两项修正。有序覆盖的历史判断改为按上一帧投影与抖动位置检查。地表和扬沙若共用同一网格量化范围，加入粒子会改变地表解码精度。样例分开发布两个网格，保留各自量化区间。

## 构建与复现

| 本机配置 | 专项结果 | 验证重点 |
|---|---|---|
| Shipping 静态，Vulkan，AssetCompiler，MaterialX | 43/43 | 真实设备、离线工具、跨进程载入、组合回归 |
| Development 动态，Vulkan，关闭编译器 | 32/32 | 动态模块、主机与图形运行时 |
| Shipping，空依赖缓存，关闭 Vulkan、外部提供方和编译器 | 12/12 | 主机计算、事件与领域逻辑 |
| Shipping，关闭测试和样例集合，单选沙地服务端 | 独立运行通过 | 加载另一构建产生的资产，查询非整数坐标 |

每组只统计所选 CTest，范围有重叠。首次 Development 回归中几何用例在程序启动阶段异常退出，单独复跑也失败。故障产物未列出预期的导入项，转储未显示 Maho 动态库。保留旧产物，仅重新链接该目标后恢复导入项，原用例连续通过 10 次，随后整组通过。没有确定故障产物的形成原因。额外使用 Development 读取 Shipping 烘焙的两份资产，电量的第 5 和第 8 步各 37 行与 Shipping 输出逐位相同。

在仓库根目录使用 PowerShell、VS 2022 x64 和本地依赖缓存。设备套件需要 Vulkan 及支持对应特性的设备。先把环境变量 `MAHO_MATERIALX_ARCHIVE` 指向本地已校验的 1.39.4 源码包。实测用独立构建目录汇总目标，以下用仓库预设指定等价目标。建议在独立工作树或不同输出目录分别运行各配置。

```powershell
$opts = '-DBUILD_TESTING=ON -DMAHO_BUILD_SAMPLES=OFF -DMAHO_TEST_GAME_TRANSPORT=OFF -DMAHO_BUILD_ISLAND_PREVIEW=OFF -DFETCHCONTENT_FULLY_DISCONNECTED=ON'.Split(' ')
$cpu = 'ComputeWorldSample ComputeGraphCases ComputeParticleCases ComputeInteractionCases ComputeSparkCases ComputeAnimationCases ComputeSnowCases ComputeExpressionCases ComputeWeatherHostCases ComputeFunctionCases ComputeEmitterCases ComputeDunesCases'.Split(' ')
$gpu = 'ComputeRDGCases ComputeGPUParticleCases MahoComputePlayback ComputeCanvasCases ComputeForwardCases ComputeScaleCases ComputeGeometryCases ComputeSparkSnapshot ComputeExpressionDeviceCases ComputeEmitterDeviceCases ComputeFunctionQuery ComputeDeformCases ComputeWeatherCases ComputeDunesServer ComputeDunesRendering'.Split(' ')
$regression = 'MahoGPUDrivenTests MahoGPUDrivenBackendTests MahoShaderParametersTests MahoRenderFrameworkTests MahoMaterialTests MahoRDGPipelineCacheTests MahoRDGGraphStress MahoRDGQueueStress'.Split(' ')
$tools = 'MahoMaterialXRenderTests MahoMaterialXCompilerTests MahoMaterialXAssetTests MahoComputeBake ComputeDeviceBakeCases ComputeDataBakeCases FieldBakeCases ComputeSparkBakeCases ComputeFunctionBake ComputeDunesBake'.Split(' ')
$filter = '^(Compute\..*|Graphics\.Compute.*|Integration\.(ComputeDataBakeCases|FieldBakeCases|ShaderParameters|RenderFramework|Material|MaterialXAsset|MaterialXCompiler|RDGPipelineCache|RDGGraphStress|RDGQueueStress)|Compute(Spark|Snow|Particle)Cases|Graphics\.(GPUDriven(Backend)?|MaterialX)|Build\.ProviderSelection)$'
$lean = '^(Compute\.(World|Graph|Animation|Interaction|Emitter|Expression|Function|Weather|Dunes)|Compute(Snow|Spark|Particle)Cases)$'

cmake --preset windows-shipping @opts -DMAHO_TEST_EXTERNAL_PROVIDERS=ON -DMAHO_BUILD_ASSET_COMPILER=ON -DMAHO_ASSET_MATERIALX=ON "-DMAHO_MATERIALX_ARCHIVE=$env:MAHO_MATERIALX_ARCHIVE"
cmake --build --preset windows-shipping --target @cpu @gpu @regression @tools
ctest --preset windows-shipping -R $filter --no-tests=error -V --output-on-failure

cmake --preset windows-development @opts -DMAHO_TEST_EXTERNAL_PROVIDERS=ON -DMAHO_BUILD_ASSET_COMPILER=OFF -DMAHO_ASSET_MATERIALX=OFF
cmake --build --preset windows-development --target @cpu @gpu @regression
ctest --preset windows-development -R $filter --no-tests=error -V --output-on-failure

cmake --preset windows-shipping -B Build/compute-cpu @opts -DMAHO_TEST_EXTERNAL_PROVIDERS=OFF -DMAHO_BUILD_ASSET_COMPILER=OFF -DMAHO_ASSET_MATERIALX=OFF -DCMAKE_DISABLE_FIND_PACKAGE_Vulkan=ON "-DMAHO_DEPS_CACHE_DIR=$PWD/Build/compute-cpu/Empty"
cmake --build Build/compute-cpu --config Shipping --target @cpu
ctest --test-dir Build/compute-cpu -C Shipping -R $lean --no-tests=error -V --output-on-failure
```

单选服务端见[样例构建说明](../Samples/ComputeDunes/README.md)。二进制与公共头需配套重编。冻结范围不涉及自动推导任意源码的读写、自动选择 CPU/GPU、全局融合、通用脚本语言或跨设备数值一致性。未验收移动真机、长期流送、设备丢失和持续帧率。离线发布的异常中断恢复仍按[工具说明](../Tools/ComputeBake/README.md#发布与恢复)执行。
