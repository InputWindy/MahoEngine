# 场景计算 P0–P5 验收

[架构推导](SceneComputation.md) · [原始判据](SceneComputationPlan.md) · [C++ 接入](../Plugins/ComputeGraph/README.md) · [几何协议](GPUDrivenGeometryOperations.md) · [离线编译](../Tools/ComputeBake/README.md) · [冻结清单](ArchitectureBaseline.md)

2027-01-01，Windows x64，MSVC，桌面 Vulkan。运行时可直接读取场景与资产，也能由世界、查询或视图提出计算需求。离线工具可以持久化已经完成的结果。全部专项使用独立输入，可脱离具体游戏运行。

## 复核结论

冻结以下公共契约。用例用来证明特定组合成立，样例算法、数值预算和项目恢复策略留给调用方。原始规划中的文件划分和伪代码只供对照，实际接口见[插件入口](../Plugins/ComputeGraph/README.md)。

| 阶段与路径 | 最初证据及复核发现 | 本轮补齐后可依赖的行为 | 仍由项目决定或尚未验证 |
|---|---|---|---|
| P0 参照 | 直接函数能复算固定输入，单一机型的计时无法证明通用预算 | 保留粒子、积雪和空需求三类对照，记录工作量、负载字节、复用和零派发 | 不冻结测试数据和性能阈值。实际分配器峰值须在具体工作负载下另测 |
| P1 逻辑图 | 游标能前进，旧状态的采样时间仍会传到下一步，精确请求可能被拒绝 | `Evolve` 从第 k 步生成第 k+1 步，校验上下文时间，拒绝视图和瞬态输入。编译检查实现能力和预算，准备阶段给出选取的工作及传输标记，CPU 在录制前完成 | 端口内容身份、原生回调内部行为及实际资源预算由实现提供。单实例由单个驱动线程管理 |
| P1 世界 | 手动循环未验证 Gameplay 在部分子步成功后失败 | [TTimeline](../Plugins/ComputeGraph/Public/ComputeGraph/Timeline.h) 隔离候选，支持确认、取消、换代。空提交保留缓存，展示不会抢占推进。[Compute.World](../Samples/ComputeWorld/README.md) 实际驱动两个世界，6 帧各完成 8 步，注入一次失败后按已完成前缀恢复，事件分别消费 3 和 2 次 | 宿主决定时间策略。示例恢复所用的世界重建不自动保存任意 ECS、随机流或外部副作用 |
| P2 运行时 | 能在独立程序读资产，活跃世界中的延迟完成、替换失败缺少通用处理 | [TSnapshot](../Plugins/ComputeGraph/Asset/README.md) 按请求票据轮询，校验 GUID、解码后的内容版本与实际步，取消、超时、旧回调和拒绝均不覆盖已确认样本。仅替换满足需求的端口 | 首次用未登记路径查找可能同步读取文件头。既有驻留对象的淘汰由资产宿主管理 |
| P2 离线求值 | 领域可手写编码，缺少统一的图输出入口。高度样本无法恢复速度 | [CookOutput](../Tools/ComputeBake/PublicGraph/ComputeBake/Graph.h) 对类型化的主机端口隔离求值，命中时跳过绑定和上游。水波检查点单独保存高度、速度并校验有序输入前缀，支持从指定步续算 | 其他领域自行规定充分状态和版本。设备专用输出须由宿主完成异步取回再交给 Codec |
| P2 发布 | 多文件逐个覆盖，热命中也重写，失败可能留下新旧混合的源文件 | [CookData](../Tools/ComputeBake/README.md) 独占同名目标，验证暂存包，相同内容保留时间戳，最后发布运行时文件，普通失败回滚源文件。损坏封装可重建 | 只承诺原始 DataBlob，使用可信 DDC。跨文件断电原子性、崩溃后自动恢复未覆盖 |
| P3 设备 | 步号相同无法区分取消后的重试和不同生产图 | [FBufferState 与 FBufferReadback](../Plugins/ComputeGraph/Device/README.md) 区分图、版本、提交与完成。限制单个在途推进，拒绝错误的图和写入，过时读回可按原版本回收。粒子增加重启换代、乱序身份查找和失败重试 | 设备状态与 CPU 时间线由各自所有者确认。未验证物理设备丢失后的恢复 |
| P4 渲染 | 主机投影后绘制成立，仍缺少 GPU 模拟到同图几何的直接证据 | [TDeviceObjects](../Plugins/ComputeGraph/Rendering/README.md) 以只读列交接候选，执行刚体整表或首项区间写入，禁止跨图借用。图内深度与主色复用几何和覆盖，独立阴影拒绝依赖实例覆盖的投影物 | 每个独立朝向需相应对象行。独立 CSM、VSM 未接收设备生成流。其他管线验证各自适配器，未验证移动真机 |
| P5 裁剪 | 有单独领域测试，但仅配置构建系统无法发现最终链接缺项 | `Build.ProviderSelection` 增加独立程序的构建和执行。另分别构建纯玩法、纯回放程序。粒子、水波、导航边代价和积雪验证不同组合 | 不冻结演示用积分器、碰撞、动画剪辑或采样方片。新项目仍要按实际平台验证依赖和显示成本 |

### 两条接入路径

- **运行时**由世界保存已确认状态，在固定步或查询时绑定事实，提交成功后才交付样本。只求玩法时省去投影，只有绘制需要的纯求值可放在 VF 或材质。使用设备时，计算结果可在同图直接交给后续 Pass。需要 CPU 消费的版本必须显式读回，未完成时按请求时限选择旧值、重算或拒绝。
- **离线**由领域定义内容身份和 Codec，先校验源数据，再按需计算，最后编译交付资产。运行时仅加载封装文件，独立校验后绑定同一端口。采样与继续模拟是两种不同需求。水波第 4 步检查点续到第 8 步只推进 4 步，源数据和运行时包均与完整计算逐字节一致。已有热缓存时，错误的检查点仍被拒绝。

## 分阶段证据

| 阶段 | 可运行入口 | 确认结果 |
|---|---|---|
| P0 对照 | [ComputeSparkCases](../Samples/ComputeSparks/README.md)、[ComputeSnowCases](../Samples/ComputeSnow/README.md) | 火星按固定输入对照直接函数和逻辑图，核对 418,176 行、身份、决定位置和亮度的事件序列及两种投影。积雪另有 63 个采样对照，含脚印和冲击。 |
| P1 逻辑图、CPU | [Compute.Graph](../Tests/Integration/ComputeGraph/Cases.cpp)、[Compute.Animation](../Tests/Integration/ComputeAnimation/Cases.cpp) | 两世界共享定义，世界各自提交。三次固定步只消费一次冲击。65,537 行按 256 分块共 257 块，末块一行。双骨剪辑实际调用 Animation，首帧、复用、单视图变化、只求挂点、姿态变化各派发 6、0、1、2、6 个任务。 |
| P2 跨步与资产 | [Integration.FieldBakeCases](../Tests/Integration/ComputeField/FieldBakeCases.cpp)、[Compute.BakeProcess](../Samples/ComputePlayback/README.md) | 13×7 网格推进 8 步。CPU 计算、编码、数据资产编译、独立运行时加载和采样逐格误差为 0，预设容差 0.00001 米。冷烘焙执行 2 个节点，热烘焙执行 0 个。第 8 步资产拒绝第 9 步请求和续算请求。 |
| P3 设备计算 | [Compute.RDG](../Tests/Integration/ComputeRDG/Cases.cpp)、[Compute.DeviceBake](../Tests/Integration/ComputeRDG/DeviceBake.cpp) | 不创建视图。29×13 网格推进 15 步，22 个 Pass，7 次延迟采样，覆盖两次取消、一次注入的录制故障及恢复。GPU 已推进到第 7 步时仍能取回并烘焙第 4 步，CPU 高度和速度对照最大绝对差为 0。 |
| P4 几何与材质 | [Graphics.ComputeGeometry](../Tests/Integration/ComputeGeometry/README.md)、[实例输入回归](../Tests/Integration/GPUDrivenInstanceWordTests.h) | 共享网格和材质行，独立颜色与覆盖。38 张图含 6 张同图双机位、8 张设备直连，44 个视图共检查 202,752 个像素。模拟读回 0 次，另测 4 次拒绝和 2 次取消。验证不透明可见性重建、直接绘制、遮罩、透明、深度捕获、换槽和剔除。运动历史由连续单机位图单独验证。 |
| P5 独立检验 | [Compute.Interaction](../Tests/Integration/ComputeInteraction/Cases.cpp)、[ComputeScale](../Tests/Integration/ComputeScale/README.md)、[裁剪程序](../Tests/BuildProfiles/ComputeStandalone.cpp) | 火星碰撞后下一步产生水波，3 步内共 1 次冲击。两处取消重试和信号重投没有重复作用，移除视图仍可推进。改动一台相机只执行 1 个投影。独立积雪接入和裁剪后的服务器运行均不需要粒子库。 |

## 计算结果如何替换

| 替换条件 | 验证 |
|---|---|
| 不同粒子算法 | [ComputeParticleCases](../Tests/Integration/ComputeParticles/Cases.cpp) 验证持久列、碰撞退休、延迟子事件、同一步增量、重试与换代。火星用年龄和种子解析计算，无需同一种积分器。[Compute.GPUParticles](../Tests/Integration/ComputeGPUParticles/README.md) 用项目提供的设备算法推进 11 步，96 个粒子全部出生及退场，核对 5,896 个 32 位字，差异 0。 |
| 关闭上游生成 | 水面只求高度时绑定资产，另求速度时保留求解器，旧输入失效时恢复实时计算，分别执行 0、1、2 个节点。[Compute.SparkBake](../Tests/Integration/ComputeSparkBake/Cases.cpp) 重载 16 行世界数据，跳过源事件和生成器。两相机各自展开圆片及条带。移动一个相机执行 2 个投影，修改种子使旧版本失效。 |
| 更换 Codec | [Integration.ComputeDataBakeCases](../Tests/Integration/ComputeField/ComputeDataBakeCases.cpp) 以导航边代价为独立数据，复用同一个 CookData。验证版本失效、损坏封装回退和无效负载拒绝。 |
| 更换绘制管线 | [Graphics.ComputeCanvas](../Tests/Integration/ComputeCanvas) 以同一份记录产生两路 2D 投影，8 帧核对 24,576 个像素。[Graphics.ComputeForward](../Tests/Integration/ComputeForward/README.md) 让 Mobile 3D 与 PC Forward+ 使用同一雪场适配器，各 6 帧核对 92,160 个像素，含卸下适配器后的恢复。 |
| 去掉框架或后端 | 仅链接 ComputeGraph 的独立程序求出 7² = 49。无第三方缓存并禁用 Vulkan 时，原 Server 无计算图链接，GameplayPruned2D 原测试通过。关闭资产编译器且不选择 RHI、ShaderCompiler 的独立回放程序可读取另一构建生成的资产。 |

## 成本

以下为独立 Shipping 构建中串行运行专项的一次记录。时间单位为微秒。两次运行受机器负载、时钟和回收时机影响，不能作为跨平台阈值。

- 火星使用 432 个事件、3,456 行、双视图各 6,912 个四边形。世界列、两路投影和事件历史的有效负载分别为 221,184、1,216,512、24,192 字节，不含分配器和缓存元数据。编译耗时 3.7。121 次采样的 P50 / P95 分别为直接调用 784.4 / 951.1、逻辑图 803.6 / 1,065.6、复用 4.9 / 12.8、无需求 0.3 / 0.7。无需求无任务，仍有创建请求的开销。
- 128×128 离屏测试保持 1,000 个背景实例可见，逐档增加参与剔除的候选。每档预留 100 个动态实例，各方式累计 128 帧。整表 6 个 Pass，区间 7 个，均为一次提交批次。稳态区间每帧生成 20,800 字节，再设备内复制 20,800 字节，无阻塞上传或读回。GPU 列为收到完整时间戳的各 Pass 之和。驱动列包含准备和构图，不能推导整机显示帧率。

| 静态候选 | 关闭动态操作 GPU P50 / P95 | 整表 GPU P50 / P95 | 区间 GPU P50 / P95 | 区间驱动 P50 / P95 |
|---:|---:|---:|---:|---:|
| 1,000 | 29.38 / 30.50 | 45.98 / 47.74 | 38.69 / 49.89 | 58.4 / 191.9 |
| 10,000 | 47.74 / 49.79 | 117.02 / 125.63 | 39.97 / 50.75 | 69.6 / 195.4 |
| 100,000 | 386.08 / 424.74 | 4,106.62 / 4,317.63 | 44.38 / 53.54 | 74.7 / 204.2 |

十万档整表生成 20,820,800 字节。区间方案两槽多占 41,641,600 字节，停用并退役后实际释放 4 个缓冲。关闭操作时读取 CPU 可见表，区间路径使用设备本地镜像，两者的差值包含存储位置变化。千档区间 P95 略高于整表。具体选择应结合显存与写入比例，另一次独立测量和限制见[规模测试](../Tests/Integration/ComputeScale/README.md)。

## 复现

在依赖已就绪的 Windows 桌面构建中，开启 BUILD_TESTING 与 MAHO_TEST_EXTERNAL_PROVIDERS。下例只运行本专项无窗口用例。测试要求 Vulkan 设备和工程对应的图形能力。先备好依赖缓存，必要时通过 MAHO_DEPS_CACHE_DIR 指定目录。测试构建可关闭示例主程序。

```powershell
$options = '-DBUILD_TESTING=ON -DMAHO_TEST_EXTERNAL_PROVIDERS=ON -DMAHO_BUILD_SAMPLES=OFF -DMAHO_TEST_GAME_TRANSPORT=OFF -DMAHO_ASSET_MATERIALX=OFF -DMAHO_BUILD_ISLAND_PREVIEW=OFF -DFETCHCONTENT_FULLY_DISCONNECTED=ON'.Split(' ')
cmake --preset windows-shipping -DMAHO_BUILD_ASSET_COMPILER=ON @options
$runtime = 'ComputeWorldSample ComputeGraphCases ComputeAnimationCases ComputeParticleCases ComputeSparkCases ComputeSnowCases ComputeRDGCases ComputeGPUParticleCases MahoComputePlayback ComputeCanvasCases ComputeForwardCases ComputeScaleCases ComputeGeometryCases MahoGPUDrivenTests MahoGPUDrivenBackendTests ComputeInteractionCases MahoShaderParametersTests MahoRenderFrameworkTests MahoMaterialTests MahoRDGPipelineCacheTests MahoRDGGraphStress MahoRDGQueueStress'.Split(' ')
$offline = 'MahoComputeBake ComputeDeviceBakeCases ComputeDataBakeCases FieldBakeCases ComputeSparkBakeCases'.Split(' ')
$filter = '^(Compute\..*|Graphics\.Compute.*|Integration\.(ComputeDataBakeCases|FieldBakeCases|ShaderParameters|RenderFramework|Material|RDGPipelineCache|RDGGraphStress|RDGQueueStress)|Compute(Spark|Snow|Particle)Cases|Graphics\.GPUDriven(Backend)?|Build\.ProviderSelection)$'
cmake --build --preset windows-shipping --target @runtime @offline
ctest --preset windows-shipping -R $filter --no-tests=error --output-on-failure

cmake --preset windows-development -DMAHO_BUILD_ASSET_COMPILER=OFF @options
cmake --build --preset windows-development --target @runtime ComputeSparkSnapshot
ctest --preset windows-development -R $filter --no-tests=error --output-on-failure
```

本轮在独立构建目录使用已有依赖缓存，禁止下载，关闭与本轮无关的 GameTransport 与 MaterialX。Shipping 静态链接 27/27，Development 动态链接 22/22。后者刻意关闭离线编译器，少五项烘焙用例，仍构建回放程序和粒子快照库。另以空依赖缓存、关闭 Vulkan 和外部提供方的构建通过 7 项 CPU 用例。关闭测试、样例集合和资产编译器后，单独选择 MAHO_BUILD_COMPUTE_PLAYBACK 可读回另一构建生成的文件，单独选择 Samples/ComputeWorld 为应用目录可驱动玩法。以上为专项选择，包含既有材质、着色器参数、RenderFramework、GPU Driven、RDG 缓存及压力回归。

## 可扩展边界

- 原生 Kernel 自行声明读写、容量、精度和实现。图负责端口关系、实际版本和需求裁剪。未实现跨语言自动翻译、自动选择等价 CPU/GPU 算法或隐式设备读回。原生回调内的索引、访问类型和外部副作用仍需领域验证。调度成功只说明 CPU 批次或录制成功，设备接纳和设备完成须分别确认。
- CPU、GPU 的算法和参考结果按用例逐项验证。录制失败、提交前拒绝和取消可重试，未注入物理设备丢失。可能已部分提交的存储进入隔离，需由所有者安全重建。
- 两个垂直相机使用两个可见层和四行对象，共用一次几何操作。每新增独立朝向仍需显示行。实例字仅限 GPU Driven 刚体。图内深度捕获没有覆盖独立 CSM 或 VSM 读取设备生成流。Forward 的雪场是采样方片，动画用合成双骨剪辑。Mobile 3D 在桌面离屏验证，未在移动设备运行。
- 通用离线入口封装原始 DataBlob。领域决定身份和编码，样本无法恢复未保存的历史。损坏的共享 DDC 会被绕过，未自动修复。同名互斥保护普通发布过程。若进程中断，须隔离残留暂存目录并重新核验，操作见[恢复步骤](../Tools/ComputeBake/README.md#发布与恢复)。
