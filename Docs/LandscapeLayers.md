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

## 验证

Windows 两个预设均构建 `MahoGPUDrivenBackendTests` 与 `MahoGPUDrivenTests`，运行 `ctest --preset windows-development -R '^Graphics[.]GPUDriven(Backend)?$' -V`，再换用 `windows-shipping`。

CPU 对照 4,096 个地块、两级 LOD 共 8,192 个候选，交替计时普通和涂绘构建。GPU 用 128×128 画面回读五层两张图，核对归一化、空白层、纹理细节、混合的 ORM、同屏相邻地块和交换提交顺序。直绘和可见性解析均参与测试。预热后连续 21 次核对像素、绘制数和几何驻留计数。CPU 计时从任务推进到提交被接受，排除之后的同步读回，不能当作 GPU 着色耗时。
