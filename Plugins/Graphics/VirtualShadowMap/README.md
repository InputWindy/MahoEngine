# VirtualShadowMap

方向光、点光和聚光的虚拟阴影页提供方。源自 [Maho2 VirtualShadowMap](https://github.com/InputWindy/Maho2/tree/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/VirtualShadowMap)，授权见 [LICENSE.Maho2.txt](../../../LICENSE.Maho2.txt)。

项目在多条管线间共用阴影时，使用 [ShadowRenderFeature](../Features/ShadowRenderFeature/README.md) 的 `FVSMTraits` 接入。下面是直接使用虚拟阴影提供方的约定。

| CMake 目标 | 适用场合 |
| --- | --- |
| `Maho::VirtualShadowMapTypes` | 绘制端只读取 [FVirtualShadows](Public/VirtualShadowMap/Types.h) 和投影数据 |
| `Maho::VirtualShadowSampling` | 独立的 [采样与绑定](Public/VirtualShadowMap/Sampling.h)，只依赖数据协议，可供不同渲染管线共用 |
| `Maho::VirtualShadowMapInterface` | 上层通过 [ILiveShadowMap 或 IVirtualShadowMap](Public/VirtualShadowMap/VirtualShadowMap.h) 编排，或实现其他页分配与投影策略 |
| `Maho::VirtualShadowMap` | 使用 `Maho::VirtualShadow::CreateLive` 或 `Create` 构造默认实例，分配独立的物理深度池 |

## 当前视图的方向光

在同一设备和图资源域内创建 `CreateLive(Context, Config, Error)` 实例。每个视图使用独立实例。图集默认有 32 × 32 个 128² 物理页，R32_UInt 常驻 64 MiB，另有图内深度附件、命令及临时缓冲。实时路径要求间接计数绘制、非零 firstInstance、相应的多绘制能力和至少四个可用的顶点裁剪距离。遮罩贴图另需启用 bindless。检查创建结果和每次声明结果。

1. 在主深度完成后、光照之前调用 `ILiveShadowMap::Record`。提供单采样反向 Z 的 D32 或 R32 浮点深度、`ClipToWorld`、相机位置、光传播方向和 [FPageGeometry](Public/VirtualShadowMap/Types.h)。相机、几何和裁剪逆矩阵共用同一相对坐标系。支持常规近裁面的透视和正交视图。生产方保证顶点、索引、材质、簇范围和包围盒有效。
2. `VSM.MarkDepth` 根据深度纹理尺寸和投影估算屏幕像素的世界尺寸。每个接收点直接选级，按页边距和太阳光锥覆盖范围标记邻页。标记同时记录沿光向最远的接收深度，向外取整。`VSM.Coarsen` 和 `VSM.Pressure` 在 GPU 上决定当图预算，无需等待读回。
3. 通过位图和前缀计数按虚拟地址分配，先用空闲槽，再按闲置时间分组淘汰。只有脏层参与簇分类。先用脏页位图筛选，再检查投影包围盒与页的分离轴，剔除整个簇都在接收面之后的情况。一个作用域内清理并间接绘制所有脏页。顶点阶段按四个页平面裁剪，片元阶段复核页归属。空几何同样清除失效页。
4. 在同图消费 `FLiveResult::Shadows`。执行后将该图的 `FRDGExecution` 交给 `Observe`。只有已接纳的图可复用。若提交仍在进行，可再次观察。下次声明也会无等待地复查一次，仍未接纳时重建。每实例由同一驱动线程串行使用，最多一个尚未观察的声明。失败时放弃整张图。保持 RDG 服务借用及外部资源直至在途使用结束，排空后 `Shutdown`，设备故障无法排空时改用 `OnDeviceFault`。

### 动态投影轮廓

实时方向光在初始化时编译 `FLiveConfig::Silhouettes`。反馈标记至少需要 84 字节推送常量，页光栅化使用图集边长、浮点时间和材质行数。`FLiveRequest::MaterialTime` 取自主绘制的同一份快照。静态材质表不生成动态轮廓代码。

几何提供方将原始 UV0 打包为半精度二元组。材质行末尾的 32 位字使用第 0 位表示遮罩，第 1～31 位表示轮廓程序的编号，0 为静态。动态包提供内容和顺序一致的 `FPageGeometry::Silhouettes`，借用到本次声明结束。基础遮罩经过 UV 变换后采样，位置偏移与覆盖率程序读取原始 UV0 和[共用轮廓输入](../Features/ShadowRenderFeature/README.md#与主绘制共享材质轮廓)。每个簇及其空间组都必须覆盖程序声明的最大位移。

扩展输入沿用现有 `Materials` 存储缓冲。前 `MaterialCount × 8` 个 32 位字为基础行，随后依次存放 `MaterialCount` 行附加纹理槽和常量、`ProgramVertexCount` 行附加顶点通道。具有附加通道的程序化投影只能引用这段顶点前缀，静态投影可排在它之后。各行字数由 `FSilhouetteLayout::MaterialWords()` 和 `VertexWords()` 给出。只有被引用的顶点通道占用空间。NanoMesh 先用主绘制的 `PackNanoChannels` 读取烘焙属性和按全局顶点编号排列的 `ExtraChannels`。所有采样纹理都须在 `Textures` 中向 RDG 声明，包含顶点阶段用于位移采样的纹理。

时间变化时，提供方将 `AnimatedBounds` 的保守范围与本图显式编辑一起投影，覆盖旧位置和新位置，并清理范围内的闲置页。GPU Driven 适配器在投影包创建时合并动画簇，至多提供 64 个范围。若独立动态投影包没有提交动画范围，时间一变即禁止沿用旧页。时间不变或几何不含动态投影时，仍按版本、投影和接收深度复用。

动态轮廓仅用于 `CreateLive` 的方向光投影。显式接收点及局部灯的 `Create` 路径使用调用方准备的不透明三角形。动画时间变化时，缓存按整个保守范围失效。范围包含大量空隙或多个分散物体时，静态区域也可能被重画。替换几何、贴图内容或原点仍须递增版本或显式提交新旧范围。使用 NanoMesh 层次投影且启用动态轮廓时，资产须包含对应的 UV0。

[局部动画测试](../../../Tests/Integration/GPUDrivenShadowAdapterTests.h) 用四个接收页覆盖一个小投影物的出现、暂停和消失。预期首图重画四页，随后依次重画一页、零页、一页，同时核对明暗像素。测试先通过同步颜色捕获等待图命令完成，再读映射的页计数缓冲。`WaitForSubmissions` 仅确认提交，不能用于保证 GPU 复制已经结束。

### Clipmap 与预算

默认单位为米，`FClipmapResolution` 使用 17 级。`NearRadius` 为 1.28，最细正交全幅是半径四倍，16,384² 虚拟纹素，约 0.3125 毫米每纹素。每级宽度翻倍。`MinDepthRange` 独立指定最小光向半深度，投影为深度对齐预留余量。按场景设置末级覆盖范围和投射器高度。

- `QualityBias` 默认 −0.5。透视视图考虑视距、水平视野和实际渲染宽度，正交视图按可见宽度设置选层下限。偏移增加一级约令纹素宽度翻倍，受几何覆盖下限和总层数限制。
- `Border` 默认为页宽的 5%。太阳软阴影同时按光锥扩展，最大横向偏移限制为主级一页。标记和采样共用 [选层公式](Public/VirtualShadowMap/Clipmap.h)。
- `TargetLoad` 默认 85%，`MaxPressureLevels` 默认 2，设 0 禁用。按原始需求计算候选档的实际页数。超预算时当图选可容纳的最精细整档。更精细一档连续十张已接纳图的需求都不超过目标后恢复一级。目标取物理页池负载与 `PageTarget` 两者中较小的值。目标为零也保留项目允许范围内的必要绘制。硬切镜头时将该图的 `CameraCut` 设为 `true`，直接按新需求计算档位，不继承旧视图的恢复计数。投影相容时仍可命中有效页。连续移动保持默认 `false`。
- `Revision=0` 每图重画。非零版本相同且投影相容时支持整页滚动和跨图复用。最远接收深度扩张到缓存覆盖之外时自动重画。`RetainGraphs` 默认 8，未请求页不对当前图发布，有压力立即可驱逐。局部编辑同时提交旧、新包围盒，闲置页也要失效。几何、形变、遮罩、贴图或原点更换须更新版本或提供完整失效范围，提交前保留尚未确认的失效记录。静态和动态投射器共用图集，持续变形区域按页重画。
- `Counters` 的 20 个 uint32 字段见 [FLiveResult](Public/VirtualShadowMap/VirtualShadowMap.h)。0～7 为命令、请求、命中、安排重画、池不足、命令不完整、所需命令和已发三角形，8～15 记录原始需求、实际降档、脏层、上次及目标档、闲置候选、驱逐与恢复计数。16 是进入精测的空间组数，17 是进入精测的簇数。线性布局的组数恒为零。18 是本视图实际页目标，19 是降档后仍超出目标的需求页数，包含可复用页。软超支与物理缺页须分别检查。完整发布数为请求减两类缺页。超出最大降档仍可能缺页。命令不足时整页撤销，禁止复用不完整结果。命令及三角形计数为 32 位，命令竞争时不保证哪一页完整。

### 投影几何的 LOD

`FClipmapResolution::MaxGeometryErrorTexels` 默认 0.5，设为 0 时只画最细层。该值须为有限非负数，变更会使原有缓存失效。它控制几何层级，页分辨率仍由接收面和页压力决定。各脏层采用自己的世界误差预算 `4 × NearRadius × 2^level / 16384 × MaxGeometryErrorTexels`，同一层所有页共用一个预算。

`FPageGeometry` 的每条簇记录占 12 个 32 位字。第 9 和第 10 号字（从零计）存世界空间自身误差与父误差的浮点位模式。仅当预算落在 `[自身误差, 父误差)` 时该簇参与投影，父误差为 0 表示无上限，无层次的簇两项都填 0。生产方负责组内阈值一致及粗细两侧完整。`ClusterGroupCount=0` 使用线性表。启用分组时，簇表末尾每 64 簇追加一行覆盖所有成员的包围盒和误差范围，尾组允许不足 64 簇。`ClusterCount` 只计原始记录。GPU 在同一个分桶 Pass 内按脏页位图排除无关的组和层，再对保留成员逐簇检查误差、投影、相交和接收深度。每个 64 线程工作组负责两个空间组，每线程最多精测两个簇，尾组只访问有效范围。细测与线性路径共用同一段代码。`CreateVirtualCasters` 默认从 1024 簇开始按 Morton 顺序分组，可通过尾参数 `MinSpatialClusters` 调整门槛或传 0 关闭。组表超出设备范围会拒绝创建。

### 采样和软阴影

方向光的每个采样方向只要遇到一层遮挡就应被挡住。反向深度页只存离光源最近的一层。远离接收点的叶片可能盖住较近的投影记录，沿斜射线跨过近层后又看到天空。SMRT 利用已读取的近层区间和首次开口估计重叠，仅在估计的遮挡范围严格落在开口内时恢复遮挡。缺页不能用作连续遮挡证据。没有增加采样次数或第二层深度，极薄缝隙和多层交叉仍是近似。参见[交叉叶片回归](../../../Docs/ShadowSamplingAcceptance.md#交叉草叶与真实透光缝)。

`Maho::VirtualShadowSampling` 无需链接默认图集实现。声明 `FSamplingInputs`、在图内用 `BindSampling` 绑定，并将 `SamplingSource()` 拼接到参数声明之后。使用 `VsmSunVisibility` 或 `VsmLocalVisibility` 得到可见比例。独立提供方须遵循 [页表与深度协议](Public/VirtualShadowMap/Types.h)，方向光各级须共用正交光照基底。压力档保存在实时表首级未使用的最后一个 mip 字中。跨页重查映射，目标页未驻留时查找可用的粗级并在相应投影下重新计算深度。所有级都缺失时该接收点按无遮挡处理。

`FShadowFilter` 控制采样。实时方向光默认太阳全角 0.5357°，4 条射线、每条 4 步。`Rays=0` 或零光源角度选择硬阴影。`RayNear` 和 `RayLengthScale` 决定射线长度下限与视距比例。显式点光及聚光可指定 `LocalSourceRadius`。采样沿光源圆盘方向分散，按平方间隔靠近接触面。方向光的偶数射线按相反方向配对，距离采样相位独立于圆盘方向。单层深度无法还原隐藏的多层遮挡，宽光源受最大追踪范围约束，低采样仍可能看见噪点。

方向光在光空间按采中纹素的中心与接收面的相对高度判断遮挡，步进区间使用同一个接收面。直接命中请求页且接近表面时，采样器用页内四个有效深度检查共面和接触。跨越边缘时可以检查共用中心纹素的另一组，禁止从相邻物理页借深度。未通过检查时使用法线给出的斜率。两者均受 `SlopeClamp` 约束，只对未补偿的斜率追加偏置。方向光的深度偏置仍由 `DepthBias` 指定。测试和已知局限见[接收面与时域采样验收](../../../Docs/ShadowSamplingAcceptance.md)。

`FVirtualShadows::JitterPixels` 是当前视图的投影抖动，两个分量分别在 [-0.5, 0.5] 像素内，默认值为零。实时 VSM 接线从同一图、同一投影的主视图或捕获视图取得有效历史，切镜和无历史时清零。预构建输入由提供者传入并负责重置。它只影响消费端的软阴影序列，不参与页分配与缓存失效。采样包现有五行全局数据，独立使用时请配套使用本版本的参数声明和着色器。

[实时路径验收](../../../Tests/Integration/GPUDrivenLiveShadowTests.h) 和 [采样验收](../../../Tests/Integration/GPUDrivenLightingTests.h) 覆盖接触硬化、跨页与跨级、变焦、遮罩、压力恢复、滚动、局部失效、闲置复用、拒绝提交、弃图和多图在途。技术背景见 [Epic 虚拟阴影贴图说明](https://dev.epicgames.com/documentation/en-us/unreal-engine/virtual-shadow-maps-in-unreal-engine?application_version=5.6)。

## 显式接收点与局部灯

以下为 `Create` 和 `IVirtualShadowMap` 的独立接口。

1. 在驱动线程按实例调用。每实例绑定同一个 RHI 设备和 RDG 资源域，独立的图集使用独立实例。每页 128 × 128，`FConfig::PoolPagesXY` 指定每边的物理页数。
2. 在光照声明前调用 `Record`，提供方向光或局部灯、接收点及世界空间的不透明投影三角形。二选一使用 CPU 位置列表或图内 `float3` 存储缓冲，坐标原点与该视图一致。可提供接收掩码、页面扩张和按最远反向深度构造的遮挡层级。项目负责选择投射几何和接收点。
3. 默认修订号 0 按动态内容绘制。非零修订号允许缓存静态内容。局部改变时传入变化前后的包围盒。投影变化、失效和驱逐均须重新绘制相关页。通过 `FResult::Stats` 区分申请、复用、绘制、失效、驱逐和当前驻留。
4. 在同一图内把 `FResult::Shadows` 交给光照。图内快照不可跨图保留。需要从实测深度生成下一批页需求时使用 `MarkDepth`，反馈留在 GPU。如需读回，由宿主选择异步传输和完成点。
5. 每实例同时只允许一张尚未执行的图。声明失败时放弃该图。执行后立即用该图的 `FRDGExecution` 调用 `Observe`，即使仍为 Pending 也无需阻塞下一张图。只有 Accepted 允许复用此次内容。Pending 可以在下次声明前再次查询，否则下一张图重新填充。中途取消或失败不能提交新缓存。
6. 停止前排空所有使用该实例的图，再调用 `Shutdown`。无法安全排空的设备故障走 `OnDeviceFault`。提供方代码须保活到实例释放。

[集成测试](../../../Tests/Integration/GPUDrivenVirtualShadowTests.h) 包含同图深度标记、物理页渲染、局部失效、页池压力、交错声明、弃图、录制失败和连续提交。级联阴影是 [GPU Driven](../Features/GeometryRenderFeature/README.md) 的另一种输入，同一视图只能选择一种阴影来源。
