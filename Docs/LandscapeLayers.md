# 地形多层材质

同一份地形材质可绑定多组涂绘数据。Gameplay 的 `FLandscapeProxy` 保留高度图、材质和可选权重图组的资产身份。项目在装配几何后端时把这三项分别解析为高度源和表面行。材质前端生成一个常规表面程序。每个可见地块只提交所选 LOD 的一次地形绘制，层数只影响着色和资源成本。

## 声明与装配

`<Material/Landscape.h>` 提供不持有设备的编译步骤。使用已有材质的输入声明和 GLSL 计算体。下面以沙土、草和碎石为例，图 0 仅使用 R、G，图 1 仅使用 R。

```cpp
using namespace Maho;
FMaterialSource Source;
Source.Name = "Coast";
Source.Inputs = {{"Grass", EMaterialInput::Texture2D}, {"Sand", EMaterialInput::Float3}};
const std::array Layers{
    FLandscapeLayer{0, "surf.BaseColor = GetValue(Sand);"},
    FLandscapeLayer{1, "surf.BaseColor = SampleGrad(Grass, uv*8., dx*8., dy*8.).rgb;"},
    FLandscapeLayer{4, "surf.BaseColor = vec3(0.24); surf.Roughness = 0.85;"}
};
FMaterialSourceError Diagnostic;
auto Terrain = CompileLandscapeMaterial(Source, Layers, 0, Diagnostic);
if (!Terrain) return false;
```

`<GPUDriven/Landscape.h>` 将编译结果和外部图像绑定到材质行。这里的 `Paint0`、`Paint1`、`GrassImage` 是已注册的 `FSurfaceImage`。资产、材质实例和图组的 GUID 由项目分配。

```cpp
using namespace Maho::GPUDriven;
const std::array Controls{Paint0, Paint1};
std::string Error;
auto Tile = MakeLandscapeSurface(*Terrain, {MaterialId, WeightmapId}, InstanceId, Controls, Error);
if (!Tile || !Tile->Bind("Grass", GrassImage)
    || !Tile->Bind("Sand", FShaderFloat4{0.7f, 0.6f, 0.4f, 0})) return false;
Surfaces.push_back(std::move(*Tile));
// 在收集完所有表面后执行一次。Materials 与 Surfaces 必须同序。
const auto Bindings = CollectLandscapeBindings(Surfaces);
Input.LandscapeBindings = Bindings;
auto Scene = Backend->Build(Input, Error);
if (!Scene) return false;
```

- 所有地块可复用同一对 `(MaterialId, WeightmapId)`。不同配对使用独立的 `InstanceId`。未绑定、重复绑定、错行以及把多层表面误用于普通网格都会导致构建或绘制失败。无权重图的地块仍可直接查普通材质。
- `Build` 同步读取输入视图。挂接后，图像、描述、注册和采样槽由所有者保持到排空和卸载。控制图使用线性数据、有限权重和钳位采样器。外部所有者负责提供真实的描述和槽位。重涂应发布新的权重图组和实例身份，保留仍在使用的旧资源。图组变化只打断相应地块的对象历史。
- 生成的控制输入保留 `TerrainWeight` 前缀。每张图用地块 UV0 的显式梯度采样一次，通道号为 `4 * 图号 + 分量`。图号从零连续，通道可以稀疏。缺通道、sRGB 图或控制图数量错误直接拒绝。层数受材质前端索引、设备资源和目标着色器限制。
- 每像素只累加声明的通道。权重钳位到 [0,1] 后按总和归一化，总和为零时采用调用方指定的层数组下标。每个非零层从相同的表面和 AO 起算。线性混合基础色、自发光、AO、粗糙度和金属度。世界空间法线加权后重新归一化，抵消时保留原法线。
- 层体只负责表面计算。统一的 `Source.Surface` 在混合后处理着色模型和附加数据，覆盖率和位置偏移沿用材质的统一轮廓。计算体来自可信的材质源，目标着色器仍需通过编译。此路径不提供地形编辑、跨块接缝生成或按层独立位移。

## 多地块共用权重图集

地块的 UV0 各自覆盖 [0,1]，UV1 跟随高度图的采样网格。若把一张横向拼接的权重图直接绑定到相邻两块，两块都会从图集左端采到右端。高度、权重和细节纹理可能使用不同的打包布局。此时可给每张控制图指定一个材质 `Float4` 字段，逐行绑定当前地块的采样矩形。布局不同的控制图用不同字段，布局相同的图可以共用字段。

以下片段沿用上例的声明和装配顺序。第 0 张控制图使用图集，第 1 张仍使用整图。一个方向 63 个四边形对应 64 个权重样本。第二块从图集第 64 列开始，列号从零起算。

```cpp
Source.Inputs.push_back({"PaintWindow", EMaterialInput::Float4});
const std::array<std::string_view, 2> Windows{"PaintWindow", ""};
auto Packed = CompileLandscapeMaterial(Source, Layers, 0, Windows, Diagnostic);
if (!Packed) return false;

const FLandscapeWeightRegion Region{64, 0, 64, 64};
auto Mapping = Region.ScaleBias(Paint0.Desc.Width, Paint0.Desc.Height);
if (!Mapping) return false;
auto Row = MakeLandscapeSurface(*Packed, {MaterialId, WeightmapId}, InstanceId, Controls, Error);
if (!Row || !Row->Bind("PaintWindow", *Mapping)
    || !Row->Bind("Grass", GrassImage)
    || !Row->Bind("Sand", FShaderFloat4{0.7f, 0.6f, 0.4f, 0})) return false;
Surfaces.push_back(std::move(*Row));
```

- 窗口数组为空时沿用整图路径，既不分配窗口参数也不改变采样表达式。非空数组必须与控制图数量相同，空名称表示这一张用整图。非空名称必须指向已声明的 `Float4`。每张图仍只采样一次。
- `FLandscapeWeightRegion{X,Y,Width,Height}` 使用第 0 级纹素单位，包含左上角，不包含右下界。`ScaleBias` 按轴返回 `scale = (size - 1) / extent` 和 `bias = (origin + 0.5) / extent`，结果依次为两个缩放和两个偏移。零尺寸、越界矩形以及大于 2²³ 的图集边长会失败。单纹素方向缩放为零。调用方应传入所绑定图像的实际尺寸，直接写入材质向量时不会复核矩形。
- 着色器先将地块 UV 钳位到 [0,1]，再乘缩放并加偏移，使两端落在首尾纹素中心。显式横纵梯度只乘缩放。细节 UV、权重归一化、几何 LOD 与高度图布局保持原有规则。相邻地块要有连续的涂绘效果，仍需作者提供一致的边界权重。
- 线性过滤在第 0 级可按上述方式紧密拼接。多级图集需逐块生成低级纹理，并为实际使用的每级保留足够的边缘填充。整图降采样或宽过滤核可能引入邻块数据。无法保证隔离时应使用单级图或拆图。
- 不同窗口组合需要不同的权重图组身份与实例行，图像和采样槽可以共享。只改同一实例在现有图集中的取样区域时，可在两次提交之间调用 `SetSurfaceValue(InstanceId, "PaintWindow", {sx, sy, bx, by})`，所有引用该行的地块一起更新。该字段须仅用于可编辑的材质阶段。身份不变会保留几何历史，需要打断重涂历史时仍按前述规则发布新身份。

## 验证

Windows 两个预设均构建 `MahoGPUDrivenBackendTests` 与 `MahoGPUDrivenTests`，运行 `ctest --preset windows-development -R '^Graphics[.]GPUDriven(Backend)?$' -V`，再换用 `windows-shipping`。

CPU 对照 4,096 个地块、两级 LOD 共 8,192 个候选，交替计时普通和涂绘构建。GPU 用 128×128 画面回读五层两张图，核对归一化、空白层、纹理细节、混合的 ORM、同屏相邻地块和交换提交顺序。预热后连续 21 次核对像素、绘制数和几何驻留计数。CPU 计时从任务推进到提交被接受，排除之后的同步读回，不能当作 GPU 着色耗时。

图集用例给两块绑定同一对 4×1 线性控制图，两张图中的区域排列相反。第 1 张图只向右块贡献等权重的黄色。测试按理论混色值核对中央扫描线的 128 个像素，包含跨块的第 63、64 列。随后只将左块第 0 张图改为单纹素窗口，复用同一场景核对左右两块，右块颜色应保持不变。该用例覆盖第 0 级双线性过滤，不验证低级纹理的制作质量。

测试分别关闭和开启 `View.Visibility`。当前 GPUDriven 只对不透明刚体生成可见性 ID 并解析材质。纯地形场景在两种配置下均走高度场直绘。测试用 `Counts.HasVisibility` 核对这项边界。
