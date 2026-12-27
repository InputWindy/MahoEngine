# 前向渲染

[ForwardScene.h](Public/ForwardRenderFeature/ForwardScene.h) 定义网格、实例和视图输入。[ForwardRenderFeature.h](Public/ForwardRenderFeature/ForwardRenderFeature.h) 用类型组合可见性、灯光、着色和透明阶段。项目自行选择组合并通过 `TRenderFramework::AssemblePipeline` 装配。

| 环节 | `TMobileTraits<>` | `TForwardPlusTraits<>` |
|---|---|---|
| 可见性与几何 | CPU 做球体与视锥测试，只上传可见实例，每实例直接索引绘制 | GPU 做视锥测试并压紧可见行号，不透明物每个使用的 Section 一条间接命令 |
| 点光源 | CPU 剔除视锥外的光源，最多保留 32 盏 | GPU 在剪裁空间按 16 × 9 × 24 分簇，每簇 4 个掩码字，输入最多 128 盏 |
| 间接光与材质 | 插值顶点烘焙漫反射辐照度，按实例读取基础色、发光、金属度和粗糙度 | 相同 |
| 透明 | 按变换后的 Section 包围盒中心由远至近排序，直接绘制 | CPU 同样排序，每个透明实例一条间接命令，GPU 剔除后保留顺序 |

超过灯光容量或设备上限时拒绝该图。Alpha 使用直通颜色和只读深度，深度相等时按输入顺序，切穿彼此的面可能出现排序误差。两条路径都输出单采样线性 HDR `SceneColor` 和反向深度 `SceneDepth`，颜色为 RGBA16F，深度为 D32。每张图只支持一个前向主视图。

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

## 验收

- [Graphics.ForwardPipeline](../../../../Tests/Integration/ForwardPipelineTests.cpp) 比较阴影、点光源、烘焙间接光、前后遮挡、透明混色、UI 和最终输出的像素，检查间接命令和灯光掩码，覆盖无效输入、项目着色器失败后重试及可选异步计算。
- 压测使用 320 × 180、2048 个实例、3 个 Section、32 盏点光源，一半实例置于视锥外。预热 144 张图，连续测量 96 张，检查临时资源创建、销毁、阻塞上传和回读计数。CPU 项统计整个 `RenderFrame` 调用，含槽位复用开销。GPU 项只统计已回收且完整的同图 `Forward.` 计时之和，排除阴影、后处理、UI 和输出。并行 Pass 的区间可能重叠。
- [Graphics.ForwardOverlayPipeline](../../../../Tests/Integration/ForwardOverlayPipelineTests.cpp) 在两档上分别装配 HZB 和场景精灵，读取实际深度层级和叠加后的颜色。以上测试在桌面 GPU 上验证移动档组合时，计时仅代表所用桌面设备。
