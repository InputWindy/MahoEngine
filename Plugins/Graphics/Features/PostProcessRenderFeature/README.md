# 场景颜色到显示颜色

`Maho::PostProcessRenderFeature` 只依赖 `Maho::RenderFramework` 的公共接口。项目选择 ShaderCompiler、RDG 和 RHI，按需将这个 Feature 挂到 2D、前向或 GPU Driven 的场景绘制之后。挂接和声明均由框架驱动线程串行调用。声明顺序为 800，GPU 依赖由 RDG 推导。

三种后处理都在 `Ctx.GetDisplayExtent()` 对应的逻辑显示网格运行。使用动态分辨率时，先通过[时域重建](../TemporalRenderFeature/README.md)或项目选择的升采样实现发布同尺寸的 `SceneColor`。输入尺寸不匹配会拒绝本图。

```cpp
#include <PostProcessRenderFeature/PostProcessRenderFeature.h>

Maho::TPostProcessRenderFeature<Maho::FDesktopPostProcessTraits> Post({
    .ToneMapping = Maho::EToneMapping::ACES,
    .ExposureEV = -1.f,
    .BloomStrength = .08f,
    .BloomThreshold = 1.f
});
```

在 `Initialize` 之前调用 `Renderer.AssemblePipeline(Scene, Post, UI, Output)`，检查装配和初始化结果。`TRenderFramework` 在编译期拒绝同一管线中有多个 `FDisplayColor` 生产者的组合。挂接失败时可读取 `Post.GetAttachError()`。配置在构造时复制。挂载期间保持实例有效，正常退出时由宿主检查卸载结果并确保在途图先排空。编译、分配与图声明可能抛出异常，由框架统一回滚。设备故障走 `OnDeviceFault`，仅释放 CPU 侧引用。

## 按管线选后端

| 特化 | 配置与着色 | 每次绘制的推送常量 |
|---|---|---|
| `FLightweightPostProcessTraits` | 2D 轻量路径。一次绘制限制亮度到显示范围，保留预乘覆盖率 | 4 字节 |
| `FMobilePostProcessTraits` | 移动前向。`FMobilePostProcessConfig` 配置 `ExposureEV`，一次绘制完成曝光与 Reinhard 变换 | 8 字节 |
| `FDesktopPostProcessTraits` | PC Forward 和 GPU Driven。`FPostProcessConfig` 配置曝光、曲线及 Bloom | 默认 12 字节，启用 Bloom 时 16 字节 |

三套特化共享 `FInput = FSceneColor`、`FOutput = FDisplayColor` 和图资源校验。后端按特化链接不同的 Shader 和参数布局。选择移动后端无需创建桌面端的提亮、模糊和合成程序。后端只处理主视图，颜色编码和表面旋转见[输出阶段](../OutputRenderFeature/README.md)。

## 资源交接

- 在本图黑板中读写 [FRenderViews](../../RenderFramework/Public/RenderFramework/RenderResources.h) 的主视图。场景路径要求 `Main.SceneColor` 是与主视图同尺寸、可采样的单层单样本 RGBA16F 纹理。输入为线性 sRGB 原色，RGB 可以超过 1。输出 `Main.DisplayColor` 为新的 RGBA16F 纹理，可作颜色附件并允许后续采样。场景输入保持有效。资源句柄仅在当前图内使用。
- 上游直接提供 `DisplayColor` 的画布、只写深度的视图不执行后处理。未提供输入、同时提供两种颜色或重复变换会中止当前图。采集视图保留各自的原始颜色和深度。
- 输出仍是显示线性颜色。屏幕 UI 可以叠加其上。最终编码与呈现由后继 Feature 完成，黑板上的资源需要实际输出或下游消费才会保留。
- `Opaque` 模式的 RGB 与 Alpha 无关，Alpha 原样传递。`Premultiplied` 模式按覆盖率提取亮部，先解预乘再做显示变换，最后恢复预乘。零覆盖区域始终输出零 RGB，光晕不改变 Alpha。

## 计时与数值验证

桌面特化默认仅有 `PostProcess.ToneMapping`。手动曝光按 `2^ExposureEV` 缩放。Clamp 将结果限制到显示区间，Reinhard 使用逐通道 `x / (1 + x)`，ACES 使用逐通道电影感拟合曲线。输入线性 RGB 为 (4, 2, 1)，曝光为 −1 EV，Reinhard 输出约 (0.667, 0.5, 0.333)，保留超过 1 的高光直到显示变换。

`BloomStrength` 大于零时，先在曝光前逐像素取超过 `BloomThreshold` 的峰值贡献，保留色相。额外声明 `PostProcess.Extract`、`PostProcess.BlurX`、`PostProcess.BlurY` 三个半分辨率 Pass。奇数边长向上取整，最小尺寸为 1 × 1。分离滤波后在色调映射阶段合成，无额外全分辨率合成 Pass。阈值为 1 时，均匀输入 (2, 1, 0.5) 提取的亮部为 (1, 0.5, 0.25)。资源复用和别名由 RDG 管理。本 Feature 无显式读回、GPU 等待或跨图历史。
