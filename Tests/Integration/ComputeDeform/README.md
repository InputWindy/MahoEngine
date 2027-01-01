# 组合几何形变与投影验收

[公共入口](../../../Plugins/Graphics/Material/Public/Material/GeometryDeformation.h) · [程序与逐像素检查](DeformCases.cpp) · [独立 CSM 和主绘制](Fixture.h)

两个修正依次作用于同一顶点时，第二个修正应读到第一个修正的结果。若把两个位移独立求值后相加，平移和依赖位置的抬升就会给出错误的高度。相机、光源和上一帧都需要同一套顺序与限制。

## 项目接入

链接 `Maho::Material`，包含 `<Material/GeometryDeformation.h>`。普通原生修正不依赖 ComputeGraph。若使用 `Maho::ComputeExpression`，可把 `FProgram::EmitGLSL` 产生的代码块作为其中一步，见 [Surface](DeformCases.cpp)。

```cpp
Maho::FMaterialSource Base{.Name="Sheet"};
Base.Inputs={{"Wind",Maho::EMaterialInput::Float}};
const std::array Steps{
    Maho::Geometry::FDeformation{"offset.x=GetValue(Wind)*time;",.125f},
    Maho::Geometry::FDeformation{"offset.z=world.x*.25;",.375f}};
Maho::FMaterialSourceError Why;
auto Program=Maho::Geometry::CompileDeformedSurface(Base,Steps,Why);
if (!Program) throw std::runtime_error(Why.Message());
Maho::GPUDriven::FSurface Row{Id};
Row.Program=std::move(*Program);
if (!Row.Bind("Wind",Maho::FShaderFloat4{.125f,0,0,0}))
    throw std::runtime_error("Wind");
```

- `Id` 是项目提供的材质 GUID。绘制时沿用项目的 GPU Driven 目标和 `<GPUDriven/Surface.h>`。按材质行顺序，把每行 `Program.Silhouette.MaxDisplacement` 传入 `FSceneInput.MaterialDisplacements`。场景构建器按对象跨分段和 LOD 扩展包围盒。
- VF 先完成原有取数与变换。每一步的 `world` 是上一步修正后的相对世界位置，`offset` 从零开始，逐轴限制到本步正负上界。最后执行原材质的位移。编译器向上舍入各步上界之和，拒绝非有限数、非正上界和溢出。覆盖率和表面计算仍由材质提供。空序列沿用原有编译入口。
- 每步有独立局部作用域。原生代码须可信、结果有限、写入 `offset`。保留 `geomTotal`、`geomOrigin`，组合体禁止 `break` 和 `return`。具名输入统一在 `Base.Inputs` 声明，位置阶段不能读实例字、像素导数、表面插值器或图内像素资源。类型检查最终由目标着色器编译器完成。
- 按用途选择输出时使用 `CompileDeformedSurfaceOutputs(Base,Steps,Outputs,Why)`。请求 `ESurfaceOutput::Silhouette` 保留位置和覆盖。未请求位置则整组修正不参与编译和绑定。每个变体按名字单独绑定，不能复用另一变体的槽号。
- 相机与独立投影使用同一帧的 `MaterialTime`、程序、几何和不可变输入。历史由已接纳的上一图和上一投影确定。替换位置绑定时，夹具同步重建两个生产者并断开历史。项目需要持续变换时可用显式时间驱动。该路径不能根据当前纹理恢复任意上一帧纹理。

## 离屏验证

在已配置测试及外部图形提供方的桌面构建目录中运行。需要支持 bindless 和间接计数绘制的 GPU Driven 设备。

```powershell
cmake --build . --config Shipping --target ComputeDeformCases
ctest -C Shipping -R '^Graphics\.ComputeDeform$' --no-tests=error -V
```

Windows x64 Shipping 的无窗口验证覆盖 10 帧，共 40,960 个像素。每帧同时读主视图颜色、反向深度、速度和独立单级 CSM 的正向深度。用例的 GPU 回读与等待仅用于验证。

| 检查 | 独立预期 |
|---|---|
| 顺序与上界 | 初始方片的世界高度为 0.5。X 平移在第二步时间仍限于 0.125。最终高度为 `0.53125 + world.x/4 + time/16`，其中 `world.x` 已平移 |
| 直接绘制和可见性重建 | 顶点上的 `u²` 在两个端点分别为 0 和 1，插值后红通道等于 `u`。在像素上重新求平方会失败 |
| 覆盖与投影 | 不透明经直绘和可见性路径，遮罩经直绘保留右半片。两种深度图均与解析轮廓逐像素对照，深度误差小于 1e-5 |
| 运动 | 时间从 0 到 1 再到 2，X 速度依次为 -0.0625 和 0，核对上一世界位置的投影深度及历史有效标记 |
| 剔除 | 主相机平移 -50 像素时，仅位移后两列可见，GPU 绘制数为 1。平移 -96 像素时绘制数为 0，独立光源仍能看到投影物 |

本轮测试的 `GeneratedBytes` 为零，表示没有生成额外的对象表。顶点求值仍有算术成本。现有 `VertexDisplacement` 意图控制整个组合。本测试限定固定拓扑、刚体方片和位置修正，未验证自动重建法线切线、自定义 VF、可变拓扑、虚拟阴影缓存或移动真机。
