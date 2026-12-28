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

在声明钩子中把 `FCanvas::FInput` 放入黑板。精灵数组只借用到声明结束，纹理和材质由后端持有。错误的材质、图集索引、非有限坐标、缺少必要输入或精确管线会取消本图。空画布清底，空叠加不写目标。原始位置在逻辑画布左上角，旋转角度为顺时针弧度。场景精灵使用 `Ctx.TargetExtent` 的内部网格，直接输出显示颜色的画布使用 `Ctx.GetDisplayExtent()`，两者可随动态分辨率分开。`Clear` 使用线性预乘颜色。

## 实例参与条件

画布、叠加和平面请求的 `bCapture` 默认为假，按 `FSprite::Intent` 的 `MainView` 位筛选。独立捕获图设为真，改用 `Capture` 位。该标记只选择本次绘制的内容，保持原有输出和阴影请求位置。实例与请求的 `VisibilityMask` 必须有交集，默认全层可见。意图或层不匹配计入 `FBatchStats::Culled`，不上传实例，也不会打断相邻可见实例的合批。无效意图、材质、图集或坐标仍使图失败。

`FPlaneCSMTraits` 按每个精灵的 `ReceiveShadow` 决定是否采样方向光阴影，保持覆盖率、自发光及叠放顺序。平面特化将开关打包到材质索引最高位，要求索引小于 2³¹，普通和带程序的实例行仍分别为 44 和 80 字节。无光照特化不采样阴影。精灵不生产投影、间接光或材质顶点位移。这些条件只作用于精灵，UI 有独立的输入与绘制阶段。

## 可选表面程序

普通画布、场景叠加和 CSM 平面都可以通过 Traits 选择一组可信的 [Material 表面函数](../../Material/Public/Material/SurfaceProgram.h)。不同程序共享一个材质主实例、同一个 GPU 管线布局和已有图集合批规则。项目在构建时提供程序集。每个精灵独立指定程序编号和两个四分量向量。在材质行和图集均相同的情况下，改变程序也无需拆 Draw。

```cpp
struct FPalette
{
    static constexpr std::array<std::string_view, 1> Programs{
        R"glsl(
            surf.BaseColor *= custom0.rgb;
            ao = custom0.a;
            surf.Emissive = custom1.rgb;
        )glsl"};
};
using FCanvas = Sprite::TSpriteRenderFeature<Sprite::TCanvasTraits<FSceneColor, FPalette>>;
using FOverlay = Sprite::TSpriteRenderFeature<Sprite::TSceneOverlayTraits<FPalette>>;
using FPlane = Sprite::TSpriteRenderFeature<Sprite::TPlaneCSMTraits<FPalette>>;

const auto* Item = Ctx.Builder.AllocObject<Sprite::FProgramSprite>(Sprite::FProgramSprite{
    Sprite::FSprite{Material, {0, 0, 64, 64}}, 1, {1.f, .6f, .4f, 1.f}, {0.f, 0.f, .1f, 0.f}});
if (!Item) return Ctx.RequestAbort();
Ctx.Blackboard->Emplace<FCanvas::FInput>(FCanvas::FInput{{Item, 1}});
```

上例 `Item` 由本图持有。外部数组须由宿主保留到本图声明结束。不要传递在前置回调结束时就会析构的栈变量。使用 `FPlane` 时还要在 `FPlane::FInput` 中指定接收平面并装配对应的 CSM 生产者。

- `Program` 从 1 开始，按 `Programs` 下标加一选取。0 使用原双图集交叉淡化与 Tint，要求自定义向量全零。非有限输入、程序越界、过期材质句柄会拒绝整张图，包括已裁掉的精灵。
- 两张图集先按预乘方式交叉淡化。表面函数读取直通颜色、UV、显式梯度、`mp` 和两个向量。普通画布的 `mp.WorldPos` 为像素中心，Z 为零。CSM 的位置和法线来自接收平面。结果按 `BaseColor × ao × 可见度 + Emissive` 计算线性光，再乘回原始覆盖率。透明区域不会因自发光变成不透明。
- 覆盖由原图集和 Tint 决定。程序禁止改写 Alpha、丢弃像素或绕开公共参数。Unlit 后端不消费法线写入、金属度和粗糙度，使用这些字段会拒绝挂载。可从 `GetBackend().GetAttachError()` 读取被拒绝的程序编号。语法类错误通过 `IMaterialService::GetPermutationState` 取得 `Failed`、`SpriteVariantN` 和对应源码行。着色器函数来自可信项目代码，检查不构成安全沙箱。
- 未声明程序表时继续使用原 `FSprite` 和 44 字节 GPU 记录。带程序的专用编译单元使用 `FProgramSprite` 和 80 字节 GPU 记录。普通精灵仍无需阴影头文件或库。后端也能独立使用，`TBatchBackend<FNoPlane, true>` 与 `TBatchBackend<FReceiverPlane, true>` 在 `Initialize` 时分别接收程序表。

## 可选平面阴影

平面特化链接 `Maho::SpriteCSM`。在同一管线装配 `Sprite::FPlaneCSMTraits::FShadowPipeline::TProducer<T>`。实时深度使用 `T = Shadow::TCSMTraits<1, 64>` 等配置并链接 `Maho::CascadedShadowBackend`，预制深度可选 `Shadow::FPrebuiltCSMTraits`。请求放在 `Shadow::TShadowRequests<T>::Main`，本特化只接受单一主视图。平面原点和每像素步进向量使用与级联投影相同的坐标系，两个向量必须线性独立。遮挡作用于精灵的 RGB，保持覆盖率与背景透射，未提供 CSM 时拒绝本图。普通画布无需链接阴影后端。

[SpritePipelineTests](../../../../Tests/Integration/SpritePipelineTests.cpp) 包含装配、失败重试、双图集、平面阴影、GPU 像素回读、程序切换、参数恢复以及不同可见数量下的资源复用测试。其中编译故障用例会故意在第二个程序中写入未定义标识符，并验证诊断归属及后续恢复。项目侧适配样例见 [Canvas2D](../../../../Samples/GraphicsPC/Canvas2D/Canvas2D.h)。
