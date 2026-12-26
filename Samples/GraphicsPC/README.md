# PC 离屏渲染样例

两个项目各自使用 `TRenderFramework`。可以单独构建和运行，每个可执行文件有自己的引擎、设备和插件清单。两个示例都把结果写到具名目标，方便读回。此处没有窗口、交换链、垂直同步和呈现开销。

| 管线 | 渲染器与功能 | 可运行的接入代码 |
|---|---|---|
| 2D 精灵 | [PCCanvas::FRenderer 和 FCanvasFeature](Canvas2D/Canvas2D.h) | [PCCanvasTests.cpp](../../Tests/Integration/PCCanvasTests.cpp) |
| 3D 前向 | [PCForward::FRenderer 和 FForwardFeature](Forward3D/Forward3D.h) | [PCForwardTests.cpp](../../Tests/Integration/PCForwardTests.cpp) |

## 接入

1. 按[构建清单](../../Tests/Integration/CMakeLists.txt)的 `maho_add_pc_graphics_test` 选择插件。渲染器在驱动线程上通过 `Initialize(WorkerPool(), std::move(Desc))` 取得服务。外部 Feature 的对象要活到解挂完成。可以在初始化前登记，也可以在初始化成功后挂接。
2. 2D 先用 `AddAtlas` 上传直通 Alpha 的 RGBA8 图集，再用 `CreateInstance` 创建材质实例。按绘制顺序填入 `FSprite`。每个精灵可混合两张图集，支持像素矩形、UV 和绕中心旋转。只合并相邻且图集组合相同的精灵，以保留透明叠放次序。目标存储预乘 Alpha。
3. 3D 先上传纹理并登记 Bindless 索引，构造 `FScene`，再挂接 Feature。每个场景使用一份索引网格和静态实例流。不同表面可有不同的底色、法线、AO、粗糙度、金属度、发光和贴图。默认表面使用方向光、点光源和 GGX。深度采用反向 Z。没有 Bindless 的设备无法使用这个档位。
4. 3D 可以指定多份 `SurfacePrograms`，每份使用相同的参数布局。用 `StandardSurface()` 获得完整默认代码。按 `FSurface::Program` 选择主材质，挂接时按程序分组，组内保序，每个非空组一次实例化绘制。等深且重叠的几何按组序决定先后。运行期可通过 `UpdateProgram` 改源码，通过 `SetAlbedo` 等接口改参数。程序分组与几何变更需要重新挂接。
5. 初始编译由驱动线程推进 `PumpAsyncCompilations()`。通过检查作业状态和诊断处理失败。3D 的 `IsReady()` 用于检查需要的着色器。默认请求精确管线。示例中只有多主材质测试显式选择 `AllowFallback`，先取得全部正式管线，再启用异步 PSO 创建并替换程序。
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
