# OutputRenderFeature

`Maho::OutputRenderFeature` 是 2D、Forward 与 GPU Driven 可共同选用的主视图输出。它不读取场景、材质或相机，不决定曝光与色调映射。输入和输出见 [RenderResources.h](../../RenderFramework/Public/RenderFramework/RenderResources.h)。

1. 项目发布本图的 `FRenderViews`。场景线性光交给 [PostProcessRenderFeature](../PostProcessRenderFeature/README.md) 生成 `Main.DisplayColor`，按显示亮度制作的 2D 画面可以直接提供此项。输入须为可采样、与当前目标同尺寸的单样本二维 RGBA16F 或 RGBA8/BGRA8，采样结果应为线性 sRGB 原色。
2. 项目按需挂接 [UIRenderFeature](../UIRenderFeature/Public/UIRenderFeature/UIRenderFeature.h)，在显示线性光中叠加屏幕 UI。输入顶点颜色按 `VertexEncoding` 解释。直通 alpha 始终为线性值。
3. 在同图挂接一个 [`TOutputRenderFeature`](Public/OutputRenderFeature/OutputRenderFeature.h)。默认顺序 1000，位于后处理 800 和 UI 900 之后。输出发布至 `Main.OutputColor`。纯深度主视图跳过输出，其他相机保留自己的图内结果。采样和写入使用不同的图像，缺输入、尺寸不符、错误格式、重复终端或图间混用句柄都会中止本图。

[装配检查](../../RenderFramework/README.md) 区分窗口与离屏输出。`TOutputRenderFeature<FPresentOutputTraits>` 要求项目编入窗口支持、设备有实际表面，且直接绘制交换链路径生效。`GPUDriven` 档位默认关闭该偏好，若选择直接呈现，请在项目 Traits 或 `Desc.DeviceProfile.bPreferDirectSwapchain` 显式开启。离屏宿主无需开启。

## 纯 UI

工具或独立界面可以只挂两个 Feature。这里假设 `Renderer` 使用支持窗口的策略，且项目在声明 UI 之前向黑板发布 `FUIDrawSnapshot`。

```cpp
TUIRenderFeature<FUICanvasTraits> UI({
    .CanvasClear = FRHIClearColor{0.04f, 0.04f, 0.04f, 1.0f}});
TOutputRenderFeature<FPresentOutputTraits> Screen;
if (!Renderer.AssemblePipeline(UI, Screen)) return false;
```

在 `Initialize` 前装配，保持两个对象有效直至 `Renderer.Shutdown()` 返回。`CanvasClear` 接受 [0,1] 内直通 alpha 的线性 RGBA。UI 创建一张本图的 RGBA16F `DisplayColor`，预乘底色并在 `UI.Render` 的附件加载操作中清屏。没有可见命令时只声明 `UI.Clear`，随后照常输出。已有场景时选用 `TUIRenderFeature<FUIRenderTraits>`，直接加载现有显示图像，不另分配底图。纯 UI 和场景叠加都在线性光下混合，由同一个输出阶段完成最终编码。半透明白叠在黑色上，sRGB 读回应约为 188。

## 输出选择

两个 Traits 的输入均为 `FDisplayColor`，输出均为 `FOutputColor`。离屏和窗口的后端及 Shader 参数布局按编译期配置分别实例化。前者需要 4 字节推送常量，后者加上旋转参数共需 20 字节。窗口路径固定为 sRGB，无法选择离屏目标名或线性编码。`TRenderFramework::SupportsPipeline` 会拒绝在同一管线重复声明终端。

- 离屏选择 `TOutputRenderFeature<FOutputTraits>`，采用每槽一个具名 RGBA8 UNorm 目标。默认 `TargetName = "Output.Color"`、`Encoding = EOutputEncoding::Linear`，便于检查线性数值。指定 `SRGB` 时生成供显示使用的编码字节。宿主可在测试中通过目标名和提交槽读取结果。不得在目标存续期间用同名登记替换它。
- 窗口选择 `TOutputRenderFeature<FPresentOutputTraits>`，要求存在可直接绘制的 SDR 交换链。主视图和 UI 一起按表面旋转。UNorm 附件由片元执行 sRGB 编码，sRGB 附件由硬件编码。共享输出独占本图的呈现声明。其他特性和项目钩子不得另行调用 `SetPresentSource` 或 `ImportSwapchainTexture`。`Ctx.GetDisplayExtent()` 是逻辑画面尺寸，表面为 90° 或 270° 时宽高与交换链图像相反。输出按像素中心反向查找，一一对应且不缩放。
- RGB 需要编码时在所有线性合成结束后统一转换，保留线性 alpha。预乘输入先在线性光下完成预乘再编码。读取对应 sRGB 图像后得到预乘线性 RGB。以 UNorm 采样编码字节时须自行解码，禁止直接再次参与线性混合。

实例绑定到单个渲染宿主。挂接、声明、尺寸变更和释放均由驱动线程串行执行。检查挂接、图提交及最终状态。正常退出由宿主排空后释放具名目标，设备故障路径只释放 CPU 引用。该 Feature 每张颜色图声明一次全屏绘制，不发起 CPU 读回或自行等待设备。端到端回归见 [UIRenderOnlyTests](../../../../Tests/Integration/UIRenderOnlyTests.cpp)。
