# Graphics 冻结与验收

## 场景计算结果接入

2027-01-01，Windows x64，Vulkan 离屏。Development 与 Shipping 均通过原几何专项的八项回归和新增四项图形用例。2D 画布、Mobile 3D、Forward+ 和 GPU Driven 通过各自公共接口接收结果。新增刚体实例字解决共享材质行无法区分两个实例的问题。Forward 会拒绝声明该输入的程序。连续区间写入仅作用于 GPU Driven 操作链首项。新增 8 张图从设备模拟直接生成刚体行，模拟结果无需回读。独立 CSM 和 VSM 对所选投影物检查实例覆盖依赖，其他未选材质不影响有效投影物。见[双视图读回](../Tests/Integration/ComputeGeometry/README.md)、[显存与时序](../Tests/Integration/ComputeScale/README.md)和[完整验收范围](SceneComputationAcceptance.md)。

## GPU Driven 几何输入与材质协议

2027-01-01，Windows x64，Vulkan 离屏。Development 动态链接和 Shipping 静态链接均通过 8 项 CTest。包括 Graphics.GPUDriven、Graphics.GPUDrivenBackend、Integration.Material、Integration.ShaderParameters、Integration.RenderFramework、Integration.RDGPipelineCache、Integration.RDGGraphStress 和 Integration.RDGQueueStress。Development 首次暴露蒙皮位移深度路径的未使用 UV0 输入。修正后在不放宽 Vulkan 校验条件的情况下复测通过。

变更涵盖 GeometryRenderFeature、MaterialResolveRenderFeature、Material 与 RDG 的缓冲写入声明查询。详见[接入协议、测试和限制](GPUDrivenGeometryOperations.md)。未改变 RHI、Gameplay 或共享构建选择。既有独立 VSM 和 CSM 回归保留，新增几何共享验证限于图内视图和 DepthOnly 阴影捕获。未测其他平台。

## T28 共享几何与阴影更新

2026-12-30，Windows x64，Development 动态与 Shipping 静态。专项范围为 GeometryRenderFeature、MaterialResolveRenderFeature、VirtualShadowMap 和对应测试。无新依赖，未改变 Gameplay、RHI、RDG 或其他模块的构建与所有权约定。

**缺口与边界**　旧的刚体变换增量路径无法表达混合场景的蒙皮姿态。仅改变一个骨架，也会重新准备完整绘制表。候选数相同不代表物体、资源或上一次成功提交相同。投影图像原位修改也不必然改变场景号。为此保留原有 Build 和失败回退，添加以下受约束的路径。

- `GPUDriven::UpdatePoses` 接受默认后端封存的场景及直接后继快照。网格、材质、位移上限和其他资产沿用同一版本。调用方必须在资源换版、LOD 变化、原点变化、漏帧或接口拒绝时用完整输入调用 Build。新旧调色板按姿态标识、版本和骨架验证，骨骼数不兼容时不用原运动历史。普通可编辑副本不能继承布局证明。
- `FScene::SkinVertices` 与静态顶点采用一致的连续、写时复制存储。显式依赖旧 vector 类型的外部写入者改用 Edit()，只读者使用 const 访问。公共结构布局变化，外部二进制消费者须重编。
- 树更新沿变化叶子的父链合并，密集编辑回退到线性扫描。每条更新链最多保留一份额外退役节点数组。4 KiB 块版本只在同一所有者内比较，分支、丢帧和在途引用分别核对。没有可用副本时完整复制。按实际退役槽同步绘制表，按最后接受帧生成运动数据。
- `FResidencyLimits::bDeviceHierarchyTables` 默认为关。普通层次视图可选择把对象、候选和绘制窗口加入设备几何预算。虚拟几何与无层次视图保留原路径。预算不足拒绝本次请求。
- 投影列表验证封存前缀，按实际变换、索引、量化域、分段、材质、遮罩和图像版本决定复用。可变输入回退重建。图像原位改动仍需更新 ImageRevision，零表示未知。VSM 用每层固定 2 KiB 的 128 × 128 页位图标记局部失效，保持旧新边界与失败重试。软阴影在满足条件时分组读取，缺页回退原查询，采样预算由调用方控制。
- 紧凑延迟材质路径仅对受支持的桌面着色器在点顶点阶段求值，其他路径保留片元求值。跨场景前向像素对照与延迟受光像素对照分别测试。

**验收**　两种构建运行 Graphics.GPUDriven、GPUDrivenBackend、Lighting.VSM、ShadowFeature、SceneReplay 和 SceneReplay.Temporal。回归包括封存副本、多个骨架共用姿态、失败后重试、变化与稠密分支、投影材质变更、动画阴影稳定期无新增分配、遮挡解除及 96–160 个实例的十帧完整重建对照。合成用例为几何与材质代理，未测完整 NPC 行为。其他平台未复测。本专项结束后上述实现及接口重新冻结。

## 实景回放与光照

2026-12-30，Windows x64 的 Development 和 Shipping 分别通过现有 21 项 Graphics CTest。几何、光照与桌面后处理恢复冻结。[架构基线](ArchitectureBaseline.md)收录最新清单。没有扩展 Engine、RHI、RDG、Gameplay 和共享构建接口。

- GeometryRenderFeature 在包含蒙皮批次的场景中也封存不可变几何列。阴影投射可复用连续的刚性不透明前缀。检查几何存储身份、变换、量化边界、绘制与分段范围、层级及材质约束。顶点位移、可编程剪影和不满足条件的段走原有路径。动态尾部按当前姿态更新。相同 Morton 键保持原三角形顺序。已退役且设备和用途兼容的空间可再次分配，缓冲区容量与有效簇数独立。
- GeometryRenderFeature 的同步 CreateVirtualCasters 接口保持原行为。PrepareVirtualCasters 可按历史快照提前计算 CPU 数据，在 GPU 使用方退役后用 PublishVirtualCasters 提交，独占复用已释放的缓冲区。准备结果只能消费一次。设备实例、历史基线或图像修订号不匹配时拒绝发布，不推进历史。调用者维持设备、插件、材质纹理及采样注册的有效期。测试覆盖准备期缓冲统计、输入对象修改、重复提交、过期历史和无历史路径。
- FMaterialShadingModel 新增三个默认关闭的延迟光照选项。ProbeReflection 在已有低频反射体积且没有镜面立方图时提供入射环境反射。BackWeight 指定背向半球混入的漫射比例。SunDiffusion 在启用太阳可见度重建时提供 RGB 世界空间扩散长度和权重，按邻域深度、法线和材质模型筛选太阳漫反射贡献。该近似要求项目声明朗伯漫反射，局部光、镜面和自发光保持独立。相同模型相交时没有物体级隔离，离屏散射与体积多次散射不在本契约内。新增字段参与图签名与有效载荷检查，应重建所有使用此声明的二进制。
- 材质覆盖表达式可调用 OrderedCoverage(alpha)，以 4×4 有序掩码估计面积覆盖。项目可按纹理坐标平移积分区间，减少多层重合。GPUDriven 测试同时读回颜色、深度与速度，检查半覆盖、位移与历史失效。阴影使用各自的光栅坐标。无额外顶点列时，蒙皮后缀的覆盖程序允许复用不透明刚体前缀，动态边界、材质行和修订仍逐次验证。
- 光照测试在独立场景中切换探针，验证自定义模型开关和恒定太阳辐照度的保持。默认材质不分配额外附件。
- LightingRenderFeature 允许项目选择全景背景、六向局部漫反射探针与太阳可见度重建。全景使用线性半浮点 2∶1 图像，与半球背景互斥。照明和可见背景由独立输入控制。六向图集按正负 X、正负 Y、正负 Z 排列，边界过渡到天空球谐。开启低频反射且没有镜面立方图时，标准材质可从探针估算反射光。屏幕空间遮蔽只影响间接光。
- 桌面 PostProcessRenderFeature 可通过 FDepthOfField 指定透视镜头与反向深度范围，当前帧的 FLensFocus 可覆盖对焦距离。单层深度无法恢复遮挡物背后的颜色。LogLattice 使用 N² × N 的 RGBA16F 显示变换，红、绿通道为平面坐标，蓝通道按切片插值。外部纹理由调用者保有至图执行完毕。默认路径无需提供这些输入。
- 验收覆盖投影缓存失效、无直射光金属的反射开关、非法光照输入、奇异镜头、缺失查找表、三通道交换及透明轮廓。另用 450 帧外部工程验证实机输出。双缓冲回读、数据烘焙、相机和项目材质由该工程负责。此次未运行全部非图形测试或其他平台。

## 历史验收

**2026-12-29 材质资产专项收尾。** MaterialX 离线前端、表面编解码、实例绑定和按管线校验光学透明度已验收，Graphics 恢复冻结。最新清单见[架构基线](ArchitectureBaseline.md)，[专项记录](MaterialX.md)单列闭环验证、实景误差和未覆盖的语义。以下为历史版本。


## 2026-12-29 对象历史、图提交和管线依赖

**P0、P1 专项结束，Graphics 整体重新冻结。** 从 `9252be2` 到 `1ecf8f0` 的变更随[引擎架构基线](ArchitectureBaseline.md)收录。截至 `b4c78aa`，Graphics 目录、实景样例和回放入口与 `1ecf8f0` 相同。按[冻结清单算法](GameplayAcceptance.md#冻结清单)复核 `Plugins/Graphics/` 的 269 个 Git 文件，SHA-256 为 `d5c8f8744d92a7e154f5d4162e320177252c6595c69db1e82e03ec22d529c033`。下文保留各历史版本的清单。

| 专项 | 冻结行为 | 本轮复验用例举例 |
|---|---|---|
| P0 对象身份与连续性 | 重排保留身份，换代和视图历史不匹配拒绝旧值。 | `Graphics.GPUDrivenBackend`、`Graphics.GPUDriven`、`Graphics.TemporalPipeline` |
| P0 跨图确认 | 依据实际提交结果发布历史，录制失败不推进前态。部分提交后若写入状态不明，停止依赖未知结果的工作。 | `Integration.RHIFailure.GraphPartial`、`Integration.RHIFailure.GraphUpload`、`Graphics.SceneReplay.Temporal` |
| P1 管线组合与依赖 | 由生产者推导配套实现，校验非法组合，分簇灯光可独立运行。 | `Integration.RenderFrameworkPruned`、`Graphics.Lighting.Clustered`、`Graphics.ForwardOverlayPipeline` |
| P1 增量与同步 | 逐槽核对实际内容，增量对照全量，跨队列等待从首次消费开始。 | `Graphics.GPUDriven`、`Integration.RDGQueueStress`、`Integration.RDGGraphStress` |

### 收尾复验

Windows x64 的 Development 动态链接与 Shipping 静态链接各通过 174/174 项，均无跳过。两套配置分别运行浮空岛窗口预览，各完成 72 次呈现，覆盖移动、旋转、复位、近景、全景及横竖尺寸切换。

按[复现步骤](RenderHistory.md#复现)运行 Shipping 离屏回放。浮空岛 1800×1200、13 个机位、1,009 个分段、126 份材质。单队列、延后拒图、异步计算三组各接纳 197 张图，通过 33/33 项检查。每组的 17 张 PPM 与专项结束时同配置的留档逐字节一致，共 51 张。三组间同名图也一致。恢复图均命中 353 个 VSM 页、重画 1 页。每组 96 张稳态图的临时资源创建与销毁均为零，回放报告中阻塞上传、验证错误和警告均为零。

| 单次回放稳态 P50 / P95，单位 ms | 单队列 | 延后拒图 | 异步计算 |
|---|---:|---:|---:|
| 驱动线程 RenderFrame | 0.495 / 0.621 | 0.555 / 0.740 | 0.523 / 0.719 |
| 到 CPU 提交确认 | 9.230 / 10.376 | 9.236 / 10.548 | 9.520 / 10.303 |

计时终点为提交确认，GPU 可能仍在执行。每种配置仅回放一次，未锁定频率，不能据此判断跨版本速度变化。历史的增量成本、显存代价、队列等待与实景对照见[专项报告](RenderHistory.md)。本轮没有重测其他平台。

## 2026-12-28 逐 Feature 失效判断与预算

**Graphics 整体重新冻结。** 自 `af3f493` 开始的专项已结束。RenderFramework 按图分配份额，各后端根据实际输入判定失效并核算成本。冻结范围含多视图共享额度、时域与深度历史、阴影页、GI 卡片、灯光筛选、几何驻留和绘制预算。对应的 [Gameplay 增量快照](GameplayAcceptance.md)同步恢复冻结。

Windows Development 与 Shipping 各通过 138/138 项 CTest，浮空岛窗口各验证 72 次呈现。三组离屏对照共执行 1,773 张图，默认组 51 张输出与基线逐字节相同。128 页目标仅用于压力验证，保留默认画质策略。详见[预算契约、回放与性能结果](RenderInvalidationBudget.md)。Android arm64-v8a API 26 两种配置仅交叉编译相关目标。本轮未在 Android 真机、Linux、macOS 或 iOS 上运行。

按[冻结清单算法](GameplayAcceptance.md#冻结清单)核对 `Plugins/Graphics/` 下的 259 个版本库文件，SHA-256 为 `d1a65f9472656f24ce1ac7bbdf0b45d5eff055e0cfc2e0805e25401cf4be9a48`。下文保留历次验收与当时的清单。

## 2026-12-28 材质程序、实例相关性与阴影采样

**Graphics 整体重新冻结。** 从 `89dc1fa` 开始的专项已结束。各 RenderFeature 根据自身输入推导 Relevance。实例声明参与资格，管线以 Traits 选择后端。同一批次的投射、接收和位移差异无需逐实例创建着色器变体。

- [材质公共前端](MaterialFrontendAcceptance.md)和[独立程序验收](MaterialProgramsAcceptance.md)覆盖具名资源、跨阶段传值、编译与调度、VertexFactory 和 Material Resolve。[光照与 GBuffer](SurfaceLighting.md)记录模型装配契约和边界。
- [实例渲染验收](RenderParticipation.md)覆盖 8,192 个实例在同一批次混用 64 种设置、稀疏更新、共享缓冲与失败恢复。对应的[Gameplay 快照](GameplayAcceptance.md)同步恢复冻结。
- [阴影验收](ShadowSamplingAcceptance.md)记录接收面偏差、逐视图抖动、交叉遮挡和真实透光缝的对照。单层深度对重叠草叶仍有小幅漏光残差。

Windows Development 与 Shipping 各通过 138/138 项 CTest。浮空岛回放覆盖 13 个机位，两种配置的交互预览各通过 72 次窗口呈现。Android arm64-v8a API 26 两种配置只交叉编译相关目标，本轮未在 Android 设备、Linux、macOS 或 iOS 验证。

按[冻结清单算法](GameplayAcceptance.md#冻结清单)核对 `Plugins/Graphics/` 下的 256 个版本库文件，SHA-256 为 `7628c110919c89598fa97314cf39a4e8d6df681fb6b65f2519577f4109d6085b`。下文保留历次验收与当时的清单。

## 2026-12-28 材质表达第一阶段

**Graphics 整体恢复冻结。** 本轮从 `784a7ec` 开始的材质表达专项授权已结束。共用的表面、世界位置偏移与覆盖率程序替代独立的可见性风摆和遮罩入口。用法与限制见[材质约定](ArtMaterials.md)，测试方法、实景结果和性能代价见[材质专项验收](ArtMaterialAcceptance.md)。本轮未变更 Engine、资产、Gameplay 或原始场景文件。

按[冻结清单算法](GameplayAcceptance.md#冻结清单)核对 `Plugins/Graphics/` 下的 245 个版本库文件，SHA-256 为 `e56a7bf290a22af76838318c3d335a1edc4e78b3be5401713dec5529c604fdb1`。目录外的样例、测试和验收记录单独维护。

## 2026-12-28 美术场景与材质程序

Graphics 整体恢复冻结。[本轮验收](ArtSceneAcceptance.md) 记录材质表达、时域、场景还原、预算与性能、自动化回放。Windows Development 与 Shipping 各 137/137。Android ARM64 交叉编译，移动档桌面测试与移动实机验收单列。公开编写方式见[美术材质](ArtMaterials.md)，[大场景光照](LargeSceneLighting.md) 记录算法取舍与对照。原有验收章节保留当时的接口、设备与统计口径。

## 2026-12-28 四条渲染管线与 Graphics 重新冻结

[组合表、装配代码和各管线限制](../Plugins/Graphics/Features/README.md) 是本轮接口基线。整个 `Plugins/Graphics` 恢复冻结。原集中绘制入口已删除。各 Feature 选择后端、类型化输入输出及相应 Shader 参数块，[RenderFramework](../Plugins/Graphics/RenderFramework/README.md) 校验并装配。Gameplay 仍发布原有快照。Engine、Gameplay、资产实现本轮没有修改。后续各节中的旧类名、目标和测量仅记录当时版本。

### 回归范围

- Windows x64，RTX 5070，Vulkan。Development 动态与 Shipping 静态均以单进程顺序完成 133/133。Development 再连续重复 `Graphics.SpritePipeline`、`Graphics.ForwardPipeline`、`Graphics.ForwardOverlayPipeline`、`Graphics.Lighting.Mixed`、`Graphics.GPUDriven`、`Integration.RenderFrameworkPruned`、`Integration.UIRenderOnly` 各三次，21 次均通过。
- 测试在离屏纹理上读取像素及计数。2D 检查旋转剔除、双图集混合、可选平面 CSM、场景和显示两种画布。两条前向检查实例、光源筛选、烘焙辐照、CSM、透明排序、可选 HZB 和精灵。GPU Driven 同图覆盖 BVH、NanoMesh、历史遮挡复测、实时 VSM、MegaLights、SurfaceCache、延迟光照、OIT、精灵、后处理、UI 和输出。移动精灵位置验证其先覆盖玻璃、再被屏幕 UI 覆盖。专门的光照测试覆盖无阴影、CSM、VSM、混合布局和自定义采样。
- 静态检查拒绝缺失生产者、重复输出、错误的采样组合、缺少反馈步骤、透明模板错配，以及服务被裁剪的必需 Feature。运行期覆盖低设备限额、无效输入、编译异常、挂接和图中止后重试、缺失后续结果、黑板构造抛错以及调度前清除声明期借用。
- Android ARM64 API 26，NDK 27.2，Development、Shipping 交叉构建相关后端静态库。用对应 Clang 编译参数对 `SpritePipelineTests.cpp`、`ForwardPipelineTests.cpp`、`ForwardOverlayPipelineTests.cpp` 和 `GPUDrivenTests.cpp` 执行语法检查。未链接或运行 Android 测试程序。移动档位性能来自 PC 显卡。Linux、Apple 和移动端实机本轮未验收。

### 性能与采样边界

下表是上述 Windows 两次完整回归的单次样本，单位为微秒。每列负载不同，不用于横向排名。CPU P50 / P95 包含驱动端可能发生的槽位背压。GPU 只统计各行注明的 Pass。

| 测试负载 | Development CPU P50 / P95 | Shipping CPU P50 / P95 | Shipping GPU 观测 |
|---|---:|---:|---|
| Sprite，8192 个候选，1024 可见，48 张图 | 213.3 / 296.5 | 161.7 / 185.2 | 一次合批绘制，未采 GPU 时间 |
| 移动档，320×180，2048 实例、32 灯，96 张图 | 715.5 / 4445.4 | 149.0 / 255.1 | 93 个样本的 Forward 各 Pass 耗时和 P50 为 43.30 |
| PC Forward+，同样场景和张数 | 672.3 / 1111.5 | 209.8 / 334.5 | 90 个样本的 Forward 各 Pass 耗时和 P50 为 100.64 |
| PC GPU Driven，128×128，60 Pass，预热 72 张、测 24 张 | 4055.7 / 4650.5 | 778.9 / 1013.9 | 19 张图有有效采样，已计时的图形 Pass 耗时和均值 140.06 |
| 单独的加权 OIT，24576 候选，预热 72 张、测 48 张 | 970.9 / 2275.2 | 515.4 / 932.2 | 44 个有效样本，绘制均值 155.53，合成均值 2.13 |

Sprite 和前向测 `RenderFrame` 调用，GPU Driven 整图的测试函数还包括 `WaitForSubmissions`、历史确认和断言。该等待检查提交结果，未要求设备空闲。异步计算、无时间戳的 Pass 和队列间重叠不能由图形 Pass 耗时和反推。OIT 独立测试测从推进到录图提交。所有数字都来自合成验证场景，未重新测浮空岛或真实游戏帧率。

两条前向预热后的临时资源创建和销毁都为零。GPU Driven 整图稳定段在两种配置下均复用 1224 次缓冲、264 次纹理和 48 次堆，对应设备对象创建销毁均为零，常驻几何未重复上传。独立 4096 材质、8192 实例的 64 图压力场景，两种配置的提交均值分别为 1028.22 和 594.14 微秒。三轮 Development 复跑分别为 1036.26、1039.27 和 1054.32 微秒。

旧版仅有 Development 的单次对照。相同的 4096 材质压力测试曾为 1089.22 微秒。4096 实例的 PC Forward 材质样例连续更新平均每图 599.27 → 571.88 微秒，2D 画布样例为 646.51 → 669.84 微秒。画布样例这次约高 3.6%。单次差异未隔离系统负载，不能据此判定加速或回退。移动档在 Development 的 CPU 长尾仍明显，需结合目标设备继续观察。

## 2026-12-28 阴影和能力校验冻结记录

[Graphics 冻结范围](../AGENTS.md#graphics-与-gameplay-冻结范围) 覆盖 `Plugins/Graphics` 的公共契约、实现、依赖和构建接入。RenderFramework 能力校验和阴影专项均已结束。基线包括按 Traits 声明硬件需求、编译期组合阴影生成与光照采样、同图多视图混用 CSM 与 VSM，以及从同一份 Gameplay 快照准备两种投影输入。项目可通过现有接口组合后端。Gameplay 继续只交付与渲染后端无关的只读数据。

该阶段回归为 130 项。后续各节保留对应开发阶段的实测配置、样本和限制。Android 仅交叉编译，未做移动端实机验收。

## 2026-12-28 同一 Gameplay 场景的 CSM 与 VSM 输入

[实现与装配示例](../Plugins/Graphics/Features/ShadowRenderFeature/README.md#同一份场景输入) 由渲染侧用同一份 Gameplay 快照和匹配的资产构建一次 `FScene`。两个可独立链接的几何适配器消费 `FShadowScene`，按投影内容建立各自的驻留数据。每个视图通过所选 Traits 的 `Prepare` 得到本图请求。CSM 按级选 LOD，VSM 对每个投影包赋予独立的缓存版本。本次输入适配没有修改 Gameplay、RHI、RDG、Material 或 VirtualShadowMap 的实现。

### 正确性和恢复

- Windows x64 Development 和 Shipping 全量 CTest 分别通过 130/130，耗时 75.03 和 54.90 秒。另将 `Graphics.ShadowFeature`、`Graphics.GPUDriven` 及 5 个 `Graphics.Lighting.*` 分别连续运行 3 次，两种配置都通过。专项未出现图形验证层错误或警告，故障注入有预期的录制错误日志。
- [三视图测试](../Tests/Integration/GPUDrivenShadowAdapterTests.h) 同图绘制实时 VSM 主视图、实时 CSM 捕获与无阴影捕获，对照主视图两侧像素和捕获视图的 HDR 像素。保持同一快照与版本不变，验证 UV 翻转、正常采样、无纹理透明度低于及等于阈值、超界坐标的钳制采样。每次更换投影包均重画 4 页，重复使用时命中 4 页。覆盖跨图请求、CSM 分辨率错配、首图取消、准入拒绝、并行录制失败与随后成功提交。
- [几何测试](../Tests/Integration/GPUDrivenShadowSceneTests.h) 对同一批静态、动态、实例、植被、HLOD、骨骼、样条和地形对象，核对 CSM 近远级的索引数 108、60 以及 VSM 的 26 个簇与 156 个索引。覆盖空投影层、实例级材质覆盖、地形数据缺失和损坏的区间。非刚性路径另有[手算世界坐标与 UV 检查](../Tests/Integration/ShadowVertexTests.cpp)。本轮没有逐一对这八类代理做双后端像素比对。
- [级联投影](../Tests/Integration/CascadeProjectionTests.h) 覆盖正交、透视、偏轴、无限远、正反深度、极向光、整纹素对齐和失败时保持输出不变。MSVC x64 AddressSanitizer 单独运行顶点和投影测试 10 轮，未报告内存错误。另用本地临时程序在同一检查器下验证 65536 个随机旋转、偏轴、反向无限远视锥，固定种子 314159，每级检查两侧截面共 8 个角点及向光源延伸的 8 个位置，四级共 4194304 个探测点，均在采样范围内。该附加试验未加入 CTest。
- Android ARM64 API 26、NDK 27.2 两种配置均交叉编译了两个场景适配器及两个实时生成后端。以 NDK 编译参数对 `GPUDrivenTests.cpp`、`ShadowVertexTests.cpp`、`ShadowFeatureTests.cpp` 及 5 种光照组合做语法和模板实例化检查。检查中修正了材质行不完整类型和 Clang 对模板内立即函数的处理差异。CSM 适配器的 Android 编译参数和 Windows 项目依赖均未引入 VSM。未在 Android 真机运行，本轮未测 Linux、macOS 或 iOS。

### 三轮计时的中位数

Windows 离屏 Vulkan，RTX 5070。各列属于独立负载，不能直接相加。

| 配置 | CSM 建包 ms | VSM 建包 ms | 两包重试导入 µs/图 | 四级投影 µs/视图 | 三视图送图 µs/图 |
| --- | ---: | ---: | ---: | ---: | ---: |
| Development | 5.241 | 5.342 | 2.73 | 0.485 | 2162.65 |
| Shipping | 5.301 | 5.899 | 2.23 | 0.345 | 272.30 |

- 建包使用已构建的 8192 实例、24576 个候选区间。计入 CPU 顶点变换、LOD 整理、设备缓冲分配及暂存写入，不含场景解析和 GPU 复制。首次测试发现等尺寸实例在不同位置会形成略有不同的浮点边界。现在保留精确边界，在逐级选定 LOD 后合并连续且状态相同的区间。此数据集的 CSM 输出 2 个绘制区间，VSM 输出 24576 个簇。64 次重试导入包含建图、导入、检查与弃图，无 GPU 执行。
- 投影测试连续拟合 4096 个四级视图。三视图测试使用 128×128 遮罩场景，预热 72 图后计时 96 图，包含任务推进、渲染声明、提交与批尾等待接收，不含主机像素读回。稳定批次 RHI 缓冲、纹理、堆的创建和销毁均为 0，无新增阻塞上传或主机读回。此处为调用方的平均耗时，不能代表复杂场景的 GPU 阴影成本。
- 两条路径展开实例并持有各自的设备缓冲。完整换包成本仍存在，重复视图可复用。地形需要同版本 CPU 高度样本。匹配遮罩边界时由提供方将 VSM 贴图注册为 `LinearClamp`。风摆、仅提供冷页的几何与分块增量更新不在本次适配内。

## 2026-12-28 阴影生产与光照采样的编译期组合

[阴影管线](../Plugins/Graphics/Features/ShadowRenderFeature/README.md) 通过 `TShadowPipeline<...>` 选择布局，生产者 Traits 决定请求与输出，`TDeferredLightingRenderFeature` 使用同一管线类型。共同接口不枚举 CSM 和 VSM。实时 VSM、无纹理 VSM 和预建 VSM 共用采样布局，实时与预建 CSM 共用另一种布局。可选能力的最低要求在编译时合并，挂载时由 RenderFramework 对照实际设备和策略。

### 验收范围

- Windows x64 Development 和 Shipping 分别通过 130/130 项测试，耗时 78.64 和 67.30 秒。每种配置另将 `Graphics.ShadowFeature`、`Graphics.GPUDriven` 和五种 `Graphics.Lighting.*` 分别连续运行 3 次。开发配置开启同步验证，专项日志未出现验证层错误。GPU Driven 故障注入会产生预期的录制失败诊断。
- [独立光照测试](../Tests/Integration/LightingPolicyTests.cpp) 分五个可执行文件编译。校验 Windows 两种配置的链接清单与二进制中的采样源码。未选虚拟采样的程序不链接虚拟采样库，未选级联采样的程序不链接级联绑定库。五个宿主均不链接实时页或级联深度生成端。固定 GBuffer 的中心像素读回为 80，预建 CSM 和 VSM 遮挡时为 0，自定义 512 字节参数块指定 0.25 可见度后，读回值满足四倍还原亮度的误差要求。测试还覆盖缺失、类型错配、晚写、空源码、源码抛异常、失败后重新挂载与恢复。
- [混合视图测试](../Tests/Integration/GPUDrivenLightingTests.h) 在同图的两个捕获视图上交换两种算法，并核对 HDR 读回、主视图隔离、重复发布和可选光照下的错配拒绝。独立级联测试验证上一张图的输出不可再次绑定，首次读取后不能写入。局部光投影继续校验光源类型、首投影、位置和半径。
- Android ARM64 API 26 的两种配置均交叉编译了受影响的图形库。采用各配置 NDK 编译参数对五种光照测试实例做了 C++ 语法及模板实例化检查。未在 Android 设备运行，未在本次专项验证 Linux、macOS 或 iOS。

### 裁剪与耗时

RTX 5070 离屏 Vulkan，表中数字均为三轮的中位数。挂载计时从设备和 RDG 已初始化后开始，包含光照共用计算着色器和所选解析着色器编译，不含首次实际绘制时创建的图形管线。每种采样布局对应 6 个解析变体，无阴影变体始终保留。挂载仍为同步耗时，不能把它计作稳定每图开销。

| 编入的采样布局 | 解析变体 | Development 挂载 ms | Shipping 挂载 ms | Shipping 无阴影 µs/图 | Shipping 启用采样 µs/图 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 无阴影 | 6 | 524.29 | 458.77 | 72.65 | — |
| 仅 CSM | 12 | 864.93 | 837.46 | 75.74 | 84.38 |
| 仅 VSM | 12 | 1411.98 | 1227.90 | 70.00 | 85.80 |
| 自定义可见度 | 12 | 787.40 | 736.29 | 77.11 | 72.49 |
| CSM 与 VSM | 18 | 1688.34 | 1714.50 | 74.22 | 82.85 |

上表送图测试用固定 16×16 GBuffer，先渲染无阴影视图，再启用对应的预建采样。混合程序在计时批次使用与仅 CSM 程序相同的输入。每次切换预热 72 图，连续计时 128 图，测 `RenderFrame` 的平均返回时间，包含槽复用等待。循环内不读回，不显式等待 GPU，批次结束检查每次提交状态和像素。这个小场景仅测装配和送图路径，不能外推到游戏帧率或实际阴影生成成本。

最初只预热 16 图时，有阴影的四个配置在关闭阴影后都触发了临时资源销毁断言。逐图计数确认，最后一次使用阴影后已额外提交一张无阴影图，随后在预热的第 63 图回收闲置条目，符合 [RDG 的 64 图闲置回收约定](../Plugins/Graphics/RDG/README.md)。现单独记录切换时的回收数量和最后回收序号。所有稳定批次的 RDG 临时纹理、缓冲和堆创建及销毁均为 0。未改动 RDG 回收策略。

同轮 Shipping 真实生成测试中，4 页实时 VSM 的 GPU 分段耗时之和 P50 / P95 为 53.54 / 61.09 µs，4 级 256² CSM 双区间深度图集为 8.00 / 9.02 µs。数字为各轮分位数的中位数，场景和统计范围不同，不作算法间快慢比较。

## 2026-12-28 RenderFeature 需求校验专项

[装配契约](../Plugins/Graphics/RenderFramework/README.md) 已覆盖七种正式 Feature 和两个 PC 样例。框架统一检查编译服务、设备硬件、项目启用策略与数值上限。项目自行选择实时生成、预建采样和质量预算。

### 兼容性与恢复

- Windows x64 Development 和 Shipping 分别通过 125/125 项 CTest，用时 55.48 和 45.72 秒。每种配置另跑 10 个相关测试各 3 轮，覆盖 RenderFramework、裁剪、两种设备故障、Canvas、Forward、Shadow、GPU Driven、独立 UI 和 UI 集成。故障注入产生预期的设备和录制失败日志。Development 的阴影与 GPU Driven 测试启用同步验证，专项日志未出现验证层报错。
- [框架测试](../Tests/Integration/RenderFrameworkTests.cpp) 从各项上限恰好满足开始，逐项降低数值或移除能力，验证硬件缺失与项目禁用的诊断、硬需求不可降低、预检失败零挂载、回滚、重试与运行中插入失败。[裁剪测试](../Tests/Integration/RenderFrameworkPrunedTests.cpp) 使用删除构造函数的类型验证编译裁剪，另测外部指针、同名实例隔离、延迟挂载失败与重新启用。
- [阴影](../Tests/Integration/ShadowFeatureTests.cpp) 和 [GPU Driven](../Tests/Integration/GPUDrivenTests.cpp) 在同一台 PC 验证移动档位默认允许 CSM 和预建 VSM，同时拒绝实时 VSM。另测反向深度、纹理投影与无纹理路径、裁剪距离、工作组、绘制上限、固定纹理最高索引和最大边长。[输出与 UI](../Tests/Integration/UIRenderOnlyTests.cpp) 验证直接呈现必须具备真实窗口表面与生效能力，分别核对 UI、色调映射、Bloom 与输出的推送常量边界。合成能力测试只验证契约。
- Android ARM64 的 Development 与 Shipping 均交叉编译通过 CSM、VSM、实时虚拟页、GPU Driven、投影几何、后处理、输出、UI 及相关依赖。原有 `Programs.cpp` 的 `UiGroup` 缺省初始化警告仍在。未运行 Android 真机，本轮未在 Linux、macOS 或 iOS 上验收。

### 冷启动与连续送图

在 RTX 5070 上，额外将 `Integration.RenderFrameworkPruned` 独立重复 10 轮。每轮在已初始化的宿主中按逆序动态插入 2,048 个探针，每个探针在注册时只查询一次需求，显式重新启用时再校验该实例。冷装配包括构造、排序、校验与挂载。各批预热 16 图，计时 128 图，每图保留相同的两个 RDG Pass。下表列出各轮均值的中位数。2,048 项一列合并切换前、恢复后两批。

| 配置 | 2,048 项冷装配总耗时 | 0 个探针 | 2,048 个探针 | 禁用 1 个后 |
| --- | ---: | ---: | ---: | ---: |
| Development | 2.909 ms | 93.11 µs/图 | 85.35 µs/图 | 87.26 µs/图 |
| Shipping | 2.647 ms | 48.74 µs/图 | 45.08 µs/图 | 47.45 µs/图 |

所有绘制批次的探针需求查询增量均为 0。每批 2,048 个探针对应 262,144 次实际录制回调。送图时间包含框架调用、RDG 执行和槽复用等待，受队列与系统负载影响，不能将两列之差解释为校验本身的开销。可选算法的视图尺寸、资源范围和调度组数仍按实际数据检查。

Shipping 的三轮真实绘制测试中，4,096 份材质、8,192 个实例的 GPU Driven 负载预热 72 图后连续提交 64 图，每轮平均 CPU 提交时间的中位数为 564.90 µs。三个批次均无 RHI 缓冲、纹理和堆的新建与销毁。4 页实时 VSM 的 GPU 分段计时之和 P50 / P95 为 53.95 / 61.47 µs，4 级 256² CSM 双绘制区间的深度图集为 7.87 / 8.64 µs。两组均取各轮分位数的中位数，负载不同，不能直接比较算法快慢。

## 2026-12-28 独立阴影 Feature 专项验收

[ShadowRenderFeature](../Plugins/Graphics/Features/ShadowRenderFeature/README.md) 按 Traits 选择 CSM 或 VSM。GPU Driven 的几何阶段不管理投影几何、页缓存或级联图集，延迟光照按视图消费统一的可见度。

### 构建和故障覆盖

- Windows x64 Development（动态）和 Shipping（静态）各通过 125/125 项 CTest，耗时 56.27 和 46.28 秒。另各执行 `ctest --preset windows-<配置> -R "^Graphics[.](ShadowFeature|GPUDriven)$" --repeat until-fail:3 -V`，两项均连续三轮通过。Development 开启 Vulkan 验证及同步验证，阴影测试未报告验证错误或警告。录制失败注入的 RDG 诊断符合预期。
- [独立 CSM](../Tests/Integration/ShadowFeatureTests.cpp) 采用无窗口移动档位，关闭 Bindless、多绘制间接和异步计算。Shipping 链接清单不含 Material、GPU Driven、Gameplay 和虚拟阴影实现。测试逐像素核对深度、遮罩和强度，覆盖预制图集、实时绘制、空场景、双槽交错、跨图误用、延后发布视图、19 组非法输入后恢复和单级策略越界。实时 D32 图集在 1、2、3 至 4 级分别占 1、2、4 个方形块。
- [混合视图](../Tests/Integration/GPUDrivenLightingTests.h) 交换 VSM 和 CSM 后读回两张捕获的 HDR 像素，验证主视图隔离、缺失必需输入、重复发布、局部光投影和滤波。[实时 VSM](../Tests/Integration/GPUDrivenLiveShadowTests.h) 拒绝同图共写一个页缓存，核对不同视图共用投影几何只导入、通知一次，交换观察顺序也一致。4 页冷绘后 4 页命中，局部编辑重画 1 页，单页池缺失 3 页，预算溢出时不发布残缺页。
- Android ARM64 API 26，NDK 27.2，Development、Shipping 交叉编译通过 `MahoCascadedShadowBackend`、`MahoVirtualShadowBackend`、`MahoVirtualShadowMap`、`MahoGPUDrivenShadowCasters`、`MahoGPUDrivenRenderFeature` 及其依赖。修正 [NanoMesh](../Plugins/Asset/NanoMesh/Public/NanoMesh/NanoMeshHierarchy.h) 中 `std::min` 对 LP64 的类型推导错误，验证空负载、向上取整和极值饱和。该缺陷修复不改变接口或冻结状态。未运行移动设备，也未在本轮验证 Linux 和 Apple 平台。

### 阴影性能

Windows Shipping，RTX 5070，离屏 Vulkan。表中每格为三轮各自 P50 和 P95 的中位数，单位微秒。每组预热后连续送入 128 张图，接收端 640×360，每个级联块 256²。CPU 计时包含 `RenderFrame` 和槽复用，GPU 计时只统计当前批次已返回的完整时间戳。采样测试额外核对多个位置和深度，不能直接推算游戏帧率。

| CSM 输入 | CPU P50 / P95 | GPU 深度图集 P50 / P95 | GPU 接收端 P50 / P95 |
| --- | ---: | ---: | ---: |
| 1 级，不透明与遮罩 | 74.70 / 171.00 | 7.58 / 8.38 | 8.96 / 9.38 |
| 4 级，不透明与遮罩 | 81.00 / 174.50 | 7.94 / 8.67 | 19.04 / 19.55 |
| 4 级，512 个面预分两组 | 75.40 / 142.50 | 6.21 / 6.75 | 19.04 / 19.42 |
| 4 级，相同面交错提交 | 77.50 / 143.80 | 6.18 / 6.62 | 19.04 / 19.46 |
| 4 级，512 个独立阈值 | 118.10 / 218.50 | 24.51 / 25.15 | 19.04 / 25.12 |

交错提交对照使用完全相同的几何、纹理和阈值。按索引顺序合并相邻且状态相同的三角形区间后，图集 GPU P50 从 24.58 降到 6.18 微秒，CPU P50 从 120.00 降到 77.50 微秒。512 个独立阈值仍需每级 512 次绘制，Development 验证层下该压力组 CPU P95 为 6051.40 微秒。上述热测的 RDG 物理纹理、缓冲、堆均零创建零销毁，无阻塞上传和计时内读回。

实时 VSM 的 4 页测试使用 `Revision=0` 强制重画，预热 72 图后连送 96 图。VSM 各 Pass 的 GPU 耗时之和 P50 / P95 为 52.61 / 60.22 微秒，其中页光栅为 5.79 / 6.27 微秒。求和包含可重叠的区间。此处测量合成负载，未重新测量浮空岛或移动真机。

## 2026-12-27 GPU 本地几何、NanoMesh 层次选择与阴影 LOD 验收及重新冻结

**[GPU Driven](../Plugins/Graphics/Features/GeometryRenderFeature/README.md)、[NanoMesh](../Plugins/Asset/NanoMesh/README.md) 和 [VirtualShadowMap](../Plugins/Graphics/VirtualShadowMap/README.md) 已重新冻结。** 冻结覆盖几何驻留与提交确认、层次构建和选级、实时方向光阴影 LOD 的公共契约、默认实现、依赖和构建接线。后续改动遵守[冻结约束](../AGENTS.md#graphics-与-gameplay-冻结范围)。RHI、RDG、Material、StreamingCore、Gameplay、Engine 保持原冻结状态。

### 可靠性检查

Windows x64 的 Development（动态）和 Shipping（静态）分别通过 124/124 项 CTest，用时 66.04 和 49.17 秒。两种配置各追加 3 次 `Graphics.GPUDriven`，全部通过。其余平台本轮未执行。

- [驻留与录制故障注入](../Tests/Integration/GPUDrivenTests.cpp) 覆盖声明中止、槽位接纳失败、录制异常、跨槽重传和接纳后零重复复制。[量化缓冲测试](../Tests/Integration/GPUDrivenQuantizedTests.h) 检查整包、变化区间和复用。设备缓冲由几何版本持有，提交接纳后可供后图使用。每个使用槽仍独立保活暂存缓冲，直到同一所有者在对应槽再次就绪或排空销毁。
- [构建和切面测试](../Tests/Integration/NanoMeshCutTests.h) 对照 CPU 树遍历、线性遍历和直接选择。检查组误差交接、变换、开边、UV、投影面积、坏树和非有限输入。[主视图测试](../Tests/Integration/GPUDrivenVirtualGeometryTests.h) 用真实烘焙、编解码和流送的 NMC3 曲面核对 GPU 切面、粗细层工作量、双实例和冷页反馈。拒绝同一替换组两侧阈值差一个浮点步长、缺侧或错接其他实例的发布，保留原有包。
- [阴影测试](../Tests/Integration/GPUDrivenLiveShadowTests.h) 覆盖手工 LOD 缺层、交叠和投影尺度不一致，NanoMesh 组不完整、精确边界、非均匀缩放、遮罩、错误预算切换、缓存和上传重试。真实接收面决定页需求，投影几何独立按各级世界纹素选择。同级跨页共用阈值。

### 离屏场景对照

Windows x64，RTX 5070，Vulkan，离屏 1800 × 1200，13 个机位，双槽，太阳全角 0.5357°，4 射线 × 4 步 SMRT，默认 1024 个物理页。外部测试宿主、资产与图像不入库。所有组的主视图沿用原几何以隔离阴影变化。主视图的层次剪枝由独立 GPU 测试验证，以下场景数据只包含主视图驻留和投影端的层次选择。

原场景 951 个资产、1009 个区段、19,750,468 个三角形。926 个投影区段按材质离线烘焙，最细层 19,577,994 个三角形与原投影的数量、绕序和遮罩 UV 一致。合计 552,208 个簇、36,229,025 个各级三角形。只为独立遮罩面片允许开边简化。重复烘焙全部 926 份逐文件一致。离线投影包保留位置、必要 UV、索引与层次簇，完整常驻，未用于主视图冷页流送。

Shipping 三轮交替运行 `d45ba7e`、仅启用设备驻留、设备驻留加半纹素阴影几何误差。每个机位切入后单测首图，再预热 12 帧，每段统计 32 帧，先取三轮段均值中位数，近景再取 8 个机位中位数。单位 ms。整帧为包含段末排空的墙钟时间。GPU 时间戳用于单独观察各 Pass，光栅已包含在图集耗时中。每组常规段 2784 帧，有效时间戳分别为 2653、2640、2636 张图，缺失不补零。计时路径未发生显式读回、阻塞上传或验证错误。

| 测项 | 基线 | 仅设备驻留 | 驻留与阴影 LOD |
|---|---:|---:|---:|
| 全岛切镜首图整帧 | 37.973 | 9.097 | 7.456 |
| 同图 GPU 可见性、遮罩及解析 | 13.376 | 2.426 | 2.416 |
| 同图 GPU 阴影图集 | 21.026 | 3.985 | 2.823 |
| 其中 GPU 页光栅 | 20.529 | 3.796 | 2.605 |
| 全岛静止整帧 | 14.247 | 4.229 | 4.123 |
| 近景静止整帧 | 11.999 | 3.714 | 3.758 |
| 近景平移整帧 | 12.025 | 3.747 | 3.751 |
| 近景局部失效整帧 | 12.092 | 3.829 | 3.883 |

- 全岛切入的 71 页保持不变。间接命令从 299,659 降至 213,718，按页累计三角形从 23,889,762 降至 11,844,384。页光栅三轮为 2.605、2.445、2.792 ms。近景保留了更多细节，增加的簇分类在部分近景略高于仅驻留组。脏层仍扫描全部投影簇，静态几何按实例展开，完整层次会增加内存。
- 13 个机位的主深度与基线一致。强制最细层时全部首图颜色一致。默认半纹素相对基线的日照可见度平均绝对误差按有效日照像素加权，8 个近景为 0.00250 个百分点，全部机位为 0.04362 个百分点，全岛为 0.6598 个百分点。放宽到 1 纹素为 0.04229、0.18134 和 1.415 个百分点，保留半纹素默认值。此误差只比较同一光照算法下的几何变化。
- 384 步往返移动命中 139,169 / 139,440 页，回到原位与强制重画的颜色、深度一致。96 组跨层缓存与重画主深度一致，树冠和全岛各有一个 RGB 像素不同，树冠差异未定位。224 张两档压力图均无池不足或不完整页。可比的压力图中全岛仍有少量等深颜色差异。Development 和 Shipping 的 63 张对照图颜色、深度、页计数一致。补充输入校验后复跑，63 张图与计时版本的颜色、亮度、深度、计数均一致。
- 上表的全岛切入发生在几何已驻留之后。宿主在首图前准备投影数据，三组中位数依次为 1.84、2.07、3.07 秒，最后一组包含读取 926 份本地文件、记录区段和构建常驻投影包。几何及投影上传 Pass 只在每轮首图的有效时间戳中出现。新版带 LOD 的冷启动首张叶丛图整帧中位数为 476.715 ms，GPU 几何复制合计 38.839 ms。第 4 图宿主仍有 109.061～125.082 ms 峰值，中位数 117.142 ms，与大块暂存缓冲的槽位回收时间相邻。该阶段应计入加载和预热。此次没有分离出驱动释放的独占时间，也未验证整岛热替换时的延迟。

## 2026-12-27 实时 VSM 分辨率、软阴影与缓存验收及重新冻结

**[VirtualShadowMap](../Plugins/Graphics/VirtualShadowMap/README.md) 和 [GPU Driven 几何](../Plugins/Graphics/Features/GeometryRenderFeature/README.md) 已重新冻结。** 本轮冻结覆盖分辨率管理、SMRT 采样、页缓存、按页裁剪及对应的公共接口、默认实现、依赖和构建接线。RHI 的 `MaxVertexClipDistances` 能力查询和设备启用已通过验收并恢复冻结。整个 `Plugins/Graphics` 继续遵守[冻结约束](../AGENTS.md#graphics-与-gameplay-冻结范围)。

采样目标 `Maho::VirtualShadowSampling` 可单独链接，GPU Driven 提供视图、投影几何和光照信息，光照阶段使用 VSM 返回的可见比例。设备未启用四个裁剪距离时实时图集创建给出错误。未更改 RDG 的提交、等待或队列策略。

### 自动化验收

Windows x64 Vulkan 的 Development 和 Shipping 全量测试均通过 124/124。两套配置的 `Graphics.GPUDriven` 另各连续运行 3 次，全部通过。覆盖以下场景。

- [实时图集](../Tests/Integration/GPUDrivenLiveShadowTests.h) 覆盖设备能力不足、退化矩阵拒绝、齐次缩放、旋转透视、两倍变焦、正交、满池瞬时降档、静止 24 图不反复切档、有余量后每十图恢复一级、无降档预算的缺页、闲置页复用和过期、视野外编辑、接收深度扩张、拒绝与弃图、间接命令耗尽。72 图预热后连续提交 32 图，实测无 RHI 缓冲、纹理和堆新建或销毁。
- [采样](../Tests/Integration/GPUDrivenLightingTests.h) 使用解析直边遮挡与独立无遮挡对照，跨物理页和不同 UV、深度区间验证可见度。按行累加较小一侧的可见或遮挡比例，在测试太阳全角 10°、16 射线 × 16 步时，接触附近、间距 0.5 和 1.5 米的等效半影覆盖依次为 0、1.132、3.554 像素。光源全角缩至三分之一后远端为 1.132 像素。另查零射线、零角、压力指向粗级且细级仍有映射的路径。
- [独立图集](../Tests/Integration/GPUDrivenVirtualShadowTests.h) 回归显式接收点、局部灯、失效、跨图反馈和用户提供的页表。

### OpenWorld 离屏场景

沿用上一轮本地资产、13 个机位和曝光。RTX 5070，1800 × 1200，双槽。对照组为 `202bf8d`、新版硬阴影、新版 4 射线 × 4 步软阴影。太阳全角 0.5357°。质量参照为同版 16 射线 × 8 步，提高采样数只能评估相对误差，无法检验单层深度丢失的遮挡信息。

- 叶丛实际请求从 4 页增至 305 页，全岛从 326 页降至 71 页。固定机位重复请求合计 3,817 页全部命中。8 个近景 384 张往返运动图命中 139,169 / 139,440 页，回到原位和强制重画结果一致。224 张切镜压力图无池不足和不完整页。高质量花坡当图请求 1,478 页，1,024 页池降一级至 464 页。256 页池的常规花坡从 548 页降至 190 页。
- 8 个近景按有效日照像素数加权，三个对照组相对高采样参照的太阳可见度平均绝对差分别为 10.644、2.493、1.698 个百分点。全岛远景新版硬影 0.780、软影 0.822 个百分点。主深度不变，透明合成全岛仍有已知等深重叠造成的单像素差异。保持光向范围一致时，叶丛、花坡、树冠、全岛开启接收面深度及投影包围盒分离轴剔除前后，HDR 亮度、颜色和主深度一致。
- Shipping 三轮交替进程，每机位预热 12 帧，每段 32 帧。表中先取各机位三次段均值的中位数，再取 8 个近景机位中位数，单位 ms。整帧为离屏段墙钟均值，含批末排空。GPU 单独统计图集各 Pass 总和及包含阴影采样的整个延迟光照 Pass。每组 2,784 个计时样本，有效 GPU 时间戳分别为 2,642、2,644、2,639 个，缺失不补零。计时路径无显式读回、阻塞上传或验证错误。

| 近景 | 旧硬影整帧 | 新硬影整帧 | 新软影整帧 | 新软影图集 GPU | 新软影延迟光照 GPU |
|---|---:|---:|---:|---:|---:|
| 静止 | 10.098 | 10.052 | 10.466 | 0.217 | 0.384 |
| 平移 | 10.118 | 10.203 | 10.629 | 0.401 | 0.389 |
| 局部失效 | 10.427 | 10.546 | 10.795 | 0.621 | 0.387 |

计时后补充了投影输入检查并调整了齐次除法。最终 Shipping 软影复跑 13 个机位共 63 张图，与计时版本的深度和页计数完全一致。12 个机位逐像素一致。全岛机位已知等深重叠的两个坐标在三帧中合计有 4 个 RGB 像素和 1 个直射亮度像素不同。

切镜首图仍有开销。新版软影叶丛、树冠、花坡和全岛的首图页光栅 GPU 中位数约 0.595、3.822、7.365、17.487 ms。全岛切入整帧 31.59 ms，首次启动第一图含管线初始化约 593 ms。局部失效测试使用静态几何和移动的编辑范围，未测真实逐顶点风摆、移动太阳或移动设备。资产、离线工具和交互式报告留在本地。

## 2026-12-27 多管线共享 HDR、后处理与输出验收及重新冻结

**整个 `Plugins/Graphics` 已恢复冻结。** 本次冻结包含实时方向光 VSM、GPU Driven 拆分、视图资源、共享后处理、UI 合成与输出，以及相应的公共接口、默认实现、依赖和构建接线。冻结期间仅允许验收、测试、缺陷修复和文档维护。新增能力、扩展接口、改变既有行为或依赖边界须先明确解冻。详见[项目准则](../AGENTS.md#多管线的图内资源和输出)。

[RenderResources.h](../Plugins/Graphics/RenderFramework/Public/RenderFramework/RenderResources.h) 定义本图主视图与捕获视图的资源语义。图形集成测试 和 [GPU Driven](../Plugins/Graphics/Features/GeometryRenderFeature/README.md) 共同使用 [后处理](../Plugins/Graphics/Features/PostProcessRenderFeature/README.md)、可选的 [UI](UI.md) 与 [输出](../Plugins/Graphics/Features/OutputRenderFeature/README.md)。实时 VSM 由独立阴影步骤接入。Engine、Gameplay、RHI 和 RDG 的实现与协议均未修改。

### 仓库回归

Windows x64、Vulkan，Development 动态链接、Shipping 静态链接全量各 **124/124** 通过。两套配置另各连续运行三轮 `Graphics.GPUDriven`、`Integration.PCCanvas`、`Integration.PCForward`、`Integration.UIRenderOnly` 和 `Integration.UIRenderFeature`，均通过。

- 真实读回覆盖超过 1 的场景亮度、预乘、显示线性画布直通、奇数尺寸 Bloom、纯 UI、线性混合后一次 sRGB 编码。检查主图和采集图隔离、仅深度跳过、错误格式、资源别名、重复输出及失败后的下一图恢复。7 × 3 的四种方向有编译期坐标检查，旋转屏幕与窗口呈现未做此次实机验收。
- [双层透明测试](../Tests/Integration/GPUDrivenSurfaceTests.h) 对换前后深度，检查两种绘制路径下的混合结果和等深次序。8 位线性读回在两路径均为 (64,127,0) 与 (127,64,0)。[共享检查](../Tests/Integration/PCColorChecks.h) 同时核对三步中间纹理、存活 Pass 次序和图标识。
- Shipping 各轮 1,024 实例、预热 8 图、采样 48 图。取三轮 GPU 绘制、映射、输出合计时间 P50 的中位数，Canvas 更新全部实例为 39.84 µs，Forward 不改材质为 68.06 µs，更新 1,024 份材质参数与纹理为 67.81 µs。此处没有启用 Bloom。图规模和材质不同，不据此比较两条管线的效率。
- 两套配置另各连续三轮通过 `Integration.PCCanvas.Stress` 和 `Integration.PCForward.Stress`。同样取各轮 GPU 三步合计 P50 的中位数，Shipping 更新全部 4,096 个实例时 Canvas 为 47.04 µs，Forward 更新全部材质参数与纹理为 96.58 µs。Forward 的 16 个着色程序组合为 104.29 µs。

### 大型三维场景离屏验证

在独立测试宿主中装配完整链路，使用 951 个网格、126 份材质和 96 张纹理。项目资产及机器相关报告均留在仓库外。RTX 5070，1,800 × 1,200，双槽，含半透明、HZB、硬件可见性和实时方向光 VSM。手动曝光 −0.5 EV、ACES 拟合、半分辨率 Bloom 强度 0.08、阈值 1。离屏输出为线性 RGBA8，展示时转换到 sRGB。全景三个通道均为 255 的比例从旧版 4.505% 降至 0%。另做独立项目效果对照，按主深度填入天空渐变，去除测试材质中重复的自发光项。该组不计入性能和主路径的图像对比。

- 两套配置各输出 89 张诊断图。其中 85 对 RGBA 逐像素一致，另外 4 对只在全景的两个等深点有差异。13 个机位首图及 8 个移动机位深度逐位相同。重复请求的 1,497 页全部命中，无缺页和不完整页。8 个近景的局部失效与原图相同，移动后与新版本号全量重画相同。
- 开启透明，分别固定 48 帧。两个局部机位的颜色、Alpha 和深度无变化。全景相对首图最多变化 2 个 RGB 像素，Alpha 和深度相同。禁用半透明，分别开关 VSM 与 HZB，每组 48 帧。两个像素各自的深度位模式不变，实际可见三角形在不同物体之间变化，材质行相同，基色在光照前已有差异。非透明指令按 GPU 原子压实次序执行，等深先到者胜出。本轮未改变不透明几何的等深裁决规则。透明排序按段中心，不能保证相交三角形的逐像素顺序。

Shipping 三进程，逐机位预热 12 帧，每段 64 帧，13 个机位静止，前 8 个近景另测移动和局部失效。整帧用段内墙钟均值，包含主机提交与批末排空。GPU 使用按图匹配的各 Pass 时长之和，先算每段均值，再分别取轮次及近景机位中位数。有效 GPU 时间戳覆盖 5,440/5,568 帧，缺失帧未按零计入。计时段无显式读回、阻塞上传和验证错误。静止段无新建缓冲、纹理和堆，仍有旧资源退休，移动和局部失效阶段各创建 48 个缓冲。

| 近景负载 | 整帧 ms | VSM GPU ms | 后处理 GPU ms | 输出 GPU ms |
| --- | ---: | ---: | ---: | ---: |
| 静止 | 10.262 | 0.127 | 0.074 | 0.012 |
| 每帧平移 2.5 mm | 10.420 | 0.131 | 0.072 | 0.012 |
| 每帧局部失效 | 10.987 | 0.476 | 0.074 | 0.012 |

首个机位的首次提交及排空中位 403.98 ms，另有投影数据准备 1.70 秒。全景切入时 38.14 ms，稳定后 13.59 ms。另以旧版与新版交替复跑两组，每组近景静止整帧中位数由 10.230 到 10.539 ms、10.066 到 10.272 ms。差值含排序、HDR 中间图、后处理和输出，也受系统负载与 GPU 频率影响，不能单独归因于后处理。

## 2026-12-27 实时方向光页验收

此前为实时方向光页局部开放的 [VirtualShadowMap](../Plugins/Graphics/VirtualShadowMap/README.md) 和 [GPU Driven 几何](../Plugins/Graphics/Features/GeometryRenderFeature/README.md) 已随本轮共享输出验收恢复冻结。Windows x64 Development 和 Shipping 全量各 124/124，通过后分别再连续运行三轮 `Graphics.GPUDriven`。日常回归用 [GPUDrivenLiveShadowTests](../Tests/Integration/GPUDrivenLiveShadowTests.h) 复现，无需外部场景。

- 以主深度决定页需求。验证四页首次分配、再次全命中、整页平移复用、单页编辑和移除、遮罩纹理与 UV 改变、空集清除旧深度、仅投影层可见的物体、页池与命令容量不足。注入放弃声明和拒绝提交，检查后继图恢复。连续提交测试预热 72 图后采集 32 图，检查资源及读回计数，最后检查输出。
- 独立三维场景使用 RTX 5070、Vulkan 离屏 1800 × 1200、双槽、4 级方向光和 32 × 32 物理页。13 个机位的重复需求合计 1,497 页全部命中，池不足和不完整页均为零。8 个近景局部失效后与原图比较，平移 3 cm 后再与同位置全量重画比较，主深度与 RGB 均一致。独立 CPU 抽查 180 个稳定样点的明暗关系并另查 4 个遮罩孔洞，全部符合预期。资产和测量工具仅在本机。
- 3 个 Shipping 进程各预热每机位 12 帧，每段 64 帧。共计时 5,568 帧，5,440 帧有对应 GPU 时间戳。下表取各轮整段墙钟均值、对应图的 VSM 各 Pass 耗时和的均值，再分别取轮次和近景机位中位数。墙钟包含提交与批末排空。计时段未发生显式读回、阻塞上传或验证错误。静止段没有新建缓冲、纹理和堆，存在旧资源退休。

| 近景负载 | 整帧 ms | VSM GPU 合计 ms |
| --- | ---: | ---: |
| 静止 | 9.416 | 0.133 |
| 每帧移动 2.5 mm | 9.443 | 0.137 |
| 每帧局部重画 1 至 2 页 | 9.732 | 0.466 |

投影数据按刚体实例展开，构建中位 1.76 秒。第一张图含场景初始化，中位 475.49 ms。全景切入重画 326 页，首图中位 32.85 ms，稳定后 12.30 ms。极大跨页三角形的光栅开销仍需按项目测量。全景两处相邻像素的 RGB 可在同机位重复绘制时变化，在关闭 VSM 和 HZB 的 48 帧对照中仍能复现，深度未变。根因尚未确定。以上计时限于该机器和场景，不设置跨设备阈值。

## 2026-12-27 GPU Driven 量化与冻结

本次将 [Material 量化工厂](ShaderParameters.md#量化顶点与深度)、[GPU Driven](../Plugins/Graphics/Features/GeometryRenderFeature/README.md)、[VirtualShadowMap](../Plugins/Graphics/VirtualShadowMap/README.md)、[SurfaceCache](../Plugins/Graphics/SurfaceCache/README.md) 及其构建接线纳入冻结。资产层本轮新增的 [NanoMesh](../Plugins/Asset/NanoMesh/README.md) 和 [StreamingCore](../Plugins/Asset/StreamingCore/README.md) 同步冻结。SpatialAccel 只读导出、64 位存储参数和立方体采样已在前一轮验收。Engine、其余 Gameplay 和 Graphics 的冻结范围保持不变。

### 量化与纯深度回归

Windows x64，Vulkan 离屏，GeForce RTX 5070，两个在途槽。Development 动态链接与 Shipping 静态链接全量各 124/124 通过。两套配置各追加五轮 GPU Driven 和 CPU 后端测试。每轮 Development 包含一次预期的录制失败注入，要求槽可恢复且验证层无错误或警告。

- [编解码](../Tests/Integration/GPUDrivenQuantizedCodecTests.h)遍历 63,488 个有限半精度编码、相邻值中点及 65,536 个位置码。法线分量最大绝对误差 0.000056。覆盖零跨度、零法线、负 UV、溢出、非有限输入及失败输出不变。
- [顶点工厂](../Tests/Integration/VertexFactoryTests.h)在优化前检查取数代码，编译量化刚体和样条的表面、位置、位置加 UV 变体，验证可见项拉取的顶点和计算阶段。蒙皮深度不声明上一套骨骼，地形深度只取中心高度。[真实 GPU 读回](../Tests/Integration/GPUDrivenQuantizedTests.h)逐像素比较主视图与纯深度 D32，覆盖刚体、蒙皮、样条、地形和组合。两个局部跨度相差 1,048,576 倍的网格另有独立解析参考，核对 16,384 像素、切线手性、负 UV 和 512 个遮罩覆盖像素。可见性硬件和 64 位软件光栅均运行。
- 10 个刚体顶点的基础流实测 160 字节，带切线 320 字节，另有 16 字节表头和两个共 48 字节的域。纯位置读取每顶点 8 字节的位置流，另需解码表、索引和对象数据。两个槽轮换使用相同的 1,048,640 字节容量，分别存 32,768 个含切线顶点和 65,536 个无切线顶点。切换布局不新建常驻缓冲，单顶点 UV 编辑重编码 4096 个顶点，只写入 4096 字节。内容相同的新快照重编码与上传均为零。域表变化会重新编码整个普通前缀。
- [虚拟几何](../Tests/Integration/GPUDrivenVirtualGeometryTests.h)验证单文件跨页精度一致、旧 NMC3 解码、65,536 域上限和超限拒绝、无替换组的根页、旧快照与同址换页。下表对比相同数据集的基础顶点及索引，不含可选切线、解码表和剔除元数据。旧文件已产生的裂缝须从源网格重新烘焙，独立文件之间不保证焊接。

| 场景 | 原 48 字节布局 | 量化基础布局 |
| --- | ---: | ---: |
| 完整几何 | 52,272 B | 23,568 B |
| 单页重装 | 1,872 B | 816 B |
| 四次驱逐与重装 | 7,488 B | 3,264 B |
| 仅驱逐时的顶点和索引写入 | 0 B | 0 B |

### 五轮重复测量

采用下方首轮验收相同的压力图、预热与采样范围。下表为每次运行对应指标的中位数，单位为毫秒。CPU 提交含可能的槽等待，GPU 时间只对应不透明绘制单 Pass。测试读回在测量区间外执行。

| 指标 | Development | Shipping |
| --- | ---: | ---: |
| 常驻 8192 实例，CPU 持续提交均值 | 0.564 | 0.218 |
| 常驻 8192 实例，GPU 不透明绘制单 Pass 均值 | 0.089 | 0.089 |
| 每图更换整包，CPU 复制编辑均值 | 0.435 | 0.428 |
| 每图更换整包，CPU 持续提交均值 | 0.779 | 0.465 |
| 4096 个可见材质实例，CPU 持续提交均值 | 1.068 | 0.585 |
| 组合图，CPU 提交确认 P50 / P95 | 3.324 / 3.634 | 1.146 / 1.345 |
| BVH 单叶更新 / 密集更新 / 只改材质 | 0.387 / 0.756 / 0.077 | 0.391 / 0.745 / 0.057 |
| 65,536 个顶点 CPU 编解码往返，含断言 | 2.007 | 2.016 |

与首轮对照，Shipping 常驻场景 GPU 不透明 Pass 中位数维持 0.089 ms。4096 材质场景 CPU 持续提交均值的中位数从 0.526 ms 增至 0.585 ms。另一个硬件光栅材质分桶场景的 GPU 解析 Pass 从 60.34 μs 增至 66.20 μs。均为同机分批测量，未隔离 GPU 频率和其他负载变化，不能单独归因于解码。

以上几何数据下降不直接等同于 GPU 耗时下降。实测区间内常驻与整包更换均未新增 RHI 缓冲、纹理和别名堆的创建或销毁，也未新增阻塞上传或读回。测试使用合成场景和单台 PC，未据此推断开放世界实景、移动端或 4K 全管线性能。未纳入 VoxelSDF。可编程风摆与专用 R8 蒙版仍限可见性路径。纯深度的裁剪依据材质 alpha。

### 冻结清单

按 [Gameplay 验收清单算法](GameplayAcceptance.md#冻结清单) 对下列目录分别计算。清单不包括目录之外的构建接线和测试。

| 目录 | 文件数 | SHA-256 |
| --- | ---: | --- |
| Plugins/Graphics | 131 | `3df099635b44ea255bd75362c44740b57c3758e2855f06f91c0fd37edd3b6833` |
| Plugins/Asset/NanoMesh | 11 | `54f95ac4726e9282873db7a97d5d66efad190bfd7534c136fdc92bf5cfd1c9f4` |
| Plugins/Asset/StreamingCore | 8 | `55c38ff22aabd7ad709f4894b897870b24c2aa78c107ceb193fd1b831cd205a9` |

## 2026-12-27 GPU Driven 首轮验收记录

本轮新增 [GPU Driven 几何](../Plugins/Graphics/Features/GeometryRenderFeature/README.md)、[VirtualShadowMap](../Plugins/Graphics/VirtualShadowMap/README.md)、[SurfaceCache](../Plugins/Graphics/SurfaceCache/README.md) 和资产层的 [NanoMesh](../Plugins/Asset/NanoMesh/README.md)、[StreamingCore](../Plugins/Asset/StreamingCore/README.md)。参考 [Maho2 73e19235](https://github.com/InputWindy/Maho2/tree/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/GPUDriven)，用现有 Maho 的图、任务、服务借用和材质变体组织。首轮仅开放三个新增 Graphics 目录及构建接线，后续量化与冻结记录另列。

**已恢复冻结的内容**包括 [SpatialAccel 只读导出](GameplayAcceptance.md)、RHI 资源参数描述、RDG 对应字段与校验、ShaderCompiler 的参数生成与校验。本次新增 [64 位存储缓冲和立方体采样](ShaderParameters.md)。不改变 RHI 的设备调度、RDG 的生命周期或 Material 的公共顶点格式。

### 测试范围

Windows x64，NVIDIA GeForce RTX 5070，Vulkan 离屏，两个在途槽。Development 动态链接和 Shipping 静态链接各通过 124/124 项。抽出虚拟阴影的独立接口目标后，两种配置分别连续运行 `Graphics.GPUDrivenBackend` 和 `Graphics.GPUDriven` 五次。命令见[模块验证](../Plugins/Graphics/Features/GeometryRenderFeature/README.md#验证)。

- [着色参数](../Tests/Integration/ShaderParametersTests.cpp)检查 64 个线程对同一 64 位深度与 ID 记录的原子竞争、缓冲长度错误、立方体六面取样、误传 2D 纹理与首发 4096 行后仅散射两行。[页管理](../Tests/Integration/StreamingPageTests.h)执行 4096 轮对照及 65536 次访问。
- [场景上传](../Tests/Integration/GPUDrivenAdmissionTests.cpp)验证共享槽拒写、独占槽移交、新旧缓冲混用、批次中途失败后清空并重试。[整图测试](../Tests/Integration/GPUDrivenTests.cpp)验证八类代理、变形、材质覆盖、LOD、可见计数、图取消、空场景和卸载释放。
- [NanoMesh](../Tests/Integration/GPUDrivenVirtualGeometryTests.h)覆盖 VFS 文件区间、冷页未读、截断、取消、过期反馈、重复绑定、预算收紧、重定位、同址替换不同几何及新旧快照交错复绘。完整几何 52,272 字节，驱逐无顶点或索引写入，单页重装 1,872 字节，四轮累计 7,488 字节。计数仅含几何，驻留变化仍需更新候选、层次和簇记录。正交和透视的指定遮挡用例均由 66 条绘制指令降至 2 条，移除遮挡后同图恢复 64 个簇。
- [深度图集](../Tests/Integration/GPUDrivenDepthTests.h)逐像素检查全图反向 Z、四个常规 Z 子视口、级联遮挡、正交单面簇和遮罩材质。拒绝越界、重复清除和同图集正反深度混用。[虚拟阴影](../Tests/Integration/GPUDrivenVirtualShadowTests.h)验证按页更新、投影变化、局部失效、驱逐、交错声明及提交失败。Development 每轮有一次主动触发的 RDG 录制错误，验证层错误与警告均为零。
- [材质模型](../Tests/Integration/GPUDrivenSurfaceTests.h)分别验证直绘和可见性解析，覆盖 ORM 系数、贴图、透明度阈值、混合、4096 个可见材质实例的分桶与最终像素。[光照](../Tests/Integration/GPUDrivenLightingTests.h)验证 1024 灯重叠、MegaLights 采样、九点级联阴影和高度雾。[卡片](../Tests/Integration/GPUDrivenSurfaceCacheTests.h)覆盖天空球谐与立方体、图集复用、屏幕探针和混合反射。指定用例首次纹理上传 73,712 字节，预热后纹理上传与零反弹历史复制均为 0。

### 重复测量

每格取五次独立运行对应指标的中位数，单位为毫秒。使用 128 × 128 合成网格，8192 实例、24576 个候选。每次预热 72 图再采样 64 图，整包替换用例预热 8 图。持续提交的平均值包括驱动线程可能的槽位等待和批末 CPU 提交检查，整包替换单独扣除复制编辑时间。组合用例每图从 `TaskSystem.Advance` 计至提交被接纳。GPU 单 Pass 仅统计实际返回的时间戳。BVH 一行统计 24576 个候选的 CPU 重拟合，每次运行取 32 轮的平均值。

| 指标 | Development | Shipping |
| --- | ---: | ---: |
| 常驻场景，CPU 持续提交均值 | 0.572 | 0.220 |
| 常驻场景，GPU 不透明绘制单 Pass 均值 | 0.090 | 0.089 |
| 每图更换整包，CPU 复制编辑均值 | 0.430 | 0.435 |
| 每图更换整包，CPU 持续提交均值 | 0.758 | 0.467 |
| 4096 个可见材质实例，CPU 持续提交均值 | 1.012 | 0.526 |
| 组合图，CPU 提交确认 P50 / P95 | 3.322 / 3.683 | 1.131 / 1.326 |
| BVH 单叶更新 / 密集更新 / 只改材质 | 0.406 / 0.738 / 0.061 | 0.378 / 0.766 / 0.061 |

稳态断言逐项覆盖常驻场景、逐图替换、硬件和软件瓦片、硬件材质分桶、4096 材质实例、虚拟阴影以及组合场景。各测量区间内 RHI 缓冲、纹理、别名堆均零创建和销毁，阻塞上传与读回调用数没有增长。这些计数不含预热、扩容、换场景或测量后的测试读回。

**验收边界**。组合图含 BVH、双阶段 HZB、虚拟几何、可见性解析和光照。软件光栅与分类缺失的独立 GPU 时间戳未当作零。3840 × 2160 测试只验证单材质 8,294,400 像素和间接分派，本机使用 129600 × 1 组。未实测较小 X 上限设备的二维拆分、浮空岛实景、其他平台或完整开放世界的 4K 帧率。

上游的注册入口和阶段钩子由项目组合的 Feature 与 RDG 声明代替。首轮测试使用 48 字节刚体布局，后续量化基线单独记录。旧 NSM3 文件须重建为 NMC3。颜色视图统一为反向 Z。可编程风摆和独立 R8 蒙版限可见性路径的不透明刚体，深度捕获使用材质 alpha。透明前向桶不保证多层排序。地形当前是单层高度图。卡片查询仍需遍历对象表。VoxelSDF 单列。

## 2026-12-27 重新冻结

本次冻结覆盖 `Plugins/Graphics` 的公共接口、实现、构建接入和依赖。此前的专项开放均已结束。项目仍可选用现有接口组合绘制功能。[Gameplay 同期验收](GameplayAcceptance.md)记录逻辑侧快照和资产交接。

- [Material](../Plugins/Graphics/Material/Public/Material/VertexFactory.h) 是唯一的 VertexFactory 注册入口。工厂按需注册，提供物理顶点布局、类型化输入和取数代码。Pass 模板选择允许的组合，材质编译使用合并的绑定布局和缓存键。RDG 复用现有 Shader 参数访问及录制逻辑。原 RDG 工厂和按类型地址查询的接口已删除。迁移方式见 [Shader 参数](ShaderParameters.md#vertexfactory)。
- [UIRenderFeature](../Plugins/Graphics/Features/UIRenderFeature/Public/UIRenderFeature/UIRenderFeature.h) 只消费只读绘制快照。控件、交互和 ImGui 后端归 Gameplay 的 UIFeature。两侧通过独立绘制类型交接，详见 [UI](UI.md)。
- PC Canvas2D 和 Forward3D 保留各自的顶点格式，通过 `PrepareGeometry` 声明几何输入，绑定 PSO 后调用 `Bind`。资源与声明均属于当前 Pass，图 ID 只能识别跨图误用。应用仍须遵守所属 Pass 的使用约束。

### 验收与界限

Windows x64 启用样例和外部提供方测试，图形后端使用 Vulkan。最终全量 CTest 在 Development 动态链接和 Shipping 静态链接均通过 121/121，包含 RHI 故障注入与寿命压测、RDG 图和队列压测、材质、两套 PC 样例、RenderFramework、UI 及跨层交接。Shipping 另完成 13 项[重复测试](GameplayAcceptance.md#重复测试)，各三轮均通过。

| `Integration.Material` 内的新增覆盖 | 实际检查 |
|---|---|
| [工厂与声明](../Tests/Integration/VertexFactoryTests.h) | 九种顶点入口和三种计算入口的 Shader 编译，字段重名、槽位溢出、错误工厂、缺索引、短缓冲和外图句柄 |
| [光栅回读](../Tests/Integration/VertexFactoryRasterTests.h) | Local、Instanced、Skin、Spline、Sprite 和 Landscape 各覆盖 4×4 目标，逐像素核对材质行、本次及上次位置的 Z 分量和法线 Z 分量 |
| [计算回读](../Tests/Integration/VertexFactoryComputeTests.h) | GPUScene、Meshlet 和 Deformed 在一张图中分三次派发，读取九个角点，核对位置、历史位置、法线、带手性切线、UV 和 Section 材质覆盖。Meshlet 的局部索引跨越两个 32 位字 |

本轮测试验证工厂取数以及图形与逻辑侧的交接。工厂测试使用小规模确定性数据，未验收完整开放世界 GPU Driven 管线、真实大场景资产流送、其他操作系统或其他图形 API。历史性能数据仍按原版本、设备和工况解读。

### 当前清单

`Plugins/Graphics/` 共 72 个版本库文件，其中 Material 29、RDG 10、RenderFramework 5、RHI 18、ShaderCompiler 6、Features 3 和顶层构建文件 1。按[统一清单算法](GameplayAcceptance.md#冻结清单)计算的 SHA-256 为 `6ca5e3ee355ac87c5d9f80c40ed66fed5b8dc779106c3cd40fb32dc1c03b31e1`。

## 2026-12-26 历史冻结记录

以下保留首次冻结时的范围、测试结果与清单。

## 基线和适用范围

冻结范围为 `Plugins/Graphics` 下的六个模块及其构建接入。冻结后允许修复缺陷、测试、验收和维护文档。新增功能、扩展接口或改变已有契约须由开发者明确解冻相应范围。项目侧消费者可独立扩展。Engine、Common、Window 和 Input 沿用此前的冻结基线。

| 模块 | 职责与边界 |
|---|---|
| [RHI](../Plugins/Graphics/RHI/README.md) | 提供设备、资源、物理管线、命令录制、队列与同步原语、呈现和完成进度。窗口由 HAL 和 Window 持有。RHI 不选择项目渲染管线。 |
| [RDG](../Plugins/Graphics/RDG/README.md) | 按图声明资源、Pass 和输出。只在执行时接入 TaskSystem。处理剔除、分配与复用、并行录制、跨图及队列同步和提交。附件声明决定布局，着色器与固定状态不重复填写目标格式或采样数。 |
| [ShaderCompiler](ShaderParameters.md) | 处理着色器编译、参数布局和绑定校验。当前默认实现以 GLSL 为输入，生成 SPIR-V。 |
| [Material](MaterialReliability.md) | 管理材质、继承、静态变体、动态参数表、缓存和管线。默认精确请求，允许使用旧管线或回退着色器时由调用方明确选择。 |
| [RenderFramework](../Plugins/Graphics/RenderFramework/Public/RenderFramework/RenderFramework.h) | 项目以模板策略选择服务和设备要求。框架管理初始化、挂接、参数快照、录制、提交检查和逆序清理。尺寸改变部分失败时禁止继续绘制，须重新通知全部 Feature。 |
| [UIRenderFeature](UI.md) | 只消费 UI 绘制包并声明绘制。交互、输入和布局留在 UI 侧。 |

## 复核与故障覆盖

- 首轮独立审查发现部分尺寸改变后仍能录制、启动失败遗留反射登记、参数缓冲描述需要调用方推算，以及高频参数修改时的重复计算。现在快照在同一锁内取得描述、句柄、常量和版本。不能安全撤销的启动回滚会阻止卸载，单独用进程验证。
- 第二轮检查材质实例、槽位复用和异常退出。验证预乘透明叠放、两槽覆盖、在途拆卸、过期句柄、纹理和材质表真实读回。普通参数写入按受影响字段和未覆盖的子树传播。逐槽独立保留脏块，批量刷新失败可重试。
- 第三轮加入多个主材质和重新排序的参考画面。静态开关、继承关系、源代码和参数布局的更改先准备后提交。故意在第二次或第四次模板回调中抛出分配异常，检查失败后旧状态可用、作业数正确、槽位可以复用。模板注销与编译回调串行，模块停止检查仍非阻塞。
- 第四轮对照预热、异步 PSO 投递和图形管线热替换。分别在构建预热批次和推进批次期间注入失败，验证进度可以结束、可重试、没有遗留在途请求。取用 GPU 计时的测试按图编号匹配，连续吞吐测试仅在批末显式检查提交。
- 更多回归见[底层图形验收](GraphicsReliability.md)、[着色器与附件](ShaderParameters.md)、[材质生命周期](../Tests/Integration/MaterialLifecycleTests.cpp)、[材质综合测试](../Tests/Integration/MaterialTests.cpp)和[框架故障测试](../Tests/Integration/RenderFrameworkFaultTests.cpp)。

## 2026-12-26 实测

Windows x64 的两套完整构建与回归各通过 103/103。随后将测试中的 Vulkan 同步验证开关改为本机验证层建议的 `VK_LAYER_VALIDATE_SYNC=1`，重新构建两套配置。Development 相关测试通过 19/19。Shipping 对下方命令指定的 9 项各连续执行 3 次，27/27 通过。独立 Development ASan 构建对 13 项各执行两次，26/26 通过，包括两条 PC 管线的标准和压力工况。对应日志未出现 Vulkan VUID 或 ASan 报错。刻意注入的失败按预期返回。

### 逐图测量

表内单位为毫秒，每格为 P50 / P95。取 Shipping 三次独立运行中各分位数的中位数。每轮预热 8 图，2D 采样 96 图，3D 采样 48 图。每张图在测量结束后检查 CPU 提交，GPU 通过下一次复用同槽时返回的时间戳独立测量。CPU 的 `RenderFrame` 包含图构建、执行入口与可能的槽复用等待。CPU 提交等待不等于 GPU 耗时。各列不能直接相加推算帧率。

| 4096 个实例 | CPU 参数修改 | CPU RenderFrame | CPU 提交等待 | GPU 单 Pass |
|---|---:|---:|---:|---:|
| 2D，32 批，全部改 Tint | 0.239 / 0.391 | 0.150 / 0.217 | 0.094 / 0.134 | 0.028 / 0.035 |
| 3D，1 批，每图交错改 256 项 | 0.054 / 0.076 | 0.123 / 0.155 | 0.079 / 0.101 | 0.078 / 0.080 |
| 3D，1 批，每图混合改 4096 项 | 0.374 / 0.587 | 0.087 / 0.119 | 0.075 / 0.115 | 0.078 / 0.080 |
| 3D，1 批，全部改 CustomData | 0.109 / 0.238 | 0.093 / 0.117 | 0.083 / 0.107 | 0.078 / 0.082 |

3D 混合编辑轮换底色与粗糙度、法线强度和纹理索引。48 个全量采样图共有 65536 次真实换图。稀疏修改涉及分散的物理区间，其录制时间不一定随修改数量等比下降。采样区间内检查不触发着色器重编、参数表扩容、额外阻塞上传或读回。2D 还断言每图两个临时缓冲均复用。3D 在采样外重排实例并重建参考画面，比较两个槽的全部 4096 个中心像素。

### 多主材质与持续提交

- 连续 64 张图全部改写 4096 个实例，批末一次显式 CPU 提交检查。2D 平均每图 0.427 ms。3D 的 16 个主材质使用 16 次实例化绘制，每图更改 4096 份 Tint，平均每图 0.266 ms。3D 共修改 262144 次，1024 次管线查询全部命中。两项时间包含参数编辑和可能的内部等待。2D 每图还重建精灵数据，3D 复用静态物体流。
- 对同一组 16 个程序另跑 48 张稳定画面，逐图检查提交并读取 GPU 计时。GPU 单 Pass 为 0.086 / 0.090 ms。组号映射用关闭光源后的独立发光值逐格校验。这个 GPU 数值与上面的连续 CPU 计时来自两次独立采样。
- 4096 次独立标量写入的 P50，顺序写由 2.539 ms 降至 0.198 ms，按步长 4051 打乱后由 3.378 ms 降至 0.195 ms。最终批量刷新分别为 0.018 和 0.016 ms。基线和优化后使用相同的实例数与编辑次序。这里没有图构建或绘制。
- 首次挂接、编译 16 个程序到首张图提交合计约 341 ms。更改 1 个和另外 15 个主材质源码，CPU 更新入口分别用时约 0.114 和 0.630 ms。包括旧图读回、异步编译、PSO 创建和反复送图，直到新版本提交的墙钟时间约为 23.6 和 334.6 ms。三轮中后一组每轮仍提交 1947 至 2007 张图。旧版和新版分别读回验证。需要即时显示新效果的项目仍应提前编译、预热并检查就绪状态。

## 验收边界

- 本轮实际运行 Windows x64，NVIDIA GeForce RTX 5070，Vulkan 1.3，默认 GLSL 与 SPIR-V 工具链。Development 为动态链接，Shipping 为静态链接。开发配置在相关 Vulkan 测试中启用同步验证。没有改动已冻结的 Engine、Common、Window 或 Input。
- 两套样例是 1024 × 1024 离屏目标、双槽、单采样。2D 验证同序合批和双图集透明混合。3D 的 4096 个材质实例对应 4097 个立方体，额外一个检查反向深度遮挡。32 张实际纹理包括颜色卡、法线、ORM 和 24 种图案。覆盖单主材质和 16 个独立表面程序，16 个程序共享参数布局，各有独立管线。
- 本轮没有测试 4096 个不同的着色器程序、任意材质组合或长时间运行数天的稳定性。3D 档位明确要求 Bindless。未做移动端、Linux 及 Apple 原生验收，也未验证其他图形 API。窗口呈现、设备实际掉电、游戏逻辑和资源流送不计入这两条离屏管线的耗时。设备故障测试采用注入。
- 故障注入和内存检查覆盖指定路径。MSVC AddressSanitizer 独立构建使用 `/fsanitize=address /Z7`，关闭泄漏检测。不能据此证明无竞态、无泄漏或全部内存耗尽场景都可恢复。

## 复测

在仓库根目录执行，启用外部提供方测试。基准比较应串行运行，避免同时构建或使用 GPU 做其他工作。

```powershell
foreach ($cfg in 'windows-development','windows-shipping') {
    cmake --preset $cfg
    cmake --build --preset $cfg --parallel 8
    ctest --preset $cfg --output-on-failure
}
ctest --preset windows-shipping -V --repeat until-fail:3 -R '^Integration[.](Material|PCCanvas[.]Stress|PCForward[.]Stress|ShaderParameters|UIRenderFeature|RenderFramework|RDGGraphStress|RDGQueueStress|RHILifetimeStress)$'
```

## 2026-12-26 冻结清单摘要

`Plugins/Graphics/` 下 67 个文件，包括 Material 23、RDG 11、RenderFramework 5、RHI 18、ShaderCompiler 6、UIRenderFeature 3 和顶层 CMakeLists.txt。仅计算版本库纳入的文件及本轮新增源码，排除忽略的构建产物。将每个文本规范为 UTF-8 无 BOM 和 LF，按使用 `/` 的仓库相对路径逐字符升序排列。清单每行写文件的小写 SHA-256、两个空格、路径和 LF。清单的 SHA-256 为 `8dd9472e35773e7b4e00f8fcf3af289c1bd02f473b58953e93f91cc604cc5f4a`。
