# SpriteRenderFeature

[`TSpriteRenderFeature<TTraits>`](Public/SpriteRenderFeature/SpriteRenderFeature.h) 用 CPU 计算旋转后的包围框并剔除视口外精灵。相邻可见精灵的两张图集相同时合并为一次实例化绘制，保留原始透明叠放顺序。片元分别预乘图集纹理的 RGB，按 `Overlay` 混合，再乘实例的 `Tint`，最后用预乘 Alpha 混合到目标。灯光和场景管理均非默认依赖。

## 组合

| 特化 | 本图黑板输入 | 输出 |
|---|---|---|
| `Sprite::TCanvasTraits<FSceneColor>` | `Sprite::TCanvasRequest<FSceneColor>` | 创建场景线性 RGBA16F，交给[后处理](../PostProcessRenderFeature/README.md) |
| `Sprite::TCanvasTraits<FDisplayColor>` | `Sprite::TCanvasRequest<FDisplayColor>` | 创建显示线性 RGBA16F，跳过场景变换 |
| `Sprite::FSceneOverlayTraits` | `Sprite::FSceneOverlayRequest` | 加载主视图的单采样 RGBA16F 场景颜色，在后处理前叠加，保留采集视图 |
| [`Sprite::FPlaneCSMTraits`](Public/SpriteRenderFeature/SpriteCSM.h) | `Sprite::FPlaneRequest` 和 CSM 采样结果 | 以正交平面接收方向光阴影，输出场景颜色 |

```cpp
using FCanvas = Sprite::TSpriteRenderFeature<Sprite::TCanvasTraits<FSceneColor>>;
FCanvas Canvas;
TPostProcessRenderFeature<FLightweightPostProcessTraits> Post;
TUIRenderFeature<FUIRenderTraits> UI;
TOutputRenderFeature<FOutputTraits> Output;
if (!Renderer.AssemblePipeline(Canvas, Post, UI, Output)) return false;
```

使用 `Maho::SpriteRenderFeature` 时，项目选择 Material、ShaderCompiler、RDG、RHI 及必需依赖，在 `Initialize` 前装配，所有对象保留至 `Renderer.Shutdown()` 返回。通过 `Canvas.GetBackend()` 在挂接后上传直通 Alpha、线性 RGBA8 的图集并创建实例。`AddAtlas` 是同步上传，在资源准备期调用。初始编译由驱动线程推进 `PumpAsyncCompilations()`，检查 `IsPermutationReady` 以及诊断。材质实例句柄和图集索引只对本次挂接有效。图间可以通过 Material 接口修改实例参数。

在声明钩子中把 `FCanvas::FInput` 放入黑板。精灵数组只借用到声明结束，纹理和材质由后端持有。错误的材质、图集索引、非有限坐标、缺少必要输入或精确管线会取消本图。空画布清底，空叠加不写目标。原始位置在逻辑画布左上角，旋转角度为顺时针弧度。`Clear` 使用线性预乘颜色。

## 可选平面阴影

平面特化链接 `Maho::SpriteCSM`。在同一管线装配 `Sprite::FPlaneCSMTraits::FShadowPipeline::TProducer<T>`。实时深度使用 `T = Shadow::TCSMTraits<1, 64>` 等配置并链接 `Maho::CascadedShadowBackend`，预制深度可选 `Shadow::FPrebuiltCSMTraits`。请求放在 `Shadow::TShadowRequests<T>::Main`，本特化只接受单一主视图。平面原点和每像素步进向量使用与级联投影相同的坐标系，两个向量必须线性独立。遮挡作用于精灵的 RGB，保持覆盖率与背景透射，未提供 CSM 时拒绝本图。普通画布无需链接阴影后端。

[SpritePipelineTests](../../../../Tests/Integration/SpritePipelineTests.cpp) 包含装配、失败重试、双图集、平面阴影、GPU 像素回读以及不同可见数量下的资源复用测试。项目侧适配样例见 [Canvas2D](../../../../Samples/GraphicsPC/Canvas2D/Canvas2D.h)。
