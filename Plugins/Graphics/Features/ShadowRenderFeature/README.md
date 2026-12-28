# ShadowRenderFeature

[公共 Feature](Public/ShadowRenderFeature/ShadowRenderFeature.h) 按视图向光照交付本图的可见度采样参数。项目可以在 PC 和移动档位选不同实现，同一图的主视图和捕获也可以分别选择。算法选择由宿主的 Traits 决定。两条路径均不创建额外的全屏阴影遮罩。

| 项目选择 | 直接链接的目标 | 生成所需的输入 |
| --- | --- | --- |
| `Shadow::TCSMTraits<4, 1024>` | `Maho::CascadedShadowBackend` | 1 到 4 个方向光投影矩阵，以及当前图的几何或已有的级联图集 |
| `Shadow::FVSMTraits` | `Maho::VirtualShadowBackend` | 实时投影需要本视图的反向 Z 深度、视投影、光线方向、相机、投影几何和独立页缓存。也可直接给出已生成的虚拟页 |
| `Shadow::FUntexturedVSMTraits` | `Maho::VirtualShadowBackend` | 保留实时页生成，拒绝需要纹理的投影几何，不要求 Bindless |
| `Shadow::FPrebuiltCSMTraits` | `Maho::CascadedShadowBindings` | 直接交付 `FCascades`，不编译级联深度程序 |
| `Shadow::FPrebuiltVSMTraits` | `Maho::VirtualShadowBindings` | 直接交付 `VirtualShadow::FVirtualShadows`，不需要实时页生成器 |
| 自定义生产者 | `Maho::ShadowRenderFeature` | Traits 提供 `Name`、`Order`、`Required`、`Requirements`、`FRequest`、`FSamplingPolicy` 和 `Backend`，可使用自定义采样布局 |
| 单独消费 | `Maho::ShadowRenderFeature`，按需链接 `Maho::CascadedShadowBindings` 或 `Maho::VirtualShadowBindings` | 无阴影和 CSM 可独立编译。使用 VSM 采样不要求链接默认页生成器 |

这些目标使用普通的 `IRenderFeature` 挂载方式。宿主仍通过 `maho_link_plugins` 声明所需的服务。独立 CSM 示例使用 RDG、ShaderCompiler、RHI、Config、Paths 和 Log，无需启动 Material、Gameplay、GPU Driven 或虚拟页提供方。

[RenderFramework](../../RenderFramework/README.md) 在挂载前按所选实现校验。实时 CSM 按最大级联数和块边长检查图集尺寸，使用自己的 D32 图集。实时 VSM 需要反向深度附件、生效的多绘制间接、间接计数与首实例、至少 4 个顶点裁剪距离，以及页计算所需的工作组和缓冲上限。默认带纹理版本还需要生效的 Bindless。预建类型的请求只接受采样源，无法借此绕过实时校验。实时类型即使某一张图只用预建数据，仍须满足该实现的完整要求。

## 由项目编译生产端与消费端

一个管线只列出会消费的输出类型。同一个采样布局只列一次。级联数、贴图开关以及实时与预建的区别由生产端处理。下面示例把 CSM 与 VSM 编进同一个程序，允许同一张图内交给不同视图。

```cpp
namespace Sh = Maho::Shadow;
using FCascades = Sh::TCSMTraits<2, 512>;
using FVirtual = Sh::FVSMTraits;
using FShadows = Sh::TShadowPipeline<
    FCascades::FSamplingPolicy, FVirtual::FSamplingPolicy>;
namespace GD = Maho::GPUDriven;
using FGI = GD::TIndirectTraits<true>;
using FLists = GD::TLightCullingTraits<FShadows, FGI, true, true>;
using FResolve = GD::TDeferredLightingTraits<FLists>;
static_assert(FResolve::ResolveVariantCount == 27);

FShadows::TProducer<FCascades> Cascaded;
FShadows::TProducer<FVirtual> Virtual;
GD::TGIRenderFeature<FGI> Indirect;
GD::TLightCullingRenderFeature<FLists> Lights;
GD::TLightingRenderFeature<FResolve> Lighting;
```

把这些实例交给同一个 [AssemblePipeline](../README.md)，同时加入对应的几何生产者和下游消费者。仅 CSM 使用 `Sh::TShadowPipeline<Sh::FCSMSampling>`，仅 VSM 使用 `Sh::TShadowPipeline<Sh::FVSMSampling>`。`Sh::TShadowPipeline<>` 只允许无阴影。所有组合都包含无阴影的空参数变体。上述组合有三种阴影布局、三种局部光路径和三种间接光布局，共 27 个变体。只选 VSM、MegaLights 及 SurfaceCache 时为 2 × 2 × 3 个。预建和实时 VSM 共用 `FVSMSampling`。

**按视图分派，按具体 Shader 绑定。** [TSampling](Public/ShadowRenderFeature/Sampling.h) 在 CPU 上用 `std::variant<FNoShadow, Policies...>` 保存当前视图的一个采样结果。[延迟着色](../LightingRenderFeature/Public/LightingRenderFeature/LightingRenderFeature.h) 用 `Visit` 选中具体采样策略，[TResolve](../LightingRenderFeature/Public/LightingRenderFeature/LightingResolve.h) 把该策略的 `FParameters` 嵌入本次 Pass。CSM 只有 `CascadeData` 和 `CascadeDepth`，VSM 只有 `VsmData`、`VsmPageTable` 和 `VsmPhysicalDepth`，无阴影时这一组为空。每个变体使用对应的 `Source()`，未选布局不绑定占位资源。[前向着色](../ForwardRenderFeature/Public/ForwardRenderFeature/ForwardRenderFeature.h) 也按采样策略嵌入参数。

项目也可以编入多个完整的候选组合，取得 `Renderer.GetResolvedCaps()` 后选择符合项目质量要求的一组。先用 `CombineRenderRequirements` 在编译期合并该组合的生产者和光照 Traits 需求，硬需求取并集，限额取最大值，深度约定或格式冲突会让常量求值失败。再用 `CheckRenderRequirements` 对照实际设备和启用策略。框架在挂载时仍检查实例追加的需求。项目负责声明候选与优先级，所有候选都不满足时报告失败。

## 同一份场景输入

Gameplay 只发布一份 [FRenderSceneSnapshot](../../../Gameplay/Features/RenderFeature/Public/DrawTypes/RenderScene/RenderSceneTypes.h)。它保存不可变的代理页、相对原点、维度和版本。资源由渲染端解析。`FSceneInput` 需要同时提供对应版本的网格、实例、姿态、地形元数据和材质行标识。下面的 `Backend` 是项目选择的 [IBackend](../GeometryRenderFeature/Public/GPUDriven/Backend.h)，可用 `GPUDriven::CreateBackend()` 取得默认实现。只构建一次 `FScene`，主绘制和投影共享这个结果。

```cpp
namespace GD = Maho::GPUDriven;
// Snapshot、Meshes、Instances、Poses、HeightSources、MaterialIds 来自本次冻结的输入。
GD::FSceneInput Input{Snapshot, Meshes, Instances, Poses, HeightSources, MaterialIds};
std::vector<float> Displacements;
for (const auto& Row : Surfaces)
    Displacements.push_back(Row.Program.Silhouette.MaxDisplacement);
Input.MaterialDisplacements = Displacements;
auto Scene = Backend->Build(Input, Error);
if (!Scene) return false;

const GD::FShadowScene Source{*Scene, Surfaces, ShadowMask, HeightSamples};
auto Cascaded = GD::CreateCascadeCasters(Device.ResourceAccess(), Source, Error);
if (!Cascaded) return false;
auto Virtual = GD::CreateVirtualCasters(Device.ResourceAccess(), Source, Error);
if (!Virtual) return false;
```

- 级联适配器 [CreateCascadeCasters](../GeometryRenderFeature/Public/GPUDriven/CascadeCasters.h) 链接 `Maho::GPUDrivenCascadeCasters`。它使用普通顶点和索引缓冲，无需开启多绘制间接、GPU Driven 主绘制或任何虚拟页功能。仅轮廓程序的显式纹理采样需要 Bindless。虚拟页适配器 [CreateVirtualCasters](../GeometryRenderFeature/Public/GPUDriven/ShadowCasters.h) 链接 `Maho::GPUDrivenShadowCasters`。只创建管线选用的投影包。只用现成图集或独立的几何提供方时，可省略整个场景转换。
- [FShadowScene](../GeometryRenderFeature/Public/GPUDriven/ShadowScene.h) 借用构建结果和材质行，只在创建投影包时读取。`Surfaces` 的材质标识须与场景行表逐行相同。`ShadowMask` 选择能投影的层，独立于相机可见层。实例和材质覆盖沿用场景解析结果。地形通过 `FShadowHeights` 提供匹配版本的高度图第零级红通道，按行连续存储，带整张图集实际宽高。缺失、重复或范围错误均拒绝，不能从 GPU 临时读回。骨骼采用当前帧骨矩阵，样条使用当前曲线与滚转。刚体和样条使用与主绘制相同的位置量化域。
- 两条路径均跳过半透明。遮罩使用半精度 UV、`UVScaleOffset`、基色 alpha、颜色透明度与裁剪阈值。未绑定贴图且未配置覆盖率程序时，按颜色透明度判定整段去留。有贴图时，CSM 用 `LinearClamp`。要匹配其边界，VSM 注册同一贴图时显式传 `ERHISamplerType::LinearClamp`，由注册者保证槽对应的采样器和图像正确。CSM 的基础遮罩不要求注册槽。
- 资产、姿态、蒙版内容、可投影集合、变换或相对原点变化时重建受影响的包。适配器按实例展开并保留全部投影层级，两种布局各自占用设备内存。只移动相机或光线时复用几何。应由管线持有 `Scene` 及所选投影包，替换后旧包保活到最后一张使用它的图退休。首次导入通过 RDG 复制到设备本地，声明、准入或录制失败后可以重试。

### 与主绘制共享材质轮廓

含世界位置偏移的场景在建立空间索引前，按完整材质表的顺序填写 `FSceneInput::MaterialDisplacements`。没有位移的场景可省略整个数组。VSM 还会按照每个簇的实际顶点和对应材质的最大位移，为投影另算保守范围。

对使用世界位置偏移或覆盖率程序的材质，在初始化时从完整材质表提取 [FMaterialSilhouettes](../../Material/Public/Material/SurfaceProgram.h)。使用下面的构造方式替换前面示例的 CSM 实例，并在 VSM 提供方创建前填写同一份配置。

```cpp
const auto Programs = GD::CollectSilhouettes(Surfaces);
if (!Programs.IsValid()) return false;
FShadows::TProducer<FCascades> Cascaded{Programs};
Maho::VirtualShadow::FLiveConfig PageConfig{};
PageConfig.Silhouettes = Programs;
auto PageMap = Maho::VirtualShadow::CreateLive(Context, PageConfig, Error);
if (!PageMap) return false;
```

挂载时编译，动态绘制使用从 1 开始的程序编号，0 保留原有静态行为。两种适配器用相同的材质顺序生成投影包。带程序的几何要求表内容及顺序与对应生产者一致，误配时中止声明。空表跳过动态程序的编译。静态 CSM 最少需要 8 字节推送常量，启用动态轮廓的实例需要 36 字节。项目独立使用 CSM 时可直接传入程序表，无需 Material 服务。

将主绘制所用的同一个有限时间值写入 `FShadowView::MaterialTime`。世界位置偏移在骨骼、样条、地形及世界变换之后计算，输入相对世界位置和原始 UV0。位移和覆盖率还能读附加顶点语义、冻结的材质数值和显式 LOD 纹理。两条路径共享字段布局。仅在需要附加纹理时为 CSM 的轮廓程序申请 Bindless，项目须在对应绘制前登记纹理并提供图内读依赖。覆盖率程序接收原始 UV0 和颜色透明度乘基础贴图 alpha 的结果，允许从常量零恢复覆盖。只有基础遮罩自动应用 `UVScaleOffset`。只变化时间时复用投影包并保留它的缓存版本，VSM 自动更新动画涉及的页。更换程序需重建对应投影包与生产者。

位移和覆盖率共享 `GetUV(i)`、`GetColor(i)`、`GetData(i)`、`GetValue(i)` 和 `SampleLevel(i, uv, lod)`。编号在材质代码中给出。附加 UV 和用户数据缺省为零，顶点色缺省为白。常量取自 `FSurface::Values`，纹理使用 `FSurface::Samples` 的已注册槽。所需的纹理、槽和常量缺失时拒绝构建，设备不能进行 Bindless 采样时拒绝挂载。改变这些输入时应发布新包，旧的数据、纹理和注册保持到相关提交退休。

[FSilhouetteLayout](Public/ShadowRenderFeature/SilhouetteInputs.h) 从同一份程序表提取所需顶点通道。UV0 随基础顶点传输。其余通道按 UV、颜色、自定义数据的顺序排列，每类内部按编号升序去重。仅访问 UV37 时，每顶点只增加两个浮点数。只有覆盖率程序用到的通道进入插值，每两个 UV 共用一个四元组。材质行依次保存纹理槽和四元浮点常量，各自按程序表中最大的访问编号加一确定长度。扩展通道仅为程序化顶点分配位置。适配器把这些顶点排在前面，静态投影仍使用普通顶点和索引。CSM 的 `ProgramInputs` 先放 `ProgramVertexCount` 个顶点行，再放材质行，由 `FCascadeDraw::InputRow` 选择。VSM 的存储顺序见[虚拟阴影页](../../VirtualShadowMap/README.md)。

**使用边界。** 轮廓程序必须与视图无关，纹理采样显式给定 LOD。程序需要满足目标设备的插值和存储缓冲预算。位移逐轴限制在 `±MaxDisplacement`，有位移代码时必须提供有限正上限。遮罩通过 `alpha >= AlphaCutoff` 时才写深度。不透明行不能指定覆盖率程序。预建图集直接消费提供的数据，应用自行保证其时间和内容有效。

## 按视图交接

下例在项目输入 Feature 的 `OnRecord` 中给主视图准备实时 VSM，给第一张捕获准备实时 CSM，第二张捕获保持无阴影。`MainView` 和 `CaptureView` 为 [FShadowView](Public/ShadowRenderFeature/ShadowView.h)，各自传入反向 Z 视投影、相对相机位置、光线传播方向。若使用 `GPUDriven::FView::Sun`，取其前三项的负值。`PageMap` 是主视图独享的 `ILiveShadowMap`。`FCascades` 与 `FVirtual` 沿用前面示例的 Traits。

```cpp
auto& Graph = Context.Builder;
auto& Board = *Context.Blackboard;
const std::array Distances{24.f, 120.f};
const auto* Main = FVirtual::Prepare(Graph, MainView, *Virtual, *PageMap);
const auto* Capture = FCascades::Prepare(Graph, CaptureView, *Cascaded, {Distances, 40.f});
if (!Main || !Capture) return Context.RequestAbort();

using FCaptureRequests = std::array<const Sh::FCSMRequest*, 2>;
const auto* Requests = Graph.AllocObject<FCaptureRequests>(FCaptureRequests{Capture, nullptr});
if (!Requests) return Context.RequestAbort();
Board.Emplace<Sh::TShadowRequests<FVirtual>>().Main = Main;
Board.Emplace<Sh::TShadowRequests<FCascades>>().Captures = *Requests;
```

两种 `Prepare` 都将请求留在本图。传入的相机、距离数组等只借用到函数返回。请求指针不可跨图保存，CSM 已选 LOD 的请求也不能换贴图分辨率。返回空指针或抛出异常时中止声明。每次成功调度后在驱动线程、下次声明之前，把同一份 `FRDGExecution` 分别交给 `Cascaded->Observe`、`Virtual->Observe` 和 `PageMap->Observe`。按每张图实际使用的资源通知，包括待提交的执行凭证。处理页缓存确认结果，并按框架契约检查最终提交状态。不要保留请求指针来做提交确认。

默认 `CreateVirtualCasters` 为每个不可变包分配独立的缓存版本。重复使用同一包保留版本，换包即使 Gameplay 版本相同也重画。每个页提供方在其整个生命周期内使用同一个版本来源。手工管理局部失效时独立使用 `FLiveVSM` 和自己的版本，提交新旧世界边界。自定义几何的 `CacheRevision()` 默认为 0，表示不跨图复用页内容。

- `FShadows::Read(Board, Views)` 取得只读的 `const FShadows::FViews*`，第一次读取即封闭发布，后续消费者可重复读取。成功且为空表示本图没有阴影生产者。管线错配即使阴影可选也要中止本图。自定义生产者可用 `FShadows::Publish(Context, std::move(Packet), ViewIndex, CaptureCount)` 直接发布已绑定的输出。
- `Views->Find(0)` 对应主视图，`Find(1+i)` 对应第 i 个捕获。非空捕获请求数组与 `FRenderViews::Captures` 逐项对应，含纯深度占位。先检查 `MatchesViews` 和采样数据的 `IsValidFor`。重复写入、向纯深度视图发布、跨图复用和所需采样缺失均应中止本图。`FLighting::bRequireShadows` 可逐视图要求阴影。
- [采样协议](Public/ShadowRenderFeature/Sampling.h) 规定每个策略提供 `FParameters`、`GetParameters()`、`Source()`、静态 `Requirements`、图归属和局部光投影验证。源码在挂载时取得，应是稳定、非空、以空字符结尾的 GLSL 字符串。光照模板只嵌入所选策略的参数块，并将对应函数源码接入该变体。`SampleDirectionalShadow(world, unitNormal, pixel)` 和 `SampleLocalShadow(projection, world, pixel)` 返回 0 到 1 的可见度。局部光非零投影必须匹配类型、位置和半径。光照负责接收面响应和颜色，RDG 根据本次绑定推导真实依赖。
- [最小光照宿主](../../../../Tests/Integration/LightingPolicyTests.cpp) 用项目自己的常量缓冲实现了第四种测试组合，不需要在公共头或光照代码添加算法枚举。

## 后端约定

**[CSM](Public/ShadowRenderFeature/CSM.h)** 使用相对于视图原点的列主序世界到光源裁剪矩阵，深度为正向 [0,1]。项目给定 1 至 4 个沿相机视轴递增的最远距离和向光源侧的额外覆盖距离。`Prepare` 按 Traits 的块大小调用 [BuildCascadeProjections](Public/ShadowRenderFeature/CascadeProjection.h)，使投影中心对齐到整纹素。独立调用投影函数时也支持正向 Z、正交、非对称透视和无限远，斜近裁面不支持。采样按覆盖选择首个有效投影，九点 PCF 限制在该级内部。

- 实时绘制传 [FCascadeGeometry](Public/ShadowRenderFeature/CascadeDepth.h)。每个顶点为相对位置和 UV，索引为 32 位绝对索引。静态区间无贴图时直接写深度，带遮罩时使用变换后的 UV。动态区间传原始 UV0、`Program` 和可选的贴图及其变换。`Levels` 的第 i 位控制该段能否绘入第 i 级，默认覆盖全部级。适配器按光源投影的世界纹素大小选择每一级的 LOD，仅合并选择结果、遮罩和绘制状态一致的连续区间。空几何明确清为全亮。`FCascadeDepthPasses` 也能独立生成 D32 图集。
- 单级、双级、三至四级实时图集分别为 1×1、2×1、2×2 个方形块。`TileResolution` 是每块边长。直接绑定独立实时图集时传 `ECascadePacking::Compact`。`Geometry` 为空时使用已有的 2×2 方形图集，填写外部 `Texture` 和真实描述，或本图的 `GraphTexture`。两种资源来源互斥。支持单采样 D32 和 R32 浮点深度。

**[VSM](Public/ShadowRenderFeature/VSM.h)** 每个视图只提供 `Prebuilt` 或 `Live` 之一。实时请求使用与场景深度匹配的相机和视投影。`Direction` 表示光线传播方向。可选 [默认虚拟页提供方](../../VirtualShadowMap/README.md) 和 [GPU Driven 几何适配器](../GeometryRenderFeature/Public/GPUDriven/ShadowCasters.h)，分别链接 `Maho::VirtualShadowMap` 与 `Maho::GPUDrivenShadowCasters`。

- 同一张图的各视图必须使用各自的 `ILiveShadowMap`，可以共用 `IVirtualCasters`。同一设备与 RDG 实例内按图复用导入结果。在驱动线程上，取得有效执行凭证后、下次声明前，对所有相关视图连续调用 `FLiveVSM::Observe`。即使提交仍在进行也要转交凭证。共享投影几何每图只收到一次通知。缓存是否可复用由页提供方确认。`FVSMFeedback` 只供图内诊断，正常路径不读回、不等待。
- 投影内容改变时递增版本或提交新旧边界。设备丢失时通知独立提供方，重建设备或 RDG 实例时重新创建投影提供方。正常退出先排空，再释放提供方、资源和服务借用。

## 验证场景

- [同快照混合测试](../../../../Tests/Integration/GPUDrivenShadowAdapterTests.h) 同时绘制主视图 VSM、实时 CSM 捕获和无阴影参考捕获。使用 UV12、UV37、第 5 套顶点色、用户数据、常量和第 3 个采样槽控制位移和覆盖率。固定投影包，按时间平移遮罩、完全消隐，再从无基础贴图的低透明度行恢复覆盖。像素与页反馈分开断言。另用一对共享基础网格、声明顺序与上传顺序相反的实例验证动态顶点前缀。静态和动画各预热 144 图，再连续提交 96 图，检查批内零阻塞上传、零回读和零资源创建销毁。计时包含三个视图及队列尾部的提交等待。
- [投影包测试](../../../../Tests/Integration/GPUDrivenShadowSceneTests.h) 验证全套网格代理与 LOD，对 8192 个实例和 24576 个簇分别生成静态及位移投影包。相同程序仍应合并为两个 CSM 绘制区间，动态簇合并后的失效范围须覆盖声明的最大位移。
- [独立 CSM 测试](../../../../Tests/Integration/ShadowFeatureTests.cpp) 使用无窗口移动档位，在没有 Bindless 时同时读取 UV0、UV65534 和材质常量，拒绝缺失的存储缓冲及越界材质行。检查预建和实时图集、遮罩、失败恢复、批次压力与推送常量边界。保持同一程序编号，轮流挂载只改变位置和只改变覆盖率的程序并核对相反的像素结果，拒绝错误程序表及越界编号。
- [混合视图测试](../../../../Tests/Integration/GPUDrivenLightingTests.h) 验证同图交换两个后端后的 HDR 读回。[实时 VSM 测试](../../../../Tests/Integration/GPUDrivenLiveShadowTests.h) 覆盖共享几何、独立缓存和压力下的页面有效性。运行结果见 [Graphics 验收](../../../../Docs/GraphicsAcceptance.md)。
