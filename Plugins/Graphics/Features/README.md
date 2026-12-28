# 用 Traits 组装渲染管线

一列是一组经过集成测试的选择。一行描述一项职责。一个实现可以在同一个 Pass 完成多项职责，也可以跨多个 Pass 工作。表中“可选”表示项目可以在构建时省略或加入，已选择的实现仍须满足依赖和设备要求。

| Feature | 2D | 移动端 3D | PC Forward | PC GPU Driven |
| --- | --- | --- | --- | --- |
| Visibility | CPU | CPU | GPU | GPU BVH |
| Geometry | — | Traditional | Instanced | NanoMesh |
| Sprite | Batch | 可选 | 可选 | 可选 |
| HZB | — | 可选 | 可选 | Compute |
| Shadow | 可选 | CSM | CSM | VSM |
| LightCulling | — | 简单筛选 | Clustered | MegaLights |
| Lighting | Unlit | Forward | Forward+ | Deferred |
| GI | — | Baked | Baked | SurfaceCache |
| Translucency | Alpha | Alpha | Alpha | OIT |
| PostProcess | 轻量 | Mobile | Desktop | Desktop |
| UI | 共用 | 共用 | 共用 | 共用 |
| Output | 共用 | 共用 | 共用 | 共用 |

[美术材质](../../../Docs/ArtMaterials.md) 说明四条管线如何共享表面声明和按需装配的输入。[时域重建](TemporalRenderFeature/README.md) 是可选的 HDR 阶段，在常规后处理前运行。需要相机历史、投影、单采样深度和对应的硬件能力。纯画布没有深度时不加入。GPU Driven 的物体速度由几何特化提供。其他路径按输入契约提供速度或只补偿相机运动。

## 每列对应的实际路径

- **2D** 用 `ERenderProfile::Canvas2D`。[Sprite](SpriteRenderFeature/README.md) 在 CPU 剔除旋转矩形，合批绘制双图集，按输入顺序做预乘 Alpha 混合。场景线性画布接轻量后处理。显示线性画布可以直接交给 UI。选用 `FPlaneCSMTraits` 时用平面接收方向光阴影。见 [SpritePipelineTests](../../../Tests/Integration/SpritePipelineTests.cpp)。
- **移动端 3D** 用 `ERenderProfile::MobileForward3D` 和 [Forward::TMobileTraits](ForwardRenderFeature/README.md)。CPU 剔除实例并筛选最多 32 盏可见点光，按实例直接绘制。**PC Forward** 用 `ERenderProfile::DesktopForward3D` 和 `Forward::TForwardPlusTraits`。GPU 压紧可见实例、按 Section 间接绘制，用 16 × 9 × 24 个簇筛选最多 128 盏点光。两条路径都用顶点烘焙辐照度、方向光 CSM 和按深度排序的透明 Section。每图一个前向主视图。见 [ForwardPipelineTests](../../../Tests/Integration/ForwardPipelineTests.cpp) 和 [ForwardOverlayPipelineTests](../../../Tests/Integration/ForwardOverlayPipelineTests.cpp)。可选的 [深度导出](ForwardRenderFeature/Public/ForwardRenderFeature/ForwardHZB.h) 复用同一份 [HZB 计算实现](HZBRenderFeature/Public/HZBRenderFeature/HZBRenderFeature.h)，项目或后续 Feature 负责消费金字塔。
- **PC GPU Driven** 用 `ERenderProfile::GPUDriven`。从[驻留几何](GeometryRenderFeature/README.md)交接到可见性、材质解析、HZB 和复测。再分别装配[阴影](ShadowRenderFeature/README.md)、间接光、局部光、延迟着色和透明。加权 OIT 累积加权颜色和光学深度，再合成到场景颜色。它免去 CPU 透明排序，重叠颜色是近似值。需要按顺序混合时应同时选择 Alpha 材质和对应的消费者。见 [GPUDrivenMatrixTests](../../../Tests/Integration/GPUDrivenMatrixTests.h) 和 [GPUDrivenOITTests](../../../Tests/Integration/GPUDrivenOITTests.h)。
- **共同输出** 由 [PostProcess](PostProcessRenderFeature/README.md) 生成 `DisplayColor`，再由[屏幕 UI](UIRenderFeature/Public/UIRenderFeature/UIRenderFeature.h) 叠加，最终由 [Output](OutputRenderFeature/README.md) 编码到离屏纹理或窗口。场景精灵使用 `Sprite::FSceneOverlayTraits`，在透明之后、后处理之前加载 `SceneColor`。纯界面可单独装配 `FUICanvasTraits` 和输出。

## 由框架装配

项目决定要编译哪些特化。[TRenderFramework](../RenderFramework/README.md) 按 Traits 检查类型、声明顺序和硬件需求。下面对应 PC GPU Driven 整图测试的绘制部分。假设宿主已经持有材料行表 `Surfaces`、选好设备策略、配置好服务并准备提供各视图输入。

```cpp
using namespace Maho;
using namespace Maho::GPUDriven;
using FShadows = Shadow::TShadowPipeline<Shadow::FVSMSampling>;
using FTransparency = Translucency::FWeightedOITTraits;
using FIndirect = TIndirectTraits<true>;
using FLocal = TLightCullingTraits<false, true>;
using FDeferred = TDeferredLightingTraits<FLocal, FShadows, FIndirect>;
static_assert(FDeferred::ResolveVariantCount == 12);

TGeometryRenderFeature<TGeometryTraits<FTransparency>> Geometry(Surfaces);
TVisibilityRenderFeature<TVisibilityTraits<true, true, true>> Visibility;
TMaterialResolveRenderFeature<decltype(Geometry), decltype(Visibility)> Raster;
HZB::THZBRenderFeature<HZB::FComputeTraits> Pyramid;
TGraphRenderFeature<FRetestTraits> Retest;
FShadows::TProducer<Shadow::FVSMTraits> Shadows;
TGIRenderFeature<FIndirect> GI;
TLightCullingRenderFeature<FLocal> Lights;
TLightingRenderFeature<FDeferred> Lighting;
Translucency::TRenderFeature<FTransparency> Transparent;
Sprite::TSpriteRenderFeature<Sprite::FSceneOverlayTraits> Sprites;
TPostProcessRenderFeature<FDesktopPostProcessTraits> Post;
TUIRenderFeature<FUIRenderTraits> UI;
TOutputRenderFeature<FOutputTraits> Output;
TRenderFrameworkWithPolicy<FProjectPolicy> Renderer;
if (!Renderer.AssemblePipeline(Geometry, Visibility, Raster, Pyramid, Retest,
        Shadows, GI, Lights, Lighting, Transparent, Sprites, Post, UI, Output))
    return false;
if (!Renderer.Initialize(Pool, std::move(Desc))) return false;
```

这些对象由宿主持有，直到框架关闭。`FProjectPolicy` 负责项目的表面与设备策略，项目通过声明前钩子或单独的输入提供方发布本图请求。驱动线程推进材质编译，检查程序就绪，再调用 `RenderFrame`。提交后的几何驻留和 VSM 确认见[几何寿命](GeometryRenderFeature/README.md)。示例仅展示装配，完整的输入准备、提交、结果读取和逆序释放见整图测试。

GPU Driven 的 `TGeometryTraits` 用第二个参数 `Resolve` 选择是否编入可见性缓冲解析，默认开启。`TVisibilityTraits` 的三个参数依次选择 BVH、NanoMesh 和历史遮挡。`TMaterialResolveRenderFeature` 从这两个生产者的类型推导解析与历史模式。两种模式可以独立开关，开启历史遮挡时必须同时装配 HZB 和复测。关闭时省去这两个阶段。框架会拒绝复用模式不符的 Raster 实例。

[光源筛选](LightCullingRenderFeature/Public/LightCullingRenderFeature/LightCullingRenderFeature.h)的前两个参数依次启用分簇和 MegaLights。两者都启用时按视图分流。两者都关闭时只接受无局部光的视图，仍可提取场景方向光。分簇只需 `FView` 和可选的 `FCaptures`。GI 独立读取同一组视图，准备天空与卡片。仅 MegaLights 的候选评估还会读取反向深度、GBuffer 和材质模型。按捕获索引保留空槽，禁止将本图的表或采样结果传给下一张图。

[延迟光照](LightingRenderFeature/Public/LightingRenderFeature/LightingRenderFeature.h)接收局部光列表、阴影采样策略和 GI 输出类型，检查必需阴影和局部光投影，再绑定当前图的表面、天空与卡片。启用 MegaLights 时从其 Traits 推导着色模型，并验证采样后附件没有变化。仅分簇时可以给光照的第 4 个模板参数指定自定义模型，分簇类型保持不变。[独立测试](../../../Tests/Integration/ClusteredLightTests.cpp)在无 GI、阴影、材质服务和光照消费者的管线中比较整个分簇缓冲区。

CPU 侧实例和材质输入由项目或者现有快照适配器准备。两条前向路径使用 [Forward::FView](ForwardRenderFeature/Public/ForwardRenderFeature/ForwardScene.h)，无需为不同设备改 Gameplay 的组件和快照。

验收场景的分辨率、样本、运行平台和限制见[验收记录](../../../Docs/GraphicsAcceptance.md)。
