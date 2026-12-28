# 三维 Billboard

项目链接 `Maho::BillboardRenderFeature`，在 Renderer 初始化前把
`Maho::Billboard::FBillboardRenderFeature` 加到产出场景颜色和深度的管线。该目标按需构建，
依赖 RenderFramework 和 RenderSceneTypes。渲染使用 ShaderCompiler、RDG、RHI 的现有服务。
游戏侧使用 ECS、RenderScene 和 `Maho::RenderFeature`，也可以在工具里直接提供不可变场景包。
渲染功能不持有游戏世界和纹理资源，所有方法均在渲染驱动线程调用，实例保留至 Renderer 关闭。

## 发布与绘制

在拥有三维世界变换的实体上添加 `Maho::Gameplay::FBillboardComponent`。与其他渲染组件一样，
由 `TRenderFeature<ESpaceDimType::Space3D>` 在游戏 Tick 后发布 `Snapshot()`。一个实体可以同时有
网格与 Billboard。撤销组件、将 `VisibilityMask` 置零或实体退出会更新后续快照，已发布的快照可继续读取。
GPUDriven 的几何收集跳过 Billboard。

```cpp
using namespace Maho;
using namespace Maho::Gameplay;
FBillboardComponent Sign{};
Sign.Proxy.Texture = AtlasId;
Sign.Proxy.Size = {1.2f, 2.4f};
Sign.Proxy.Pivot = {.5f, 1.f};
Sign.Proxy.Facing = EBillboardFacing::LockedAxis;
Sign.Proxy.Axis = {0, 1, 0};
Sign.Proxy.UV = {0, 0, .5f, 1};
auto E = Registry.CreateEntity(WorldTransform, Sign);
```

声明钩子或排在前面的渲染功能使用当前图的纹理句柄填写黑板。纹理由调用方上传或由同图上游产生，
外部纹理由调用方保活至使用它的 GPU 工作完成。输入的两个 span 仅借用到图声明结束，勿指向钩子的局部数组。
下面的 `AtlasBindings` 由调用方在每次声明时重新填写。

```cpp
using namespace Maho::Billboard;
AtlasBindings[0] = {AtlasId, Ctx.Builder.ImportExternalTexture("Sign", Texture, TextureDesc)};
auto& Input = Ctx.Blackboard->Emplace<FRequest>();
Input.Scene = Snapshot;
Input.Textures = AtlasBindings;
Input.Main = MainView;
Input.Captures = CaptureViews;
```

每个 `FView` 填写本次光栅化的 `ViewProjection`、相机位置 `Eye`、看向场景的 `Forward` 和
`Up`。矩阵按列存储，按 `VP * position` 计算，裁剪空间 Y 向下，反向深度在 0 到 w 之间。
相机与矩阵使用快照 `Origin` 对应的相对坐标系。带抖动的场景使用相同的光栅化矩阵。
采集视图与 `FRenderViews::Captures` 一一对应，深度专用槽保留索引并跳过绘制。
独立采集图可设 `bCapture=true` 使主槽按 Capture 位筛选。各视图只提交意图和可见层均匹配的实例。
不同颜色视图使用各自的附件，调用方负责让所需的采集结果被后续阶段消费或标为图输出。

Billboard 只参与普通颜色采集。使用 GPUDriven 时，项目须将 `IndirectCapture` 等专用槽的
`Billboard::FView::VisibilityMask` 显式设为零，保留槽位和顺序。Billboard 独立于 GPUDriven，
不会自动推断采集用途，也不会按 `ContributeGI` 位为间接光照绘制。假设 `CaptureViews`
已按 `GPUDriven::FCaptures` 填好各普通视图，可以在提交黑板前屏蔽 GI 槽。

```cpp
for (std::size_t I = 0; I < GpuCaptures.Views.size(); ++I)
    if (GpuCaptures.Views[I].IndirectCapture)
        CaptureViews[I].VisibilityMask = 0;
Input.Captures = CaptureViews;
```

显式屏蔽的采集槽无需有效相机或适合 Billboard 的颜色、深度附件，不声明绘制，也不计入可见和剔除统计。
这条约定仅适用于 `FRequest::Captures`。主槽仍须提供正常场景附件。

## 画面约定

| 字段 | 含义 |
|---|---|
| `ViewPlane` | 与相机平面平行。适合正交视图和固定像素尺寸 |
| `Camera` | 每个锚点转向相机位置。相机与锚点重合时使用相机前向 |
| `LockedAxis` | 四边形向上方向固定为给定世界轴，绕该轴转向相机。沿轴观察时由相机基向量确定横轴，完全侧向投影可退化为线 |
| `Size` | 正尺寸乘实体 XY 有符号缩放，锚点取相对位置。旋转由朝向模式确定。World 使用世界单位，Pixels 仅支持 ViewPlane，按当前视图内部网格计量 |
| `Pivot` | 左上角为 (0,0)，右下角为 (1,1)。默认中心。只要仍有角落在画面内，锚点可在画面外 |
| `UV`、`Tint` | 左上和右下的 UV，可翻转。RGBA8 UNorm 或 sRGB 图集，最近点钳位采样，直通 Alpha，在线性空间乘颜色和透明度，再输出预乘色 |

本功能的声明顺序为 450，默认在透明网格之后、后处理之前。每视图加载单采样 RGBA16F 场景颜色和
D32_SFloat 反向深度，执行大于等于测试，深度只读。四边形在齐次裁剪空间展开，倾斜和穿越近裁剪面的
图元由光栅器裁剪并按像素插值。颜色按 `SortingLayer`、`OrderInLayer` 升序，同组按锚点在前向的深度
从远到近，等深时按实体标识升序。仅连续同纹理合批。与其他透明管线之间按阶段排序，交叉透明面采用锚点近似。
此路径为无光照图元，无投影、阴影接收、GI、材质顶点位移及独立运动矢量。

视图基无效、可见图元缺纹理、重复纹理键、跨图句柄、非法代理、附件不匹配或上传预算不足都会取消本图。
下一图可使用有效输入直接重试。颜色和深度由上游提供，图集无需为遮罩剔除或完全出界的图元驻留。
`GetStats()` 只报告最近一次声明，统计所有视图的可见数、剔除数、绘制次数和实际上传字节。
索引只保存不可变页的弱引用和页内 Billboard 行号。同一快照重复提交时跳过建索引。
切换快照时先核对页表和页容量，仅在同一页号仍引用原不可变页时复用缓存，其他页重新读取代理类别。
`Scanned` 统计建索引时检查的代理数，绘制仍会逐视图重新读取可见性、变换和朝向。
自建包发布后必须保持快照和所有页不可变。空场景用零页表示，非末页必须填满。
若可匹配前驱且变更表声明所有行原位更新，则页数、行数和每行的对象标识、类别都须保持一致。
空指针、空页、超长页或上述声明与布局不符会撤销本图，索引校验失败保留前一个可用索引。
正确申报的增删、换类和移动按新页实际内容处理。前驱已释放时也可以直接根据当前页建索引。
每个可见实例上传 80 字节，零可见时不分配实例缓冲。预算按向上取整到二次幂的缓冲容量申请。
切换图集会打断合批，建议把相邻绘制内容放在同一张图集。

## 验收

构建 `MahoBillboardPipelineTests` 并运行 `ctest --preset windows-development -R Graphics.BillboardPipeline -V`，
Shipping 使用相应预设。测试通过真实 ECS、快照、RDG、Vulkan 和输出读回验证主视图、普通采集与屏蔽槽混用、倾斜逐像素遮挡、
透视、透明混合、失效与重试。压力项使用预构建的单图集不可变包，在 32×32 离屏目标上各运行 20 帧，
打印从帧推进到 CPU 提交获接受的 P50/P95，包含图声明与框架工作，无读回。
另测 64 个交替图集逐像素结果和 10,000 行混合场景的稀疏更新。后者每次替换一页并修改一个图元，
验收每图仅扫描 128 行、上传 80 字节，重复提交同一快照时索引扫描数为零。
这些时间不能用作 GPU 独立耗时或不同设备的验收阈值。
