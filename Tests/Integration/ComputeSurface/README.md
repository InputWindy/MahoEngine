# 材质输出和依赖验证

沿用 [MaterialX 编译测试](../MaterialXCompilerTests.cpp) 与 [离屏像素测试](../MaterialXRenderTests.cpp)。前者验证实际生成的程序和字段，后者通过 AssetCompiler、VFS、Asset、GPU Driven 和两种透明合成方式读取最终像素。

## 在哪个阶段选择输出

| 输入 | 入口 | 返回的绑定 |
|---|---|---|
| 原生具名材质源 | [CompileMaterialSurfaceOutputs](../../../Plugins/Graphics/Material/Public/Material/SurfaceCompiler.h) | 在编译前选择位移、覆盖和表面。原生 GLSL 的表面计算整体保留，引用的顶点插值表达式随之进入程序。 |
| MaterialX XML | [CompileMaterialXOutputs](../../../Tools/AssetCompiler/Public/AssetCompiler/MaterialX.h) | 翻译前按目标表面字段选择。只遍历选定字段的上游，自定义层和模型限制仍执行检查。此入口仅供离线调用。 |
| 已编译程序或已加载的 SURF | [GetMaterialSurfaceDependencies](../../../Plugins/Graphics/Material/Public/Material/SurfaceDependencies.h) | 保留原有槽位和更新权限。查询可拆分位移、覆盖和整段表面。查询未提供的输出返回空。 |

例如，遮罩投影可请求 `ESurfaceOutput::Silhouette`，它包含 `Position | Coverage`。不透明度 `OpticalOpacity` 在透明合成阶段生效。宿主仍负责基础颜色、默认贴图、几何、实际采样位置及所用管线的固有依赖。调用方在准备计划时查询一次，随后按绑定表准备资源。旧程序可只命名部分字段，准备资源时还需考虑 `Inputs` 的原始槽位上界。`BaseUV` 还会报告作者直接读取的 `uv0`、`uv`、`mp.UV0` 和基础梯度。它不能授权删除宿主固定需要的 VF 属性。时间、视图与梯度标志对显式访问保守计数，不能单独据此判定整个像素能否复用或烘焙。

MaterialX 完整请求使用 `ESurfaceOutput::Surface`。直接请求位移和覆盖会失败。Unlit 把发光输入映射到 `BaseColor`，另可选光学不透明度。显式省略不透明度会生成不透明变体，需由使用方明确选择。部分输出使用独立名称和按首次使用压紧的绑定，禁止套用原始行的索引。已转换的 GLSL 片段没有独立的 CPU 数值解释器。

程序的 `Outputs` 保存当前变体承诺的输出集合。调用 `Program.Supports(Request)` 要求集合覆盖所有请求位。MaterialX 表面同时保留宿主默认轮廓，支持后续叠加形变。原生源按请求取子集时，保守执行的表面代码可能写了更多字段，调用者仅可依赖所请求的结果。对稀疏程序可查 `Textures` 与 `Values` 两个原槽位掩码，未引用的位置为假。独立轮廓消费者还可用 `GetMaterialSilhouetteDependencies` 仅检查位移和覆盖，调用方另行核对输出范围和原槽位的供应能力。

## 发布组合变体

用同一套 `CompileSingleFile` 或 `CompileDirectory`，可选配方只在同步调用期间借用。目录编译中的每个 MaterialX 源都会使用该配方。每个源仍使用原有路径和 GUID，若需让不同变体同时驻留，须分配独立的资产身份。

```cpp
using namespace Maho;
AssetCompiler::FMaterialXVariant Variant;
Variant.Outputs = ESurfaceOutput::BaseColor | ESurfaceOutput::OpticalOpacity;
Variant.Deformations = {{"offset.x=.015625;", .015625f}, {"offset.x=.015625;", .015625f}};
AssetCompiler::FCompileOptions Options;
Options.MaterialXVariant = &Variant;
auto Result = AssetCompiler::CompileSingleFile(File, SourceRoot, OutputRoot, Options);
```

手工构造文档时用 `Geometry::ComposeDeformedDocument` 同步更新具名源、程序、参数和纹理顺序。写入时会重新读取载荷并比较完整程序，包括轮廓、位移上界、插值、字段与输出范围。用新程序覆盖旧文档的 `Program` 而保留不一致的源，会在发布前失败。

外层资产格式和缓存键规则保持不变。完整普通表面保持 SURF v1 字节布局。内部 SURF v2 载荷保存输出范围、合成后具名位移源码与上界、覆盖和插值表达式。两种载荷均不保存 XML 或任意表达式图。仅支持带表面主体的网格文档。覆盖要求已有透明混合，纯轮廓程序和仅图内有效的资源不能作为这种成品保存。读取 v1 时按旧完整表面契约处理，曾用实验入口自行压缩后保存的部分输出须从原始源重新烘焙。

## 验收

启用桌面 AssetCompiler、MaterialX 和外部图形提供方后运行 `Integration.MaterialXCompiler`、`Integration.MaterialXAsset` 与 `Graphics.MaterialX`。

- 7 组原生阶段组合，检查跨阶段引用、死插值、独立的图资源、错误用途、旧数字槽位以及注释中的假引用。
- 6 个表面字段的 63 个非空子集，分别使用字面零与可覆盖的默认零。检查贴图、UV、参数、共享分支、透明输出和错误模型。固定零裁剪范围为已识别的字面值，无任意代码常量折叠。
- 另有 10 组底色权重用例。Standard Surface 的 `base` 和 OpenPBR 的 `base_weight` 映射为 Maho 底色乘数。权重为字面零时显式写出黑色并跳过底色分支。参数默认零时保留贴图、UV 和梯度。其他输出仍引用同一张图时，该图继续保留。
- 使用[双纹理材质](Fixture.h)分别选取底色和发光。两者的贴图和标量均落在各自的零号槽，部分变体在生成的绑定名中加入输出掩码。跨掩码的贴图与标量误绑会失败，完整程序仍使用 `tex0`、`param0`，作者的属性名不变。掩码只区分输出选择，调用方仍需核对文档与资源身份。
- 原生材质必须通过 `SampleLevel` 或 `SampleGrad` 读取声明的贴图。直接调用后端 `MAHO_SAMPLE_` 宏族时，编译器及已编译程序验证都拒绝，注释中的名字不计入依赖。
- 原完整资产验证压缩包加载和 SURF v1 字节往返。部分变体检查冷编译和热命中，改变位移上界或输出集合须重新编译。失效的位移和不兼容的程序不能覆盖旧结果。
- 实际绘制只请求底色的变体。另一个材质在离线打包时选择底色、光学不透明度和两步横移。运行时加载后检查原边界移出和新边界移入的像素、默认零时的透明黑、开启发光后的颜色、换色、相机移动、覆盖与 Alpha 和加权 OIT。热改参数期间着色器编译计数保持不变。缺失贴图、重复参数、已裁掉的参数、错误混合状态和对覆盖字段的热改写均须被拒绝。
