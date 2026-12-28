# 前向渲染

[ForwardScene.h](Public/ForwardRenderFeature/ForwardScene.h) 定义网格、实例和视图输入。[ForwardRenderFeature.h](Public/ForwardRenderFeature/ForwardRenderFeature.h) 用类型组合可见性、灯光、着色和透明阶段。项目自行选择组合并通过 `TRenderFramework::AssemblePipeline` 装配。

| 环节 | `TMobileTraits<>` | `TForwardPlusTraits<>` |
|---|---|---|
| 可见性与几何 | CPU 做球体与视锥测试，只上传可见实例，每实例直接索引绘制 | GPU 做视锥测试并压紧可见行号，不透明物每个使用的 Section 一条间接命令 |
| 点光源 | CPU 剔除视锥外的光源，最多保留 32 盏 | GPU 在剪裁空间按 16 × 9 × 24 分簇，每簇 4 个掩码字，输入最多 128 盏 |
| 间接光与材质 | 插值顶点烘焙漫反射辐照度，按实例读取基础色、发光、金属度和粗糙度 | 相同 |
| 透明 | 按变换后的 Section 包围盒中心由远至近排序，直接绘制 | CPU 同样排序，每个透明实例一条间接命令，GPU 剔除后保留顺序 |

超过灯光容量或设备上限时拒绝该图。Alpha 使用直通颜色和只读深度，深度相等时按输入顺序，切穿彼此的面可能出现排序误差。两条路径都输出单采样线性 HDR `SceneColor` 和反向深度 `SceneDepth`，颜色为 RGBA16F，深度为 D32。每张图绘制一个前向视图。

## 实例参与条件

`FView::bCapture` 默认为假，按 `FObject::Intent` 的 `MainView` 位筛选。单独绘制捕获图时设为真，改用 `Capture` 位。两种用途都要求实例与视图的 `VisibilityMask` 有交集，默认全层可见。非法意图位或无效实例会使图失败，即使该实例不参与当前视图。两条路径都先筛选再组批、排序和上传。Forward+ 将筛选后的候选交给 GPU 做视锥测试。

- 关闭 `ReceiveShadow` 会跳过该实例的方向光阴影采样，保留点光源、烘焙间接光和自发光。已装配的 CSM 仍须提交有效请求。
- 关闭 `VertexDisplacement` 后跳过该实例的顶点位移，剔除半径也去掉位移扩张，保留独立的覆盖率程序。两个开关复用实例行中的命令字，行宽仍为 112 字节，混合实例无需额外管线或拆批。
- 项目准备实时 CSM 投影几何时，按 `CastShadow` 独立筛选，把同一份 `VertexDisplacement` 传给 `FCascadeDraw::bVertexDisplacement`。主视图看不见的物体仍可投影。`ContributeGI` 由间接光生产方消费，前向材质只读取烘焙结果。

## 组装示例

链接 `Maho::ForwardRenderFeature`。下例另选用 `Maho::CascadedShadowBackend`、后处理、UI 和输出。宿主按需启用 ShaderCompiler、RDG 和 RHI，基本前向链路可在未装载 Material 的程序里运行。Feature 实例须活到框架关闭，驱动线程串行调用。

```cpp
using FCascades = Shadow::TCSMTraits<2, 128>;
using FShadows = Shadow::TShadowPipeline<FCascades::FSamplingPolicy>;
using FPath = Forward::TForwardPipeline<Forward::TMobileTraits<>, FShadows>;

FPath::FVisibility Visibility(std::move(Meshes));
FPath::FLightCulling Lights;
FShadows::TProducer<FCascades> Shadows;
FPath::FLighting Lighting;
FPath::FTranslucency Alpha;
TPostProcessRenderFeature<FMobilePostProcessTraits> Post(FMobilePostProcessConfig{});
TUIRenderFeature<FUIRenderTraits> UI;
TOutputRenderFeature<FOutputTraits> Output;
TRenderFrameworkWithPolicy<FProjectPolicy> Renderer;
if (!Renderer.AssemblePipeline(Visibility, Lights, Shadows, Lighting, Alpha, Post, UI, Output))
    return false;
if (!Renderer.Initialize(Pool, std::move(Desc)))
    return false;
```

PC 组合使用 `TForwardPlusTraits<>` 和 `FDesktopPostProcessTraits`，在策略中启用间接多绘制。若无需阴影，可省略 `TForwardPipeline` 的第二个模板实参和阴影生产者。指定了 CSM 就必须提交有效的主视图阴影请求。

- 项目在录图前发布 `Forward::FView` 和选用的 `Shadow::TShadowRequests<FCascades>`。矩阵按列存放，NDC 深度在 [0, 1] 之间。网格、点光源与投影使用同一个相对世界原点，`Forward` 指向视野前方，`SunDirection` 指向光源。
- `FMeshes` 在挂载时检查并写入只读顶点、索引缓冲。每条 `FObject` 引用一个 Section，使用单位四元数与正的均匀缩放。视图中的跨度只需在声明期保持有效。绘制回调读取图持有的只读快照。
- 可替换 `TMobileTraits` 或 `TForwardPlusTraits` 的可见性、光源筛选和间接光实现。着色器片段在挂载时生成，选用的 C++ 类型须对应稳定的着色器源码。替换后端要遵守相同的资源寿命和错误处理约定。
- HZB 为选装项。链接 `Maho::ForwardHZB`，加入 [FExportDepth 和 FBuildHZB](Public/ForwardRenderFeature/ForwardHZB.h)，按 `HZB::FHistory::Describe` 创建并发布 `Forward::FHZBTarget`。金字塔来自本图不透明深度，按需交给消费者。历史轮换和后续遮挡算法由项目选择。叠加精灵可挂载 `Sprite::TSpriteRenderFeature<Sprite::FSceneOverlayTraits>`，另启用 Material。两个附加功能均不进入默认组合。

## 可选材质图集

移动端与 PC 都可通过第四个 Traits 参数提供静态只读材质程序表，通过第五个参数选择图集。默认组合保持 44 字节顶点和 112 字节实例，不需要额外通道、裁剪阈值缓冲、图集或采样器。下例在移动档启用图集、附加纹理、顶点通道和实时轮廓。图集版同样无需 Bindless 或 Material 服务。

```cpp
struct FPaint : Forward::FDefaultSurfaces
{
    static constexpr bool bVertexChannels = true;
    static constexpr bool bMasked = true;
    static constexpr unsigned TextureCount = 1;
    static inline const std::array<FMaterialSurfaceProgram,1> Programs{{
        {"surf.BaseColor *= SampleGrad(0,GetUV(1),GetUVDx(1),GetUVDy(1)).rgb * GetColor(0).rgb;",
         {"offset.x = 0.03*uv0.y*sin(time+world.x);", "alpha *= step(0.2,uv0.y);", .03f}, 1}
    }};
};
using FProfile = Forward::TMobileTraits<Forward::FCPUVisibility, Forward::FSimpleLights,
    Forward::FBakedGI, FPaint, Forward::FAtlasMaps>;
using FAtlasPath = Forward::TForwardPipeline<FProfile, FShadows>;

Object.Program = 1;
Object.AlphaCutoff = .5f;
Object.AtlasRegion = 1;
// 在主视图声明时传入同一张图的纹理。Regions 须保持到声明结束。
static constexpr std::array<Forward::FAtlasRegion,2> Regions{{
    {0,0,512,512}, {512,0,512,512}
}};
Context.Blackboard->Emplace<Forward::FMaterialAtlas>(
    Forward::FMaterialAtlas{Albedo, ORM, Normal, Emission, Regions});
Context.Blackboard->Emplace<Forward::FMaterialTextures>().Images.push_back(DetailTexture);
View.Time = FrozenTime;
```

- 四张 RDG 纹理共享宽高、mip 数量与矩形布局。输入为单采样二维 RGBA8 UNorm 或 RGBA16F 线性图，基础色和发光图还支持 RGBA8 sRGB。所有槽位都要绑定。空白区域由项目提供中性值，例如白色乘数或朝向正 Z 的切线空间法线。
- `FMeshes::Tangents` 与顶点一一对应，xyz 是与法线正交的局部单位切线，w 取正负 1 表示手性。带图集时额外绑定每顶点 16 字节的切线流。实例旋转作用于切线和法线。
- `FObject::AtlasRegion` 为从 0 开始的区域号，最多 32768 个区域。矩形以基准层像素表示，整张图的宽高和每个矩形的坐标、尺寸须对齐到最粗 mip 的网格。每个 mip 都要按区域独立生成，最小区域在最粗层至少占一个像素。着色器先应用区域的 `UVScaleOffset`，由变换后的局部 UV 梯度和区域尺寸计算 LOD，再按较粗采样层缩进半个纹素并钳制坐标，避免相邻区域渗色。
- 基础色和发光分别与实例颜色相乘。ORM 各通道依次控制环境光遮蔽、粗糙度和金属度。表面程序随后通过通用 `FMaterialSurfaceProgram` 约定修改材质，可读原始 `mp.UV0`、变换后的 `uv`、`dx`、`dy` 以及两组实例常量。`Program=0` 使用现有结果，1 至 65535 选择表中的对应程序。透明度独立保留。
- `TextureCount` 取程序表中声明的最大附加纹理数。总量受目标设备和本 Pass 的采样槽预算限制。启用后在当图发布 `FMaterialTextures`，只绑定声明的通道。用 `SampleGrad(index,uv,dx,dy)`、`SampleLevel(index,uv,lod)` 显式传入采样坐标和梯度或 mip。使用图集时，附加纹理必须与基础图集共享尺寸、mip 和区域布局。坐标为区域内局部值。无图集时按整张纹理采样，各图尺寸独立。支持 RGBA8 sRGB、RGBA8 UNorm、RGBA16F，采用线性过滤与边缘钳制。
- 开启 `bVertexChannels` 时，按顶点范围把 `FVertexChannel` 列表写入 `FMeshes::Channels`。用 `GetUV`、`GetUVDx`、`GetUVDy`、`GetColor`、`GetData` 取得使用的通道。每个对象在 `FObject::Values` 中提供对应的 `GetValue` 输入。位移、遮罩和表面共用同一对象行。可用[公共材质编译前端](../../../../Docs/ArtMaterials.md)生成程序并检查字段槽位。多个程序共用一份图集时，应按各自槽位约定排布纹理。

## 轮廓、深度与阴影

- 当前图的 `FView::Time` 由项目冻结。可见性与光照组合使用同一份程序表，禁止交叉装配。CPU 和 GPU 可见性均按 `MaxDisplacement` 的每轴世界空间上限扩大球形包围体。按实例变换得到世界位置后，在顶点阶段执行 `WorldPositionOffset`。透明排序仍依据变换后的原始 Section 中心，无法准确排序任意交错的变形表面。
- `Coverage` 接收实例和基础纹理的 alpha 乘积、原始 `uv0` 与时间 `time`。选择裁剪或透明混合时可修改 `alpha`。表面着色程序不能覆盖轮廓。声明 `bMasked` 后每个上传的实例额外提供一个 4 字节阈值。`AlphaCutoff` 在 [0,1] 时启用裁剪，等于阈值的片元保留并写入深度。`AlphaBlend` 与裁剪互斥。`AlphaCutoff = -1` 关闭裁剪，此时实例透明度小于 1 或 `AlphaBlend` 为真时使用直通透明合成和只读深度。带动态覆盖率的材质必须选择裁剪或透明混合。
- 配置实时 CSM 时，将 `Forward::MakeSilhouettes<FPaint>()` 返回的表传入阴影生产者，并按 [CSM 输入协议](../ShadowRenderFeature/Public/ShadowRenderFeature/CascadeDepth.h) 提供对应的 `FCascadeGeometry::Silhouettes`。动态投影绘制使用 `Table.Find(FPaint::Programs[Object.Program-1].Silhouette)` 选择轮廓，顶点提供原始 UV0。`FCSMRequest::MaterialTime` 须与主视图相同。投影的变换、基础遮罩、透明度和阈值由同一份输入准备。使用分块图集时，投影方仍须明确提供匹配的遮罩与 UV 变换。每个实例的投影几何由项目组装。Forward 当前没有单独的速度附件。

## 验收

默认材质的两组计时保持画面和输入数量不变。`eligible=2048` 让全部实例参加视锥测试，`eligible=1024` 在测试前用视图用途和可见层各排除 512 个视锥外实例。另对插入隐藏实例的场景读回间接命令，核对移动端和桌面端分别只上传 4 行和 6 行。

- [Graphics.ForwardPipeline](../../../../Tests/Integration/ForwardPipelineTests.cpp) 比较阴影、点光源、烘焙间接光、前后遮挡、透明混色、UI 和最终输出的像素，检查间接命令和灯光掩码，覆盖无效输入、项目着色器失败后重试及可选异步计算。
- [ForwardAtlasCases](../../../../Tests/Integration/ForwardAtlasCases.h) 验证两种可见性后端共用同一图集协议。覆盖相邻色块、梯度选择 mip、切线旋转与镜像、ORM、发光、额外纹理、UV1、顶点色、视锥外物体经 WPO 移入视野、初始透明度为零的动态覆盖率、直通透明度及错误恢复。另以单张独立纹理验证无图集输入。逐像素检查后方透明图元仅填补动态裁剪留下的空洞，排除级联边界和 PCF 过滤范围后，再将实际 CSM 阴影与主视图轮廓对照。
- 默认及图集压测使用 320 × 180、2048 个实例、3 个 Section、32 盏点光源，一半实例的原始位置位于视锥外。图集另以 `dynamic=1` 连续改变材质时间，每八个实例覆盖默认材质和七段程序，包含两张附加采样图、顶点色、UV1、WPO 与裁剪。预热 144 张图，连续测量 96 张，检查临时资源创建、销毁、阻塞上传和回读计数。CPU 项统计整个 `RenderFrame` 调用，含槽位复用开销。GPU 项只统计已回收且完整的同图 `Forward.` 计时之和，排除阴影、后处理、UI 和输出。并行 Pass 的区间可能重叠。
- [Graphics.ForwardOverlayPipeline](../../../../Tests/Integration/ForwardOverlayPipelineTests.cpp) 在两档上分别装配 HZB 和场景精灵，读取实际深度层级和叠加后的颜色。以上测试在桌面 GPU 上验证移动档组合时，计时仅代表所用桌面设备。
