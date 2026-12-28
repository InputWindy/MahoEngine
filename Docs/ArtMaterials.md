# 美术材质从导入到绘制

## 同一着色模型下的不同外观

着色模型规定光照如何解释表面。材质程序负责算出这份表面。不同对象可引用不同的材质 GUID，同一段程序也可以接收不同的参数。以下示例中，旧漆与条纹共用 DefaultLit。两个旧漆实例的颜色和磨损程度独立。

```cpp
using namespace Maho;
using namespace Maho::GPUDriven;

FSurface Paint{PaintId};
Paint.Program.Body = R"glsl(
    float wear = smoothstep(0.1, 0.8, custom0.w + 0.2 * sin(uv.y * 16.0));
    surf.BaseColor = mix(surf.BaseColor * custom0.rgb, custom1.rgb, wear);
    surf.Roughness = mix(0.26, 0.87, wear);
    surf.Metallic = wear;
)glsl";
Paint.Custom0 = {0.12f, 0.36f, 0.85f, 0.2f};
Paint.Custom1 = {0.42f, 0.23f, 0.11f, 0};

auto Worn = Paint;
Worn.Material = WornId;
Worn.Custom0.W = 0.72f;

FSurface Stripe{StripeId};
Stripe.Program.Body = R"glsl(
    float band = smoothstep(0.47, 0.53, fract(uv.x * 6.0));
    surf.BaseColor *= mix(custom0.rgb, custom1.rgb, band);
)glsl";
Stripe.Custom0 = {1, 0.83f, 0.02f, 0};
Stripe.Custom1 = {0.018f, 0.018f, 0.018f, 0};

using FGeometry = TGeometryRenderFeature<TGeometryTraits<>>;
FGeometry Geometry({Paint, Worn, Stripe});
```

将同顺序的 `PaintId, WornId, StripeId` 交给几何构建。通过组件材质槽或实例覆盖选择 GUID。顺序必须与场景行表一致，GUID 不能重复。共享同一 GUID 的对象一起变化。需要独立变化的 Actor 使用独立的行。挂载完成后，在渲染驱动线程、两次构图之间更新两组常量。

```cpp
if (!Geometry.SetSurfaceData(WornId, {0.8f,0.12f,0.12f,0.51f}, Worn.Custom1))
    return false;
```

更新不改变程序、模型、贴图、纹理槽、遮罩或 PSO。卸载再挂载时从输入表重建。带程序的行可更新，无程序、过期、未登记或含非有限数的输入会失败。调用方保存需要跨挂载保留的数据。服务借用必须覆盖完整访问期。

## 各路径共享的部分

[SurfaceProgram.h](../Plugins/Graphics/Material/Public/Material/SurfaceProgram.h) 定义受信任的 GLSL 函数体、贴图求值、表面输出、变体分派与覆盖率。程序在贴图求值后执行。`mp.WorldPos` 使用渲染场景坐标，`mp.WorldNormal` 为几何法线，`mp.UV0` 是原始 UV。`uv`、`dx`、`dy` 对应材质空间和屏幕梯度。`custom0`、`custom1` 各有四个浮点分量。允许写 `surf.BaseColor`、`Emissive`、`Normal`、`Roughness`、`Metallic` 和 `ao`。程序要产生有限数值。材质使用场景线性颜色，颜色纹理的 sRGB 解码取决于资源格式，法线和 ORM 使用线性数据。

| 路径 | 负责内容 |
| --- | --- |
| [GPU Driven](../Plugins/Graphics/Features/GeometryRenderFeature/README.md) | 每份表按程序正文去重、稳定排序，组成一个 Master。材质行选择算法，实例常量留在参数表。刚体、蒙皮、样条和地形各自由 VertexFactory 供数。 |
| [Material Resolve](../Plugins/Graphics/Features/MaterialResolveRenderFeature/Private/VisibilityResolve.h) | 对可见刚体使用量化工厂读取三角形，透视校正插值位置、法线、切线和 UV，计算显式梯度。直接绘制和按材质分桶复用同一函数。 |
| 遮罩、深度和阴影 | 从同一份顶点和 UV、基础色 Alpha、纹理及阈值求覆盖。等于阈值时保留。透明颜色走直接绘制，覆盖率不会被整体表面赋值覆盖。 |
| [Forward 和 Forward+](../Plugins/Graphics/Features/ForwardRenderFeature/README.md) | 程序表由 Traits 选择。可选固定槽图集提供基础色、ORM、切线法线和发光，使用同一个表面函数签名。 |
| [Sprite 和带接收平面的 Sprite](../Plugins/Graphics/Features/SpriteRenderFeature/README.md) | 使用无光照子集，只为声明程序表的特化增加实例开销。 |

程序不得自行访问 Pass 的参数、资源、片元内建量或导数。`IsPortable` 在生成 Shader 前拒绝常见违规写法。受信任的项目代码仍须自行保证纯函数约定。这里没有不受信任着色器的隔离环境。GPU Driven 的程序分派是一个按材质行选择的 switch。大量不同算法会增加编译时间和指令体积。色值、系数和对象变化应通过数据表达。实际梯度、采样覆盖、浮点插值和输出量化依赖绘制路径，需按目标画面验收。

## 顶点与覆盖率

使用 `Maho::MaterialBaking` 和 [SurfaceBake.h](../Plugins/Graphics/Material/Public/Material/VertexFactories/SurfaceBake.h)。在构建派生几何之前，`BakeSurfaceVertices` 按 LOD 和材质槽同步执行 C++ 回调。相邻材质需要不同形状时在接缝拆点，同槽复用。回调只能改变本地几何属性，须保持有效切线基和原骨骼分配。输出扩展原保守包围体。错误返回空值，回调异常交给调用方处理，输入保持原样。先更新法线、切线和外部包围体，再重建派生簇、加速结构与版本。已有簇的输入会被拒绝。

`BakeSurfaceCoverage` 在 RGBA8 纹素中心求覆盖率，保留 RGB。返回值须在 [0,1]。随后生成 mip，并把同一结果用于主视图、深度和投影。对动画使用已有蒙皮、样条、地形等工厂。离线回调不处理逐帧任意顶点位移。单独为可见性光栅提供的风动表达式也不自动产生阴影或上一帧变形。导入方须显式转写外部程序并记录缺失语义，不能承诺自动运行任意来源的 Shader。

## 编译和失败处理

挂载失败先读取 `GetAttachError()`。挂载成功后由驱动线程推进 `IMaterialService::PumpAsyncCompilations`。用 `GetProgramState(&Diagnostic)` 区分 Pending、Ready、Failed 和 Unavailable。只有 Ready 可以开始绘制。查询不等待 GPU。Failed 时记录 `Section`、`Line`、`Message` 并停止提交该实现，Unavailable 时检查注册与挂载。按框架协议排空、卸载后再释放外部资源。源码顺序与实例顺序独立，`Variant1` 从排序后的第一份非空程序开始。模板名禁止空字符串和嵌入 NUL。

实例更新、同一张图多材质、直接绘制和解析路径的像素对照见[材质测试](../Tests/Integration/GPUDrivenSurfaceTests.h)。烘焙和物体速度见[运动测试](../Tests/Integration/GPUDrivenMotionTests.h)。图集色彩与透明度见[Forward 测试](../Tests/Integration/ForwardAtlasCases.h)。
