# PC 离屏渲染样例

两个项目各自使用 `TRenderFramework`。可以单独构建和运行，每个可执行文件有自己的引擎、设备和插件清单。两个绘制 Feature 都把结果交给与 GPU Driven 共用的后处理和输出 Feature，由后者管理供读回的具名目标。此处没有窗口、交换链、垂直同步和呈现开销。

| 管线 | 渲染器与功能 | 可运行的接入代码 |
|---|---|---|
| 2D 精灵 | [PCCanvas::FRenderer 和 FCanvasFeature](Canvas2D/Canvas2D.h) | [PCCanvasTests.cpp](../../Tests/Integration/PCCanvasTests.cpp) |
| 3D 前向 | [PCForward::FRenderer 和 FMaterialPreview](Forward3D/Forward3D.h) | [PCForwardTests.cpp](../../Tests/Integration/PCForwardTests.cpp) |

这两个样例专门覆盖材质热编辑，使用桌面后处理切换曲线。正式的 2D 轻量管线与平面 CSM 接收见 [SpritePipelineTests](../../Tests/Integration/SpritePipelineTests.cpp)。移动 Forward、PC Forward+ 以及 3D 叠加精灵的组装见 [ForwardPipelineTests](../../Tests/Integration/ForwardPipelineTests.cpp) 与 [ForwardOverlayPipelineTests](../../Tests/Integration/ForwardOverlayPipelineTests.cpp)。

## 逐图资源交接

- 项目挂载绘制 Feature、`TPostProcessRenderFeature<FDesktopPostProcessTraits>` 和 `TOutputRenderFeature<FOutputTraits>`。绘制阶段在本图 [FRenderViews](../../Plugins/Graphics/RenderFramework/Public/RenderFramework/RenderResources.h) 的 `Main` 发布单采样、可采样的 RGBA16F 线性颜色。后处理按配置读取 `SceneColor`，曝光和色调映射后发布独立的 `DisplayColor`。输出将显示线性颜色写入指定的离屏 RGBA8 目标并发布 `OutputColor`，颜色编码只应用于 RGB。
- Canvas 保留预乘透明度。`FFrame::Space` 默认 `SceneLinear`，可逐图选 `DisplayLinear`，此时直接发布 `DisplayColor`，跳过曝光、Bloom 和色调映射。图集与画笔颜色都使用线性 RGB。前向着色保留超过 1 的亮度，额外发布可采样的反向 Z `SceneDepth`。前向场景默认保留透明背景，需要不透明黑底时设置 `FScene::bOpaqueBackground`。
- 具名目标 `PCCanvas.Color` 和 `PCForward.Color` 由各自测试宿主设置。目标随输出 Feature 挂载、重设尺寸和解挂。绘制端可以独立替换或重新挂载。跨图只保留应用侧输入与持久资源，本图的 RDG 句柄不得留到下一张图。
- 基准测试采用线性 RGBA8 读回，Canvas 使用 Clamp，Forward 使用 Reinhard。额外检查 HDR 输入、解预乘后映射、显示线性旁路、sRGB 编码、奇数尺寸 Bloom 和失败恢复。`gpu_us_*` 统计绘制 Pass，`gpu_sum_us_*` 统计同图绘制、色调映射和输出三个 Pass 的 GPU 时间之和。计时批次内无图像读回。

## 接入

1. 按[构建清单](../../Tests/Integration/CMakeLists.txt)的 `maho_add_pc_graphics_test` 选择插件。渲染器在驱动线程上通过 `Initialize(WorkerPool(), std::move(Desc))` 取得服务。外部 Feature 的对象要活到解挂完成。可以在初始化前登记，也可以在初始化成功后挂接。
2. 2D 通过 `Canvas.GetBackend()` 取得[通用精灵后端](../../Plugins/Graphics/Features/SpriteRenderFeature/README.md)。先用 `AddAtlas` 上传直通 Alpha 的 RGBA8 图集，再用 `CreateInstance` 创建材质实例。按绘制顺序填入 `FSprite`。每个精灵可混合两张图集，支持像素矩形、UV 和绕中心旋转。只合并相邻且图集组合相同的精灵，以保留透明叠放次序。目标存储预乘 Alpha。
3. 3D 先上传纹理并登记 Bindless 索引，构造 `FScene`，再挂接 Feature。每个场景使用一份索引网格和静态实例流。不同表面可有不同的底色、法线、AO、粗糙度、金属度、发光和贴图。默认表面使用方向光、点光源和 GGX。深度采用反向 Z。没有 Bindless 的设备无法使用这个档位。
4. 3D 可以指定多份 `SurfacePrograms`，每份使用相同的参数布局。用 `StandardSurface()` 获得完整默认代码。按 `FSurface::Program` 选择主材质，挂接时按程序分组，组内保序，每个非空组一次实例化绘制。等深且重叠的几何按组序决定先后。运行期可通过 `Feature.Materials().UpdateProgram` 改源码，通过 `Feature.Materials().SetAlbedo` 等接口改参数。程序分组与几何变更需要重新挂接。
5. 初始编译由驱动线程推进 `PumpAsyncCompilations()`。通过检查作业状态和诊断处理失败。3D 的 `Feature.Materials().IsReady()` 用于检查需要的着色器。默认请求精确管线。示例中只有多主材质测试显式选择 `AllowFallback`，先取得全部正式管线，再启用异步 PSO 创建并替换程序。
6. 推进项目任务帧，向 `RenderFrame` 的 `UserFrameData` 传入 2D 的 `FFrame` 或 3D 的 `FView` 指针。录制入口同步取走所需值。保留执行凭证，检查录制结果与最终提交状态。无需每张图都调用 `WaitForSubmissions()`。材质编辑应在驱动线程两次录制之间完成。
7. 解挂前停止向 Feature 送入新数据。框架负责等待提交、排空设备并调用清理。3D 宿主在安全解挂后注销纹理索引、销毁纹理，再关闭框架。若设备故障，不能沿用旧设备的句柄和索引。重建设备后要重新上传和登记，并构造新的场景与 Feature。

## 运行

在仓库根目录使用 Windows x64 预设，需要可用的 Vulkan 设备及项目配置的着色器编译器。常规测试使用 1024 个实例，压力测试使用 4096 个实例。

```powershell
cmake --preset windows-shipping
cmake --build --preset windows-shipping --target MahoPCCanvasTests MahoPCForwardTests
ctest --preset windows-shipping -V -R '^Integration[.]PC(Canvas|Forward)([.]Stress)?$'
```

详细工况、计时范围和未验证项见[图形验收](../../Docs/GraphicsAcceptance.md)。
