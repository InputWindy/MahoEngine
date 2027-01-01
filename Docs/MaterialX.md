# MaterialX 材质资产

## 先选入口

| 项目要做什么 | 从哪里开始 |
|---|---|
| 导入 DCC 表面，或用程序生成可复用的材质图 | 用自包含 `.mtlx` 和独立纹理。桌面 [AssetCompiler](../Tools/AssetCompiler/Public/AssetCompiler/AssetCompiler.h) 离线发布，游戏只读成品。 |
| 保留原表面，再叠加风摆等有序顶点位移 | 用 [FMaterialXVariant](../Tools/AssetCompiler/Public/AssetCompiler/MaterialX.h) 同时选择输出和形变。 |
| 直接写 GLSL，精确控制覆盖、顶点插值或读取当前渲染图的资源 | 用原生 [FMaterialSource](../Plugins/Graphics/Material/Public/Material/SurfaceCompiler.h) 和 `CompileMaterialSurface`。见[美术材质](ArtMaterials.md)与[组合位移](../Tests/Integration/ComputeDeform/README.md)。 |
| 只改颜色、数值或贴图 | 复用已有程序，按[实例绑定](../Plugins/Graphics/Features/GeometryRenderFeature/Public/GPUDriven/SurfaceDocument.h)填属性和贴图。要独立热改的实例应有独立材质身份。 |

两条编译路径共用 [FMaterialSurfaceProgram](../Plugins/Graphics/Material/Public/Material/SurfaceProgram.h)。先检查着色模型和目标管线能否表达所需外观。遇到未支持的活跃节点，记录节点、输入类型及预期像素，优先在项目导出端做等价转换，或用原生材质表达。新增共享语义须遵守[冻结边界](ArchitectureBaseline.md)。

## 从源文件到成品

把下面文档保存为 `Raw/Glass.mtlx`。玻璃读取必填的实例属性 `tint`，光学不透明度为 0.5，绘制端须装配半透明管线。

```xml
<materialx version="1.39">
  <geompropvalue name="color" type="color3">
    <input name="geomprop" type="string" value="tint"/>
  </geompropvalue>
  <surface_unlit name="surface" type="surfaceshader">
    <input name="emission_color" type="color3" nodename="color"/>
    <input name="opacity" type="float" value="0.5"/>
  </surface_unlit>
  <surfacematerial name="glass" type="material">
    <input name="surfaceshader" type="surfaceshader" nodename="surface"/>
  </surfacematerial>
</materialx>
```

在 Maho 根目录用 PowerShell 执行。离线环境需准备本地依赖缓存，并把环境变量 `MAHO_MATERIALX_ARCHIVE` 指向原始 `materialx-1.39.4.tar.gz`。[构建脚本](../Tools/AssetCompiler/Private/MaterialX/Dependencies.cmake)校验版本和 SHA-256。安装工具时一并分发 MaterialX 和 pugixml 许可。

```powershell
cmake --preset windows-shipping -DMAHO_BUILD_ASSET_COMPILER=ON -DMAHO_ASSET_MATERIALX=ON -DFETCHCONTENT_FULLY_DISCONNECTED=ON "-DMAHO_MATERIALX_ARCHIVE=$env:MAHO_MATERIALX_ARCHIVE"
cmake --build --preset windows-shipping --target MahoAssetCompiler
.\Binaries\Windows\x64\Shipping\MahoAssetCompiler.exe --input Raw --output Cooked --target neutral --ddc Cache --pak Scene.mpak
```

默认虚拟路径是 `/Content/Glass.masset`。把首次生成的 `.meta` 和源文件一同保存、移动，网格槽位和实例用 GUID 引用。材质与纹理应有不同输出路径。`CompileSingleFile` 解析引用，`CompileDirectory` 还会编译目录中的纹理。纹理 GUID 改变时引用方需要重建。同一 GUID 只更换像素时，重编纹理即可。

### DCC 把底色和透明度放在同一张 RGBA 贴图时

参考[测试中的 Film 源图](../Tests/Integration/MaterialXRenderTests.cpp)。用一个 `image<color4>` 节点，RGB 接 `standard_surface.base_color`，用 `extract` 取索引 3 的线性 Alpha。即使 RGB 按 sRGB 解码，Alpha 仍按线性值读取。两个输出共用同一节点时，生成一次采样。

- `image.file` 可直接填相对路径，也可用 `interfacename` 接所在图的静态 `filename` 输入。文件名在离线发布时解析成纹理 GUID。图输入和图像节点声明的色彩空间须相容，动态文件名、路径前缀和越出源根的引用会被拒绝。
- `standard_surface.opacity` 要求 `color3`。先将 Alpha 乘以可调的标量，再用 `convert` 将 `float` 扩成 `color3`。也可用 `combine3` 将同一个标量接到三个分量。还支持等值 RGB 字面量和 `luminance` 的灰度输出。可分通道修改的颜色即使默认值为灰色也会被拒绝，避免热改后丢失通道差异。
- 验证时检查[资产回读](../Tests/Integration/MaterialXAssetTests.cpp)的 GUID 和采样器，分别在排序 Alpha 和加权 OIT 下检查单层像素。测试图中 Alpha 为 `128/255`，把 `Sheet/fade` 从 0.5 调到 1，透明背景上的输出 Alpha 应从 `64/255` 变成 `128/255`，无需重编着色器。

## 只交付需要的输出

[命令行](../Tools/AssetCompiler/Private/Main.cpp)默认编译完整表面。需要专用变体时，在链接 `Maho::AssetCompiler` 的桌面工具里设置 `FCompileOptions::MaterialXVariant`。以下玻璃保留半透明混合，另加一次沿 X 轴的位移。调用方检查返回值的 `bSucceeded`，失败时记录 `Error`。

```cpp
#include <AssetCompiler/AssetCompiler.h>
#include <AssetCompiler/MaterialX.h>

Maho::AssetCompiler::FCompileResult CookGlass()
{
    using namespace Maho;
    AssetCompiler::FMaterialXVariant Variant;
    Variant.Outputs = ESurfaceOutput::BaseColor | ESurfaceOutput::OpticalOpacity;
    Variant.Deformations = {{"offset.x=.015625;", .015625f}};
    AssetCompiler::FCompileOptions Options;
    Options.MaterialXVariant = &Variant;
    return AssetCompiler::CompileSingleFile("Raw/Glass.mtlx", "Raw", "Cooked", Options);
}
```

- **选根和选输出。** 多材质文档用 `Variant.Material` 指定根。目录编译会把同一配方应用于每个 `.mtlx`。配方只在同步调用期间借用。不同变体若需同时驻留，分别分配路径和 GUID。只想检查转换结果，可直接用 `CompileMaterialXOutputs`，此时纹理仍是相对路径。
- **保持视觉语义。** 完整请求用 `ESurfaceOutput::Surface`。Unlit 将发光映射到 `BaseColor`，可另选 `OpticalOpacity`。省去后者会使玻璃变成不透明材质。MaterialX 选择表面字段，宿主提供默认位置与覆盖。显式位移由 [PrepareMaterialX](../Tools/AssetCompiler/Private/MaterialXAsset.cpp) 在翻译后组合。原生 `CompileMaterialSurfaceOutputs` 可选位移、覆盖和表面，选中任一表面字段会保留整段表面代码。
- **核对实际程序。** `Program.Supports(Request)` 检查所有请求位。[GetMaterialSurfaceDependencies](../Plugins/Graphics/Material/Public/Material/SurfaceDependencies.h) 对未提供的输出返回空。以当前变体的绑定表为准，不能套用另一变体的槽号。独立投影可按用途查询轮廓，稀疏槽保留原索引。宿主固定需要的几何和采样输入仍由管线决定。详见[材质变体与投影](../Tests/Integration/ComputeSurface/README.md)。

### SURF 版本与兼容性

外层资产仍为 `Maho.SurfaceDocument`，`SchemaVersion` 为 1。[编解码器](../Plugins/Graphics/Material/Public/Material/SurfaceAssetCodec.h)按内部载荷版本读取，运行时从具名源重建程序，不读取 XML。

| 内部载荷 | 适用范围 |
|---|---|
| SURF v1 | 普通完整表面保持原字节布局。旧实验性部分输出没有可靠掩码，须从原始源重新编译。 |
| SURF v2 | 保存输出掩码、组合后的具名位移源码和上界、覆盖及顶点插值表达式。项目手工组合文档用 [ComposeDeformedDocument](../Plugins/Graphics/Material/Public/Material/GeometryDeformation.h) 同步更新源、程序与绑定顺序。 |

两版都要求可重建的网格表面主体。[表面文档](../Plugins/Graphics/Material/Public/Material/SurfaceDocument.h)只支持不透明和半透明，带覆盖代码的文档要求半透明。纯轮廓程序及仅当前渲染图有效的资源不能这样保存。写入时会回读并核对完整程序，源与程序不一致会失败。缓存键包含载荷摘要，命中前仍校验源图和纹理引用。升级时配套重编公共头的消费者与动态模块，旧 `.mmat` 继续使用原格式。

## 运行时接入

1. **加载文档。** 链接 `Maho::SurfaceAsset`，装配 VFS 与 Asset。在首次预取前用 `Assets.RegisterFactory(EAssetType::Material, std::make_shared<FSurfaceAssetFactory>())` 注册[解码工厂](../Plugins/Graphics/Material/Public/Material/SurfaceAsset.h)并检查返回值。挂载并扫描内容后按 GUID 调用 [LoadAsync](../Plugins/Asset/Public/Asset/IAsset.h)，由主线程在同步点调用 `PumpCompleted`。
2. **核对依赖。** 材质 `Ready` 表示 CPU 文档可用。将 `GetAsset(Handle)` 转为 `std::shared_ptr<const FSurfaceAsset>`，持有对象期间使用 `GetDocument()`。Asset 只预取已登记的一跳依赖，网格预取材质后仍需显式加载材质。逐张核对纹理 GUID、层级、色彩空间、采样器和 GPU 上传。
3. **生成绘制行。** 在 GPU Driven 路径调用 `BindSurfaceDocument`。数值按 `FSurfaceParameter::Property` 填写，纹理按 `FSurfaceTexture::Name` 绑定。漏填必需值、重复绑定或混合方式冲突都会失败。把 `Program.Silhouette.MaxDisplacement` 交给场景构建。只热改 `IsEditable()` 允许的值，位移和覆盖读取的值保持不可变。见[几何接入](../Plugins/Graphics/Features/GeometryRenderFeature/README.md)。
4. **释放。** 不再需要驻留依赖时，逐个归还有效句柄并检查 `Release` 结果，失败和取消也要归还。不要在解码线程或完成回调里递归等待。卸载提供工厂的模块前先停提交、排空请求、释放并回收对象。游戏运行时无需链接 MaterialX 或 AssetCompiler。

## 语言边界

- 自包含 UTF-8 MaterialX 1.38 或 1.39。支持 `surface_unlit`，以及可映射到 DefaultLit 的 `standard_surface` 和 `open_pbr_surface` 输入子集。底色权重、发光强度为字面零时可裁掉对应颜色分支，可覆盖的默认零仍保留依赖。DefaultLit 固定介质折射率 1.5。其他正的常量折射率仅在预览 API 显式允许近似时接受。未实现的清漆、透射、次表面、薄膜等层启用时拒绝。见[表面映射](../Tools/AssetCompiler/Private/MaterialX/Surface.cpp)。
- [节点实现](../Tools/AssetCompiler/Private/MaterialX/Operations.cpp)覆盖图接口、几何属性、顶点色、二维 UV、贴图、世界空间输入、通道组合、算术、混合、分支与二维变换等。世界位置使用快照相对原点。图接口属性用图内路径，几何属性用外部名称。跨来源同名或声明冲突时拒绝。
- 纹理引用须位于源根内。线性或 sRGB 声明须与纹理侧车一致。支持相同 U/V 模式的周期、钳位、域外常量，以及最近点和线性过滤。拒绝三分量纹理坐标、依赖其他纹理读取的坐标、外部包含和自定义实现库。DCC 特有颜色管理、图集和预乘过滤顺序需在项目端核对。
- [XML 预检](../Tools/AssetCompiler/Private/MaterialX/XmlPreflight.cpp)限制为 4 MiB、32,768 个元素、64 层结构，图遍历活动栈最多 96 项。单段代码最多 120,000 字节，具名输入最多 1,024 个，载荷最多 8 MiB。只部署可信来源的程序，格式检查不提供代码沙箱。

## 复核

在上述 Windows 配置下开启 `BUILD_TESTING` 和 `MAHO_TEST_EXTERNAL_PROVIDERS`，确认有 Vulkan 设备和几何绘制目标。以下为三项无头测试。

```powershell
cmake --preset windows-shipping -DBUILD_TESTING=ON -DMAHO_TEST_EXTERNAL_PROVIDERS=ON
cmake --build --preset windows-shipping --target MahoMaterialXCompilerTests MahoMaterialXAssetTests MahoMaterialXRenderTests
ctest --preset windows-shipping --output-on-failure --no-tests=error -R '^(Integration\.MaterialX(Compiler|Asset)|Graphics\.MaterialX)$'
```

### 2027-01-01 · Windows x64 Shipping

[交付验收](ComputationDeliveryAcceptance.md)包含以下三项。项目接入时用自己的源图、纹理和机位补做同样的检查。

| 用例 | 项目检查 |
|---|---|
| [前端](../Tests/Integration/MaterialXCompilerTests.cpp) | 对照 DCC 导出的有效分支。核对固定零和可覆盖零，确认仅有底色的程序拒绝发光请求。 |
| [资产](../Tests/Integration/MaterialXAssetTests.cpp) | 核对冷编译、热命中与重载。改输出集合或位移上界须失效，错误程序不得覆盖上一份成品。验证 v1 字节往返和 v2 组合重建。 |
| [像素](../Tests/Integration/MaterialXRenderTests.cpp) | 从压缩包加载后检查两步位移造成的边界变化、透明混合、相机移动和热改色。项目另需对照实际目标平台与参考图。 |

### 2026-12-29 · Windows x64 历史实测

Development 动态和 Shipping 静态各通过 199/199 项，六项专项在两种配置下各连续通过 5 轮。各测试单独启进程，依次运行。下表是各轮中位数。数据为本机观测，用于发现数量级回退。

| 测量项 | Development | Shipping |
|---|---:|---:|
| 32 层共享子图首次编译，含声明库初始化 | 12.91 ms | 11.28 ms |
| 同一文档预热后 257 次编译 P50 / P95 | 443.5 / 488.7 μs | 413.7 / 463.7 μs |
| 小材质和单像素纹理从请求到完成，含首次取消重试和排空 | 0.603 ms | 0.603 ms |
| 缓存命中、归还、交付回调，1,024 次的单次均值 | 0.256 μs | 0.240 μs |

- [前端回归](../Tests/Integration/MaterialXCompilerTests.cpp) 每轮交替提交非法与合法输入，512 份并行编译的输入与串行输出一致。5,951 字节文档生成 1,412 字节表面程序。另测 58 类运算共 690 份 XML，683 份有效表面通过 GLSL 编译，5 份非法输入和 2 份三分量 UV 按预期拒绝。22 组及 5 个边界样例的 SPIR-V 均通过校验。编译与校验未覆盖每个算子的像素结果。
- [Asset 依赖回归](../Tests/Integration/WorldAssetTests.cpp) 覆盖网格预取升级、重复 GUID、重登记、缓存重取、失败重试、取消、互相引用和并发借还。另测工厂析构时回查 Asset、旧身份文件、损坏数据和配置隔离。Development 单独关闭 MaterialX 后旧数据可编译，禁用 AssetCompiler 的最小宿主可独立构建运行。
- 浮空岛取两份经核对的材质图和 77 张云片。Shipping 以 VFS 从未压缩的包读入两个表面与两张纹理的全部层级，四组分别约 27.3 至 28.7 ms。该时间包含 IO 和 CPU 解码，不含 GPU 上传。使用原透视机位 1,152 × 768，GPU Driven 排序 Alpha 每组 16 帧，首末帧读回一致，预热后新增编译 0 次，RHI 验证错误 0 次。每组后 15 帧平均耗时 3.82 至 3.96 ms，包含等待、读回和写盘。
- 对照 Cycles 的线性 RGB，在覆盖并集内将通道换算到 0–255。原图与 PNG 直接入库的平均绝对误差为 2.079。只调整图集 UV 表达为 1.831，只还原预乘过滤顺序为 1.636，两项都做为 1.131。两项适配在仓库外的导出端完成。后者全图有 11,238 个像素的最大通道差超过 8，其中 11,059 个在逐像素交点与按中心排序的 CPU 对照间也相差超过 8。剩余偏差与透明排序高度相关。
- 这组测试不覆盖整岛。另两份 OpenPBR 图以 1.47 的折射率被严格模式拒绝，未生成资产。允许预览近似时编译成功，未验证其像素。MaterialX 前端无法恢复 DCC 未导出的节点，导出完整性需独立检查。其他平台本轮未实测。
