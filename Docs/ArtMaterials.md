# 美术材质从导入到绘制

[项目着色模型与 GBuffer](SurfaceLighting.md) · [公共前端与浮空岛实测](MaterialFrontendAcceptance.md)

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

[SurfaceProgram.h](../Plugins/Graphics/Material/Public/Material/SurfaceProgram.h) 定义受信任的 GLSL 函数体、输入依赖、顶点插值、表面输出与覆盖率。表面程序在基础贴图求值后执行。`mp.WorldPos` 使用渲染场景坐标，`mp.WorldNormal` 为几何法线，`mp.UV0` 是原始 UV。`uv`、`dx`、`dy` 对应材质空间和屏幕梯度。`custom0`、`custom1` 各有四个浮点分量。允许写 `surf.BaseColor`、`Emissive`、`Normal`、`Roughness`、`Metallic` 和 `ao`。程序要产生有限数值。材质使用场景线性颜色，颜色纹理的 sRGB 解码取决于资源格式，法线和 ORM 使用线性数据。

| 路径 | 负责内容 |
| --- | --- |
| [GPU Driven](../Plugins/Graphics/Features/GeometryRenderFeature/README.md) | 每份不同的程序独立生成 Master 和参数布局。实例共享程序，按材质行读取各自的参数。直绘按程序选择绘制命令，刚体、蒙皮、样条和地形各自由 VertexFactory 供数。 |
| [Material Resolve](../Plugins/Graphics/Features/MaterialResolveRenderFeature/Private/VisibilityResolve.h) | 对可见刚体读取三角形，透视校正插值位置、法线、切线、UV 和自定义顶点输出，计算显式梯度。按程序组织可见工作，复用直绘的表面函数。 |
| 遮罩、深度和阴影 | 从同一份顶点和 UV、基础色 Alpha、纹理及阈值求覆盖。等于阈值时保留。透明颜色走直接绘制，覆盖率不会被整体表面赋值覆盖。 |
| [Forward 和 Forward+](../Plugins/Graphics/Features/ForwardRenderFeature/README.md) | 程序表由 Traits 选择。可选固定槽图集提供基础色、ORM、切线法线和发光，使用同一个表面函数签名。 |
| [Sprite 和带接收平面的 Sprite](../Plugins/Graphics/Features/SpriteRenderFeature/README.md) | 使用无光照子集，只为声明程序表的特化增加实例开销。 |

程序只能通过已声明的输入和访问函数读取资源。禁止直接访问 Pass 参数、片元内建量、隐式导数或自行写入图资源。公共前端检查常见违规写法，项目仍须保证纯函数约定。这里没有不受信任着色器的隔离环境。

[GPU Driven 的程序键](../Plugins/Graphics/Features/GeometryRenderFeature/Private/Programs.cpp) 包含编译后的表面、位移、覆盖率、位移上限、采样数、顶点插值计算和图资源声明。增加独立算法会增加编译和管线切换成本。仅颜色、系数或对象变化时，优先让实例共享程序并绑定不同数据。实际梯度、采样覆盖、浮点插值和输出量化依赖绘制路径，需按目标画面验收。

## 顶点与覆盖率

使用 `Maho::MaterialBaking` 和 [SurfaceBake.h](../Plugins/Graphics/Material/Public/Material/VertexFactories/SurfaceBake.h)。在构建派生几何之前，`BakeSurfaceVertices` 按 LOD 和材质槽同步执行 C++ 回调。相邻材质需要不同形状时在接缝拆点，同槽复用。回调只能改变本地几何属性，须保持有效切线基和原骨骼分配。输出扩展原保守包围体。错误返回空值，回调异常交给调用方处理，输入保持原样。先更新法线、切线和外部包围体，再重建派生簇、加速结构与版本。已有簇的输入会被拒绝。

`BakeSurfaceCoverage` 在 RGBA8 纹素中心求覆盖率，保留 RGB。返回值须在 [0,1]。随后生成 mip，并把同一结果用于主视图、深度和投影。对动画使用已有蒙皮、样条、地形等工厂。离线回调不处理逐帧任意顶点位移。逐帧变形应使用下述共用程序。导入方须显式转写外部程序并记录缺失语义，不能承诺自动运行任意来源的 Shader。

## 运行时顶点与覆盖率程序

[公共前端](../Plugins/Graphics/Material/Public/Material/SurfaceCompiler.h) 接受材质名、具名输入、位移、覆盖率、表面 GLSL 和可选的顶点插值表达式。资产生成器可直接构造 `FMaterialSource`，消费端只接收编译结果 `FMaterialSurfaceProgram`。前端独立于窗口、图形设备和编辑器，负责解析输入、验证访问函数与字段类型、检查阶段并记录依赖。目标着色器的类型检查和编译仍由 ShaderCompiler 完成。源码必须可信。

```cpp
using E = EMaterialInput;
FMaterialSource Source{.Name="Island.Leaf"};
Source.Inputs = {
    {"DetailUV", E::UV, 5}, {"Tint", E::Color, 3},
    {"Detail", E::Texture2D}, {"Wind", E::Float}, {"Dye", E::Float3}
};
Source.MaxDisplacement = .02f;
Source.WorldPositionOffset = R"glsl(
    offset.x = GetValue(Wind)*clamp(uv0.y,0.,1.)*sin(2.8*time+world.z);
)glsl";
Source.Coverage = "alpha *= SampleLevel(Detail,GetUV(DetailUV),0.0).a;";
Source.Surface = R"glsl(
    vec3 d = SampleGrad(Detail,GetUV(DetailUV),GetUVDx(DetailUV),GetUVDy(DetailUV)).rgb;
    surf.BaseColor *= d * GetColor(Tint).rgb * GetValue(Dye);
)glsl";
FMaterialSourceError Error;
auto Program = CompileMaterialSurface(Source, Error);
if (!Program) throw std::runtime_error(Error.Message());
FSurface Leaf{LeafId};
Leaf.Program = std::move(*Program);
Leaf.Blend = ESurfaceBlend::Masked;
Leaf.Albedo = LeafBase;
if (!Leaf.Bind("Detail", DetailImage)
    || !Leaf.Bind("Wind", FShaderFloat4{.02f})
    || !Leaf.Bind("Dye", FShaderFloat4{.9f,1.f,.8f})) return false;
```

- **实例。** 前端依次处理位移、覆盖、表面和表面实际引用的顶点表达式，按首次使用分配采样和数值槽。未使用的声明不占槽。调用 `Program.Find(name)` 查询类型、槽位以及 `Position`、`Coverage`、`Surface`、`Vertex` 四个使用标记。传入的 Float、Float2、Float3、Float4 从一行四个浮点数中按类型取分量。绑定到同一个顶点或模型通道的两个名字会被拒绝。GPU Driven 在两次图声明之间可用 `SetSurfaceValue(LeafId,"Dye",value)` 编辑仅供表面或自定义顶点插值使用的数值。位移和覆盖率用到的值随挂载冻结，避免位置、阴影和速度使用不同时刻的数据。
- **采样。** `SampleGrad` 用显式梯度，`SampleLevel` 用显式 mip。变换采样坐标时须同步变换梯度。位置、覆盖率和顶点表达式只允许后者。相同图像跨槽复用只计一次纹理预算。宿主持有图像和 Bindless 登记直到框架排空并卸载 Feature。GPU Driven 按各程序实际用到的数值与二维贴图生成字段，分别核对各布局的行数、设备容量和场景驻留预算。
- **顶点。** `FMeshSource::Channels` 按 LOD 提供 `FMeshChannels::Streams`。原有 UV0 来自基础几何，其余坐标、颜色、数据分别用 `FVertexChannel::UV`、`Color` 和 `Data` 指定语义编号与格式。坐标支持 Half2、Float2，四分量支持 UNorm8x4、Half4、Float4。非空流须覆盖对应网格顶点。未提供的坐标和数据按零、颜色按白读取，资产导入方须另行核对源通道完整性。编号稀疏时只为引用的语义分配插值位置。更新几何需更新修订和派生数据。NMC3 原生只含 UV1、Color0、Custom0，其他属性按烘焙后的全局顶点序由 `ExtraChannels` 传入，不改资产格式。
- **视图。** 3D 表面可读 `mp.Time`、`mp.CameraPosition`、`mp.ScreenUV` 和 `mp.WorldTangent`。GPU Driven 依次采用光照相机、可见性相机或独立直绘的 `DirectCamera`。无切线的输入不提供有效切线基。光照和模型输出见[项目着色模型与 GBuffer](SurfaceLighting.md)。
- **位移。** 在工厂完成蒙皮、样条、地形和世界变换后，用原始 `uv0`、相对世界坐标 `world` 和 `time` 计算世界轴偏移。每轴限幅到正负 `MaxDisplacement`。按行填写 `FSceneInput::MaterialDisplacements`，必须覆盖所用材质的上限，构建保守剔除边界。位移不自动重算切线基。
- **覆盖。** 基础颜色 alpha 乘基色纹理 alpha 后，以 `uv0` 和 `time` 修正 `alpha`。仅遮罩和透明材质可声明。位移和覆盖率可以共享只读顶点属性、常量和显式 LOD 纹理，不可依赖视图、屏幕导数或可变的像素着色结果。遮罩的相等阈值写入深度，透明混合不写独立运动或投影。
- **时间。** 在同一快照中冻结本次 `FView::MaterialTime` 与上次成功提交的 `PreviousMaterialTime`。切镜时重置历史，失败的提交不推进时间。GPU Driven 的 Velocity 特化使用两次变形结果，新出现的遮罩像素写负的有效标记以拒绝错误历史。颜色、深度捕获必须使用同一当前时间。历史 UV、基础贴图及阈值假定不变，换资产需重置历史。
- **阴影。** 用同一批表面生成 `CollectSilhouettes`，挂载相应的 [CSM 或实时方向光 VSM](../Plugins/Graphics/Features/ShadowRenderFeature/README.md)，将同一时间传给 `FShadowView::MaterialTime`。投影包校验轮廓表。静止时间可复用 VSM 页，时间变化只使动画包围体覆盖的页失效。预建阴影由生产方保证时刻正确。
- **其他档位。** [Mobile Forward 与 Forward+](../Plugins/Graphics/Features/ForwardRenderFeature/README.md) 用 Traits 选择附加通道、程序表和采样槽，按 `FView::Time` 驱动变形、遮罩和 CSM，未增加独立的 Velocity 输出。Sprite 保留无光照子集。

参见[四路径运动读回](../Tests/Integration/GPUDrivenMotionTests.h)、[通道与流送](../Tests/Integration/GPUDrivenChannelTests.h)和[实际场景回放](../Samples/GraphicsValidation/README.md)。

## 自定义顶点插值

需要先在顶点计算、再随三角形插值的量，写在 `FMaterialSource::Varyings`。例如要把第 37 套 UV 的横向比例交给实例控制，并在顶点采样一次颜色，可从[插值读回测试](../Tests/Integration/GPUDrivenVaryingTests.h)提取以下写法。网格必须提供对应的 `FVertexChannel::UV(37, UV)` 才能得到预期坐标。

```cpp
using E = EMaterialInput;
FMaterialSource Source{.Name="Island.VertexProgram"};
Source.Inputs = {
    {"Coordinates",E::UV,37}, {"Scale",E::Float}, {"Image",E::Texture2D}
};
Source.Varyings = {
    {"Tex",E::Float2,"GetUV(Coordinates)*vec2(GetValue(Scale),1.)"},
    {"Shape",E::Float,"world.x*world.x"},
    {"Swatch",E::Float3,"SampleLevel(Image,uv0,0.).rgb"}
};
Source.Surface = R"glsl(
    vec2 coord = GetVarying(Tex);
    vec2 gx = GetVaryingDx(Tex), gy = GetVaryingDy(Tex);
    vec3 color = SampleGrad(Image,coord,gx,gy).rgb * GetVarying(Swatch);
    surf.BaseColor = GetVarying(Shape)>0. ? color : color.bgr;
)glsl";
FMaterialSourceError Error;
auto Program = CompileMaterialSurface(Source,Error);
if (!Program) throw std::runtime_error(Error.Message());
FSurface S{Left};
S.Program = std::move(*Program);
if (!S.Bind("Scale",FShaderFloat4{2,0,0,0}) || !S.Bind("Image",Images.Albedo))
    return false;
```

`Shape` 插值的是三个顶点各自的平方值。直接写 `mp.WorldPos.x * mp.WorldPos.x` 会在插值之后才求平方，结果不同。直绘走硬件透视插值，[Resolve](../Plugins/Graphics/Features/MaterialResolveRenderFeature/Private/VisibilityResolve.h) 对每个三角形的三个角执行相同表达式，再重建透视插值和屏幕梯度。表面可直接使用 `GetVaryingDx`、`GetVaryingDy`。若在表面继续变换插值结果，采样时仍需传入与新坐标匹配的梯度。

- 每个声明给出唯一名称、`Float` 到 `Float4` 的类型和单条 GLSL 表达式。可读 `world`、`normal`、`uv0`、`time`、顶点通道、实例数值和显式 LOD 贴图。禁止依赖其他插值结果、图资源、屏幕梯度和模型载荷。位移和覆盖率也不能读取插值结果。
- 表面首次引用时才纳入[顶点程序](../Plugins/Graphics/Material/Public/Material/VertexFactories/Varyings.h)。多个值按顺序打包到四分量位置中，同一值不跨位置。上例的三个值占两个位置，数量可用 `Program.Inputs().VaryingPacks` 查询。声明但未引用的表达式和它独占的输入不消耗位置或绑定。插值位置仍受路径和设备限制。

## 从当前图读取场景快照

GPU Driven 材质可以按名字读取上游 Pass 的结果。比如让表面根据背景色、深度、天空和一张只读表决定外观。材质只保存名称、类型和计算逻辑。[每个视图](../Plugins/Graphics/Features/GeometryRenderFeature/Public/GPUDriven/View.h)在构图时绑定本图的资源句柄。以下片段取自[材质图资源测试](../Tests/Integration/GPUDrivenResourceTests.h)，其中蓝色用于标记读回不符合预期。

```cpp
using E = EMaterialInput;
FMaterialSource Source{.Name="Test.GraphRead"};
Source.Inputs = {
    {"SceneColor",E::GraphTexture2D}, {"Sky",E::GraphTextureCube},
    {"SceneDepth",E::GraphDepth}, {"LUT",E::GraphBuffer}
};
Source.Surface = R"glsl(
    vec3 c = SampleGraph(SceneColor,mp.ScreenUV,0.).rgb;
    vec3 sky = SampleCube(Sky,vec3(1,0,0),0.).rgb;
    bool valid = ReadBuffer(LUT,1u)==23u && ReadBuffer(LUT,32u)==0u
        && abs(SampleDepth(SceneDepth,mp.ScreenUV)-.75)<.001 && sky.b>.99;
    surf.BaseColor = valid ? c : vec3(0,0,1);
)glsl";
FMaterialSourceError Error;
auto Program = CompileMaterialSurface(Source,Error);
if (!Program) throw std::runtime_error(Error.Message());
FSurface A{Left};
A.Model = ESurfaceModel::Unlit;
A.Program = std::move(*Program);
```

这里的 `SceneColor`、`SceneDepth` 与 `LUT` 都由项目命名。上游 Feature 的 `OnRecord` 先在同一张图声明写入颜色和深度的 Pass、上传立方体六个面，再把这些结果及只读表交给视图。下例中 `ColorSnapshot`、`Depth`、`Sky` 是已声明的 `FRDGTextureHandle`。

```cpp
auto* View = Ctx.Blackboard->Find<Maho::GPUDriven::FView>();
if (!View) return Ctx.RequestAbort();
constexpr std::array Words{0u,23u};
const auto Table = Ctx.Builder.CreateTransientBuffer(
    {sizeof(Words),ERHIBufferUsage::Storage,ERHIMemoryUsage::CpuToGpu,"Test.Words"},
    std::as_bytes(std::span(Words)));
auto& Resources = View->Resources;
if (!Resources.Bind("SceneColor",ColorSnapshot)
    || !Resources.Bind("SceneDepth",Depth)
    || !Resources.Bind("Sky",Sky)
    || !Resources.Bind("LUT",Table))
    return Ctx.RequestAbort();
```

| 声明与访问 | 资源契约 |
| --- | --- |
| `GraphTexture2D` · `SampleGraph(name, uv, lod)` | 单层二维颜色纹理，显式 mip，LinearClamp。 |
| `GraphTextureCube` · `SampleCube(name, dir, lod)` | 六个正方形面的立方体纹理，显式 mip，LinearClamp。 |
| `GraphDepth` · `SampleDepth(name, uv)` | 单层二维深度纹理，NearestClamp，读取第 0 级原始深度。反向深度与线性化由使用方解释。 |
| `GraphBuffer` · `ReadBuffer(name, word)` | 非空只读 Storage 缓冲，字节数为 4 的倍数。按 32 位无符号整数索引，越界读返回 `0u`。 |

图资源只在 `Surface` 阶段可读。位移、覆盖率、自定义顶点表达式和深度、阴影绘制保持独立。当前项目材质通过 GPU Driven 直绘和 Resolve 接入这组资源，Forward 和 Sprite 未开放该能力。图纹理须可采样、单采样，颜色输入不接受整数格式。多重采样的上游结果应先解析到独立纹理。

[资源绑定](../Plugins/Graphics/Material/Public/Material/SurfaceResources.h)按程序的实际引用建立 RDG 读依赖。程序键包含图资源名、类型和索引。不同名称即使对应完全相同的计算，也不会误读另一份快照。每次构图使用新的资源表，换句柄无需重新编译。声明但未使用的输入不占绑定，仍需计入设备预算的是该程序、Pass 和顶点工厂合计使用的资源。

同一视图内不能重复绑定同名资源。图层掩码排除的程序可以不提供输入，可能被绘制的程序必须在构图时备齐资源，不能依赖稍后的 GPU 剔除。缺绑定、维度或类型不匹配、跨图旧句柄都会导致构图失败。禁止读取当前 Pass 的颜色附件、颜色解析目标或深度附件。需要当前画面做折射时，先由上游 Pass 生成独立快照，再在后续 Pass 采样。

## 编译和失败处理

公共前端失败时先读取 `FMaterialSourceError::Message()`，其中包含材质、阶段、字段，以及可用的行列信息。挂载失败先读取 `GetAttachError()`。挂载成功后由驱动线程推进 `IMaterialService::PumpAsyncCompilations`。用 `GetProgramState(&Diagnostic)` 区分 Pending、Ready、Failed 和 Unavailable。只有 Ready 可以开始绘制。查询不等待 GPU。Failed 时记录 `Section`、`Line`、`Message` 并停止提交该实现，Unavailable 时检查注册与挂载。按框架协议排空、卸载后再释放外部资源。模板名禁止空字符串和嵌入 NUL。

实例更新、同一张图多材质、直接绘制和解析路径的像素对照见[材质测试](../Tests/Integration/GPUDrivenSurfaceTests.h)。烘焙和物体速度见[运动测试](../Tests/Integration/GPUDrivenMotionTests.h)。图集色彩与透明度见[Forward 测试](../Tests/Integration/ForwardAtlasCases.h)。

[图资源测试](../Tests/Integration/GPUDrivenResourceTests.h)、[跨阶段插值测试](../Tests/Integration/GPUDrivenVaryingTests.h)与[间接命令测试](../Tests/Integration/GPUDrivenResolveProgramTests.h)分别验证资源、插值和实际分发范围。场景复现与数据见[材质程序验收](MaterialProgramsAcceptance.md)。
