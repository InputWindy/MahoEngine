# 通用 Shader 参数

一份 C++ 声明供着色器编译、管线创建、RDG 依赖推导和录制使用。调用方决定输入、输出、绘制和派发的内容。图形后端只接收已确定的布局、资源和命令。

## RenderFeature 和每个 Pass 的参数

一个 Feature 可含多个 Shader。共用绑定按资源语义组成参数块，具体 Shader 用 `MAHO_INCLUDE_SHADER_PARAMETERS` 嵌入所选块。布局完全相同时可以复用整份声明。[前向着色](../Plugins/Graphics/Features/ForwardRenderFeature/Public/ForwardRenderFeature/ForwardRenderFeature.h) 与 [延迟解析](../Plugins/Graphics/Features/LightingRenderFeature/Public/LightingRenderFeature/LightingResolve.h) 的光照输入不同，都能通过 `typename TSampling::FParameters` 选取同一个阴影采样契约。

| 当前视图选中的策略 | 阴影参数块 |
|---|---|
| [FNoShadow](../Plugins/Graphics/Features/ShadowRenderFeature/Public/ShadowRenderFeature/Sampling.h) | 空 |
| [FCSMSampling](../Plugins/Graphics/Features/ShadowRenderFeature/Public/ShadowRenderFeature/CSMSampling.h) | `CascadeData`、`CascadeDepth` |
| [FVSMSampling](../Plugins/Graphics/Features/ShadowRenderFeature/Public/ShadowRenderFeature/VSMSampling.h) | [FSamplingInputs](../Plugins/Graphics/VirtualShadowMap/Public/VirtualShadowMap/Sampling.h) 中的 `VsmData`、`VsmPageTable` 和 `VsmPhysicalDepth` |

管线可同时编入多套策略。CPU 侧的 `std::variant` 每个视图只存一个活动值。声明光照 Pass 时访问这个值，选取对应的着色器变体并填入采样参数。未选策略不产生资源绑定，也不会给这次 Pass 增加 RDG 资源依赖。硬件能力按所装配的 Feature 合并，和单次 Pass 的参数布局分别计算。

[间接光](../Plugins/Graphics/Features/GIRenderFeature/Public/GIRenderFeature/IndirectParameters.h)提供卡片和天空块，[光源筛选](../Plugins/Graphics/Features/LightCullingRenderFeature/Public/LightCullingRenderFeature/LightParameters.h)提供局部光表和筛选结果。分簇只读取灯表中的包围球和分桶用的视图常量。MegaLights 与[延迟光照](../Plugins/Graphics/Features/LightingRenderFeature/Public/LightingRenderFeature/LightingResolve.h)共享表面解码，分别绑定采样和光照常量。未启用局部光时不绑定局部光表。开启桌面 Bloom 时，[提亮、模糊和显示变换](../Plugins/Graphics/Features/PostProcessRenderFeature/Private/PostProcessShaders.h)各自声明使用的参数。

### 材质像素输入和 Pass 绑定

默认 GPU Driven 的输入是 [FSurface](../Plugins/Graphics/Features/GeometryRenderFeature/Public/GPUDriven/Surface.h) 的参数和贴图。`FPrograms::Register` 调用 `MakeMaster` 创建管线定义的主材质，按行填入实例。该入口不会直接运行外部场景的任意 Shader。Material 服务允许项目通过 [FMaterialAsset](../Plugins/Graphics/Material/Public/Material/MaterialIR.h) 提交符合模板的代码块，也支持注册着色模型和 Pass 模板。实际保留哪些源场景计算取决于项目如何转换内容、所选的模板和每条绘制路径。

- 当前内置着色模型由 [MaterialGlslEmitter](../Plugins/Graphics/Material/Private/MaterialGlslEmitter.cpp) 输出 GLSL 的 `FMaterialPixelParams` 与 `FMaterialSurfaceOut`。前者含世界位置、世界法线、UV0、顶点色和实例行号。各模板用实际的插值结果构造 `mp`。例如 [Sprite](../Plugins/Graphics/Features/SpriteRenderFeature/Private/Batch.h) 使用屏幕像素位置和固定法线，[网格直接着色](../Plugins/Graphics/Features/GeometryRenderFeature/Private/Programs.cpp) 使用世界空间位置和法线，`InstanceId` 填材质行号。两者目前都用白色顶点色。这些逐像素值不占用独立的描述符。
- 材质作者在 `FMaterialAsset::Params` 声明参数。`PARAM_BaseColor` 按当前实例读数，`PARAM_FOR_BaseColor(row)` 显式指定材质行。[可见性缓冲的解析 Shader](../Plugins/Graphics/Features/MaterialResolveRenderFeature/Private/VisibilityResolve.h) 从像素标识还原三角形、UV 和法线，直接按行读材质，和网格直绘分别实现表面计算。改表面算法时要同时检验这两条路径。
- [网格 Pass](../Plugins/Graphics/Features/GeometryRenderFeature/Private/Programs.h) 的 `FOpaqueParameters` 嵌入视投影和太阳参数，另有 `VisibleRows`。通过 [FMaterialPassBindingLayout::FromParameters](../Plugins/Graphics/Material/Public/Material/MaterialTemplates.h) 合并选中 VertexFactory 的只读输入。这套 C++ 绑定描述不生成逐像素的 `mp`，也不替代材质行表。

## 从 C++ 到计算 Pass

下面的片段使用已初始化的 RHI 和 RDG。宿主借用 `IShaderCompiler`、`IRDGService`，在首次使用前完成编译和管线准备。图内输入是已有生产者写入的单采样二维纹理。输出是同尺寸的具名目标，提前用 `RDG.CreateOrResizeRenderTarget` 创建，格式为 RGBA8 UNorm，用途含 `Storage`。作为下一张图的采样输入时还需 `Sampled`，需要读回时增加 `TransferSrc`。

```cpp
#include <RDG/IRDG.h>
#include <ShaderCompiler/IShaderCompiler.h>

using namespace Maho;

struct FExposureCS
{
    static constexpr FShaderGroupSize GroupSize{8, 8, 1};

    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_2D(Input, NearestClamp)
        MAHO_WRITE_TEXTURE_2D(Output, R8G8B8A8_UNorm)
        MAHO_SHADER_VALUE(float, ExposureEV)
    MAHO_END_SHADER_PARAMETERS()

    static constexpr auto Source = R"(#version 450
#include <Maho/Parameters.glsl>
void main()
{
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(p, imageSize(Output)))) return;
    vec4 c = texelFetch(Input, p, 0);
    imageStore(Output, p, vec4(c.rgb * exp2(Params.ExposureEV), c.a));
})";
};

TComputePipeline<FExposureCS> Prepare(IShaderCompiler& Compiler,
                                      IRDGService& RDG, std::string& Error)
{
    auto Shader = Compiler.Compile<FExposureCS>(Error);
    if (!Shader) return {};
    return RDG.Pipelines().GetOrCreateComputePipeline(Shader);
}

bool AddExposure(FRDGGraphView& Graph, const TComputePipeline<FExposureCS>& Pipeline,
                 FRDGTextureHandle Hdr, FRHIExtent2D Size, float EV)
{
    return Graph.AddPass("Exposure", Pipeline, FExposureCS::FParameters{
        .Input = Hdr, .Output = Graph.ImportRenderTarget("Exposure.Output"),
        .ExposureEV = EV
    }, Dispatch2D(Size));
}
```

项目侧推进自己的任务系统，在同一张图中先声明输入的生产者，再调用 `AddExposure`。下面展示一次性工具的收尾方式。连续渲染可以保留执行凭证，稍后检查结果。

```cpp
// Pipeline 已经准备好，Hdr 是当前 Graph 的逻辑句柄。
if (!Pipeline.IsValid() || !AddExposure(Graph.View(), Pipeline, Hdr, Size, EV))
    return false;
const auto Execution = Graph.Execute(Tasks);
if (!Execution) return false;
Tasks.Wait(Execution.Task);
if (Execution.GetStatus() != ERDGSubmitStatus::Accepted)
{
    const auto Failure = Execution.GetFailure();
    const auto Submit = Execution.GetSubmitResult();
    // 在这里记录失败的阶段、Pass、录制错误、提交状态和呈现结果。
    return false;
}
return true;
```

等待任务只保证 CPU 提交过程结束。GPU 完成检查使用提交结果的 `Frame`，或使用 RDG 管理状态和完成点的 `ReadbackRenderTarget`。同一 Builder 只执行一次，多个 Builder 可以并行声明。每次服务使用都要由有效借用覆盖。完整运行示例和像素断言见 [ShaderParametersTests.cpp](../Tests/Integration/ShaderParametersTests.cpp)。

## 字段和约束

每个标记字段单独占一行。宏产生普通聚合字段和编译期成员指针，未标记字段保留为 CPU 数据。字段名在展开后的着色器中必须唯一。不要用 `Params` 或以 `gl_` 开头的名字。

| C++ 声明 | 着色器用法 | 访问规则 |
|---|---|---|
| `MAHO_SHADER_VALUE(float, EV)` | `Params.EV` | 另支持 32 位有符号及无符号整数、`FShaderFloat2/3/4`、列主序 `FShaderMatrix4`。按 GPU 字段偏移写入，忽略 C++ 结构体填充 |
| `MAHO_SAMPLED_TEXTURE_2D(Image, LinearClamp)` | `texture(Image, UV)` | 单层单采样二维纹理，浮点采样。纹理格式须支持选择的过滤方式 |
| `MAHO_SAMPLED_UINT_TEXTURE_2D(Visibility, NearestClamp)` | `texelFetch(Visibility, p, 0).xy` | `usampler2D`，支持 `R32_UInt` 和 `R32G32_UInt`。整数只允许 `NearestClamp` 或 `NearestRepeat` |
| `MAHO_SAMPLED_TEXTURE_CUBE(Sky, LinearClamp)` | `textureLod(Sky, Direction, Lod)` | 整个单采样浮点立方体。六个正方形面，描述符层数允许 1 或 6。不能绑定二维纹理或存储图像 |
| `MAHO_SAMPLED_TEXTURE_3D(Clipmap, LinearClamp)` | `texture(Clipmap, UVW)` | 单采样体纹理。整数页表用 `MAHO_SAMPLED_UINT_TEXTURE_3D` |
| `MAHO_READ_TEXTURE_2D(InImage, R32_SFloat)` | `imageLoad(InImage, p)` | 计算只读存储图像，要求 `Storage` 用途。体纹理用 `MAHO_READ_TEXTURE_3D` |
| `MAHO_WRITE_TEXTURE_2D(OutImage, R8G8B8A8_UNorm)` | `imageStore(OutImage, p, c)` | 计算只写。原地读写用 `MAHO_READ_WRITE_TEXTURE_2D`。体纹理用 `MAHO_WRITE_TEXTURE_3D` 或 `MAHO_READ_WRITE_TEXTURE_3D` |
| `MAHO_UNIFORM_BUFFER(Globals, 4)` | `Globals[3].x` | 从偏移 0 读取 4 个 std140 的 uvec4，实际范围至少 64 字节 |
| `MAHO_READ_BUFFER_U64(Pairs)` | `Pairs[i]` | std430 的 uint64_t 数组。写与读写对应 `MAHO_WRITE_BUFFER_U64`、`MAHO_READ_WRITE_BUFFER_U64`，字节数须为 8 的正整数倍。着色器在参数头前启用 64 位类型。使用缓冲原子前检查 `bShaderBufferInt64Atomics`，启用 GL_EXT_shader_atomic_int64 |
| `MAHO_READ_BUFFER(Data)` | `Data[i]` | std430 的 uint 数组。写和读写分别用 `MAHO_WRITE_BUFFER` 和 `MAHO_READ_WRITE_BUFFER` |
| `MAHO_INCLUDE_SHADER_PARAMETERS(T, Name)` | 直接使用子字段名 | 按值嵌入 |
| `MAHO_SHARED_PARAMETERS(T, Name)` | 直接使用子字段名 | 指向同一张图中 `Graph.AllocObject<T>()` 分配的只读快照 |

- 每个着色器阶段使用一次虚拟包含 `#include <Maho/Parameters.glsl>`。计算程序使用 `Source` 或 `SourceFile`，图形程序分别使用 `VertexSource` 和 `FragmentSource`，两者也可分别使用文件版本。文件由 VFS 读取。手写资源槽、常量块和工作组大小会使编译失败。
- 编译器按优化后各阶段实际使用的资源取并集，分资源类型压紧逻辑槽。未使用的资源不会阻止上游 Pass 被裁剪。常量偏移在各阶段一致。类型化光栅程序不允许活动的存储图像或可写缓冲。当前默认编译器产生 SPIR-V，RHI 后端检查设备格式和能力。
- 编译结果只读。准备好的管线按值保存实际绑定和所属缓存代次，无需保留编译器或源代码。RDG 重新初始化后必须重新取得管线。替代编译器须保证阶段、工作组、活动字段、二进制及布局一致。
- `AddPass` 在声明时验证句柄、用途、附件、采样数、共享参数归属和布局，失败会标记图构建失败。参数按值冻结，可传入右值转移大数组。普通 CPU 字段中的借用和回调捕获仍由调用方负责。录制只能读取冻结输入。
- 一个计算 Pass 派发一次。用 `DispatchThreads`、`Dispatch2D` 或声明 `MAHO_INDIRECT_BUFFER` 后调用 `DispatchIndirect`。工作组数量向上取整，边缘线程须检查边界。依赖另一轮派发结果时拆成多个 Pass。图级屏障不解决同一派发内线程间的数据竞争。
- `AsyncCompute` 只是图编排的许可，队列分配与跨图依赖由 RDG 决定。复制、清除、特殊命令仍可使用显式 Pass 声明。

### 逐级生成 mip

采样字段传入整张纹理的逻辑句柄。计算存储图像字段使用 `FRDGStorageImage{Texture, MipLevel}`，只传纹理句柄时选择 mip 0。读写声明的格式、维度和实际资源必须对应。下面用同一张 `Storage` 纹理的两个不同 mip 做下采样。

```cpp
MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
    MAHO_READ_TEXTURE_2D(Input, R32_SFloat)
    MAHO_WRITE_TEXTURE_2D(Output, R32_SFloat)
MAHO_END_SHADER_PARAMETERS()

// 0 < Mip < Desc.MipLevels，上一层已由前序 Pass 写入。
FParameters Params{{Pyramid, Mip - 1}, {Pyramid, Mip}};
```

每级各用一个 Pass，图根据读写关系插入屏障。读写同一 mip 时使用单个读写字段，并由着色器确保各线程访问安全。RDG 拒绝越界 mip 和同一可写 mip 的多个绑定。状态和依赖仍按整张纹理跟踪，同一 Pass 不能对它混用采样与存储两种状态。调用方须确保实际读取的各 mip 内容已就绪。

## 光栅 Pass、材质和 UI

光栅 Pass 通过 `MAHO_RENDER_TARGET_BINDING_SLOTS()` 声明一组 `RenderTargets`。下面沿用 [FBlit 的着色器](../Tests/Integration/ShaderParametersTests.cpp)。它采样 `Input`，乘上 `Tint` 后写到片元输出位置 0。输入和输出尺寸相同。准备管线的代码只在初始化或着色器变化时调用。

```cpp
MAHO_BEGIN_PASS_PARAMETERS(FBlitPass)
    MAHO_INCLUDE_SHADER_PARAMETERS(FBlit::FParameters, Shader)
    MAHO_RENDER_TARGET_BINDING_SLOTS()
MAHO_END_PASS_PARAMETERS()

TGraphicsPipeline<FBlit> PrepareBlit(IRDGPipelineCache& Cache,
    const TCompiledShader<FBlit>& Shader)
{
    FRHIGraphicsPipelineState State{};
    State.CullMode = ERHICullMode::None;
    State.bDepthTest = State.bDepthWrite = false;
    return Cache.PrepareGraphicsPipeline(Shader, State);
}

bool AddBlit(FRDGGraphView& Graph, const TGraphicsPipeline<FBlit>& Blit,
    FRDGTextureHandle Input, FRDGTextureHandle Output)
{
    FBlitPass P{};
    P.Shader = {Input, {1.f, 1.f, 1.f}};
    P.RenderTargets[0] = {Output, ERHILoadOp::Clear};
    return Graph.AddPass("Blit", Blit, std::move(P),
        [](FGraphicsPassContext& Cmd) { Cmd.Draw(3); });
}
```

- **准备**　`PrepareGraphicsPipeline` 复制着色器、顶点输入和固定状态。`IsValid()` 表示参数已备好。物理管线能否创建还取决于附件和设备。
- **声明**　`AddPass` 按值冻结附件，根据实际纹理推导颜色数量、各槽格式、深度模板格式及采样数。颜色槽从 0 连续填写，索引对应片元输出位置。只写深度时仅填 `P.RenderTargets.DepthStencil`。同一子资源不能重复充当附件。各附件选中 mip 的尺寸和采样数须一致。层与 mip 选择影响实际视图，依赖仍按整张纹理跟踪。
- **读写**　保留已有内容用 `Load`，清除用 `Clear`，不需要旧内容且完整覆盖时可选 `DontCare`。后续还要读取结果时保留 `Store`。深度与模板各有加载和存储操作。只读深度可同时采样，需声明两种用途、禁用深度和模板写入并避免清除。对整数颜色执行 `Clear` 时所有分量须在 [0, 2³²) 内。颜色多重采样可设置 `P.RenderTargets[0].ResolveTexture`，目标必须同格式、同尺寸、单采样。计算写入继续使用 `MAHO_WRITE_TEXTURE_2D`。
- **执行**　`Execute` 裁剪之后，驱动线程只为存活的类型化光栅 Pass 查找或创建管线，然后并行录制。相同着色器和有效状态下，兼容布局复用管线。换纹理、尺寸、mip、层、清除色、加载和存储操作或解析去向都不会单独增加 PSO。创建失败会中止这张图，之前成功的变体仍可使用。
- **动态材质**　`Graph.AddPass(Name, Slots, SetupFn)` 在声明时将 `IRDGPassBuilder&` 和推导出的 `const FRHIRenderTargetLayout&` 传给 `SetupFn`。在此选择材质变体并返回录制回调。RDG 统一登记附件并开始和结束绘制，回调绑定管线、资源并绘制。`Graph.GetRenderTargetLayout(Slots)` 可单独查询布局。材质服务自行管理异步编译和预热，声明期主动请求的材质变体不受类型化 Pass 延迟创建机制约束。

`MAHO_VERTEX_BUFFER(0, Vertices)` 与管线顶点输入对应。`MAHO_INDEX_BUFFER(Indices)` 使用 32 位索引，16 位索引显式使用 `MAHO_INDEX_BUFFER_16`。间接参数必须声明为间接读。绘制回调通过 `FGraphicsPassContext` 设置视口、裁剪、动态模板参考值及 Draw 命令。它不能切换管线或注入屏障。

[UIRenderFeature](../Plugins/Graphics/Features/UIRenderFeature/Private/UIRenderFeature.cpp) 在一个光栅 Pass 中声明投影、顶点、索引、目标和一个 `MAHO_DRAW_LIST(FBatch, Batches)`。图会收集所有批次的纹理依赖。录制遍历冻结后的 `P.Batches`，用 `Cmd.BindDrawParameters(Batch)` 绑定当前批次的字段。传入复制品或来自其他 Pass 的批次会失败。连续相同纹理可复用绑定。

[Material](../Plugins/Graphics/Material/Public/Material/MaterialTemplates.h) 用 `FMaterialPassBindingLayout::FromParameters<P>(Factory, bBindless)` 生成布局。各类槽位依次分给 Pass 字段、工厂字段和材质资源。顶点流和索引流走固定输入。字段重名、保留名、写入型几何资源或槽位超限都会使布局无效。布局和生成代码参与 DDC 校验。同一模板和工厂组合的不同材质变体保留相同的槽位。

相关契约见 [RHI](../Plugins/Graphics/RHI/README.md) 和 [RDG](../Plugins/Graphics/RDG/README.md)。

## VertexFactory

项目按需注册 [IMaterialVertexFactory](../Plugins/Graphics/Material/Public/Material/VertexFactory.h)。每种几何布局和取数方式共享一个只读工厂，由注册方保活至成功注销。Pass 模板在 `ShouldCompile` 中选择允许的组合，组装 Shader 时先写入 `ParameterAbiGlsl`，再写入 `VertexFactoryGlsl`。项目可以用 `TMaterialVertexFactory<P>` 定义专有顶点格式。CPU 上传数据、图内句柄和服务借用均不保存在工厂内。

[通用工厂](../Plugins/Graphics/Material/Public/Material/VertexFactories.h) 统一生成 `GetVertexFactoryOutput(uint vertexId, uint instanceId)`。结果含本次及上次世界位置、世界法线、带手性的切线、两组 UV、颜色和材质表索引。Pass 负责投影、插值与着色。

| 工厂 | 几何来源与约定 |
|---|---|
| Local | 静态、动态或合并网格共用 48 字节顶点和 32 位索引，按 Section 传入对象变换与材质行 |
| Instanced | 实例网格和植被共用静态流，按绝对实例号读取对象表 |
| Skin | 64 字节顶点，四个骨骼索引和权重，读取当前与上次骨骼矩阵 |
| Spline | 静态流沿两次 Hermite 曲线变形，通过局部微分变换法线和切线 |
| Landscape | 索引生成网格坐标，读取同一张高度图的第 0 级，按相邻采样计算法线 |
| Sprite | 按实例读取精灵记录，用 `Draw(6, count, 0, first)` 展开四边形 |
| Quantized、QuantizedSpline | 32 位硬件索引，顶点号已含基址。刚体另取对象表，样条使用同一 Hermite 实现 |
| QuantizedGPUScene | 按可见项取索引和量化顶点，非索引绘制或计算调用 |
| GPUScene | 按可见项读取对象、Section、索引和顶点 |
| Meshlet | 按可见项读取网格簇，用局部三角形字节索引和顶点重映射表取数 |
| Deformed | 读取上游已生成的变形顶点，包括上次局部位置 |

后四种支持 Vertex 和 Compute 两个阶段。图形绘制时从顶点号 0 开始，实例号已经包含起始实例偏移。Compute 由调用方提供对应的角点序号和可见项序号。上游负责可见性、LOD、Section、实例级材质覆盖和上传范围校验，确保矩阵可逆、样条正则、索引和骨骼表访问合法。RDG 校验声明与资源，不读取 GPU 缓冲区内容。

### 量化顶点与深度

[Quantized.h](../Plugins/Graphics/Material/Public/Material/VertexFactories/Quantized.h) 中的 `FQuantizedVertexLayout::Make` 检查 32 位字寻址、容量和域数，并返回 GPU 字节数。调用方还须检查设备的存储缓冲区范围，验证索引及域编号。单个只读 `VFVertices` 缓冲按以下顺序存放，小端，所有起始偏移都以 32 位字为单位。

| 数据 | 大小及含义 |
| --- | --- |
| 表头 | 16 字节，依次指向法线、UV、切线、域表。切线偏移为零表示无该流 |
| 位置 | 从第 4 个字开始。每顶点 8 字节，前三个 UNorm16 表示盒内 XYZ，第四个 uint16 为域号 |
| 法线与 UV | 两条独立的 4 字节流。八面体法线使用 SNorm16×2，UV 使用二进制半精度，允许负值与平铺 |
| 可选切线 | 每顶点 16 字节，保留原始方向和手性。无流时表面工厂从法线构造正交基 |
| 域表 | 每域 24 字节，依次为 float3 最小点和 float3 跨度。每池最多 65,536 个域，零跨度轴还原为最小点 |

[CPU 编解码](../Plugins/Graphics/Material/Public/Material/VertexFactories/QuantizedCodec.h) 遇到非有限输入、位置越界、零法线和舍入后溢出的 UV 会返回失败。有效位置的每轴量化误差上界为该轴跨度除以 131070，另计浮点运算舍入。相邻页须对共享顶点给出相同坐标和域。CPU 编码器将位置记录的第四个分量清零，由组池方填入域号。

`TQuantizedVertexFactory` 和 `TQuantizedSplineFactory` 用 `EQuantizedFetch` 选择表面、纯位置或位置加 UV。后两种只保证 `WorldPosition` 及所选的 `UV0`。纯位置不读取法线、切线、UV 和历史变换。蒙皮深度工厂只绑定位置、骨骼索引、权重、当前调色板及对象变换。地形深度只取中心高度。两者裁剪变体都会附加 UV。深度路径与颜色共用几何池，8 字节表示量化位置流的每顶点大小，实际访存还包含索引、解码表、变换与各自的变形输入。

### 图内绑定示例

下面的声明把视图放在 UBO 槽 0，Local 的对象数据放在槽 1，材质全局参数放在槽 2。布局可以在初始化时准备，图内资源每张图单独传入。

```cpp
#include <Material/MaterialTemplates.h>
#include <Material/VertexFactories.h>

MAHO_BEGIN_SHADER_PARAMETERS(FViewParameters)
    MAHO_UNIFORM_BUFFER(ViewConstants, 4)
MAHO_END_SHADER_PARAMETERS()

// Factory 由宿主持有，与材质注册和 PSO 选择一致。
const FLocalVertexFactory Factory;
const auto Layout = FMaterialPassBindingLayout::FromParameters<FViewParameters>(Factory, bBindless);
if (!Layout.IsValid(bBindless)) return false;

// 在 AddPass 的 Setup 回调内。Graph 是 FRDGGraphView&。
auto Inputs = Layout.PrepareGeometry(Graph, Pass, Factory,
    FLocalVertexFactory::FParameters{Vertices, Indices, Object});
if (!Inputs) return {};
// 同一回调继续声明视图和材质资源，冻结所需参数。

// 录制回调按值捕获 Inputs，在相匹配的 PSO 上绑定。
Cmd.BindPipeline(PSO);
Inputs->Bind(Context);
// 绑定视图、材质表及其他 Pass 资源后，按 Section 绘制。
```

`PrepareGeometry` 失败时终止本次 Setup。成功的输入只在该图该 Pass 中使用，录制无需再访问工厂或可变代理。完整调用见 [Sprite](../Plugins/Graphics/Features/SpriteRenderFeature/Private/Batch.h) 和 [Forward3D](../Samples/GraphicsPC/Forward3D/Forward3D.cpp)，两者保留项目专用顶点格式。新增的[工厂测试](../Tests/Integration/VertexFactoryTests.h)已接入 [Material 集成测试](../Tests/Integration/MaterialTests.cpp)。[验收记录](GraphicsAcceptance.md)包含原有九种工厂的 GPU 回读，以及量化与深度工厂的集成测试。下文数据仅对应此前版本。

## 通用参数系统首次验收

Windows x64，NVIDIA GeForce RTX 5070，默认 Vulkan 后端。Development 和 Shipping 全量测试均通过 97/97。Development 启用 Vulkan 验证，相关图形测试启用同步验证。最终的独立 ASan 构建覆盖 18 个集成测试，每项连续两次。没有对 Linux、Android、macOS 或 iOS 做本轮原生验收。

- **编译和录制**　检查 VFS 与内联源码、48 个并发编译请求、跨阶段槽位、优化后未使用字段、非法类型和手写声明。检查共享快照归属、管线失效、读写冲突、空派发、重复派发和未声明间接参数。按 37 × 19 个像素执行计算到光栅的链路，逐像素检查结果。只读深度同时采样时覆盖两种字段顺序和 16 位索引。
- **同步与失败**　覆盖同队列、独立计算队列、旧屏障和禁用时间线四种配置。每档 4 个读者与 128 轮提交交叠，跨越 8 个栅栏的复用周期。验证部分提交、呈现失败、表面接管异常、上传重试、过期句柄、映射与暂存读回。Inspect 的 RHI 查询由主线程处理，默认和替代实现均验证主题线程约束。
- **性能**　下表取独立 Shipping 测试连续三次运行的中位数。主机写入每组测 100 个样本，主机写入的总量固定为 4 KiB。每行的两种写法使用同一个可执行文件，计时不包括 GPU 回读。批量路径一次交给 RHI 服务线程，仍按顺序写入各区间。

| 写入次数 | 逐笔 P50 / P95 / P99，µs | 批量 P50 / P95 / P99，µs |
|---|---|---|
| 1 | 2.7 / 3.8 / 12.0 | 1.1 / 1.7 / 1.8 |
| 16 | 16.8 / 20.5 / 21.0 | 3.1 / 9.3 / 14.1 |
| 256 | 269.7 / 682.1 / 712.2 | 35.8 / 47.3 / 72.6 |

129 个 Pass 的压力图预热后，每轮测量 32 张图。图声明 P50 / P95 为 48.90 / 63.60 µs，Execute 调用 P50 / P95 为 40.80 / 53.60 µs。每张图复用两张临时纹理，纹理创建和销毁都为零，计算管线缓存数量保持不变。每次 Execute 返回后单独等待 CPU 提交，计时不包含这次等待和最终 GPU 回读。此处没有统计一般 C++ 堆分配。

原有 RDG 压力图以 1,024 个缓冲和 2,048 个 Pass 连续执行，预热 2 张图后统计 8 张图，包含可能发生的槽复用等待。基线为 4f28ae5，沿用同一测试、同一台主机和同一配置。这里比较的是每次运行平均 Execute 调用耗时的中位数。首次分时测试中两个场景分别从 4.684 和 9.894 ms 上升到 5.170 和 10.569 ms。为减少机器负载随时间变化的影响，又在独立目录从基线重建同一测试，用 ABBA 和 BAAB 两种顺序各重复三次。下表取各版本 12 次运行的中位数。

| 缓冲寿命 | 基线，ms | 本轮，ms |
|---|---:|---:|
| 同时存活 | 5.204 | 5.346 |
| 互不重叠，1,023 次别名屏障 | 10.304 | 10.077 |

同时存活场景增加约 2.7%，别名场景减少约 2.2%。计入声明、排空和读回后，8 张图总耗时的中位数分别从 65.05 增至 65.62 ms、从 125.47 增至 126.82 ms。两组顺序下的快慢关系会发生变化，尚不能把变化归因到单一修改。24 次运行没有出现数据错误或验证错误。

缓存已命中的槽和帧完成查询在原生队列下每对约 2.87 ns，单次运行测 100,000 对。这项指标不包含访问驱动查询未完成栅栏的代价。48 次并发 Shader 编译共 23.04 ms。65 个离散材质脏区间的批量写入中位数为 24.30 µs。以上数据反映本机负载，不作为跨设备阈值。

### 复测

在项目仓库执行以下命令。ASan 在独立源目录中用 MSVC 的 /fsanitize=address 和 /Z7 全新构建。更改公共头或类布局后应确保相关动态库和测试程序已全部重编。曾在临时目录增量构建时复用旧的 RDGModule 和 UIRenderFeatureModule 对象文件，导致 6 项 ASan 报错。只重新编译这两个翻译单元便恢复通过，最终以全新构建验收。

```powershell
cmake --preset windows-development
cmake --build --preset windows-development --parallel 10
ctest --preset windows-development --output-on-failure
cmake --preset windows-shipping
cmake --build --preset windows-shipping --parallel 10
ctest --preset windows-shipping --output-on-failure
ctest --preset windows-shipping -V --repeat until-fail:3 -R '^Integration[.](ShaderParameters|ShaderCompiler|Material|RHILifetimeStress|RDGGraphStress|RDGQueueStress|UIRenderFeature)$'
```

## 附件槽与多布局复测

在 [ShaderParametersTests.cpp](../Tests/Integration/ShaderParametersTests.cpp) 中，光栅图先写入初始输入，再声明 128 个 Pass，交替使用 RGBA 和 BGRA 布局。一个已准备的着色程序在同一设备上可以记住多个物理管线。剔除未使用的 Pass 后才请求存活节点需要的管线。材质的动态 Setup 回调则在声明时取得推导布局，若在此处主动请求 PSO，会产生相应的准备成本。

Windows Shipping 在同一台 RTX 5070 上各运行四轮，每轮预热后计 32 个样本。取四轮 CPU `Execute` 中位数的中位数。只记住最后一种布局时为 257.55 µs，缓存多种布局后为 38.85 µs。两组都没有新建或销毁临时纹理，也没有创建新 PSO。收益来自减少反复查找和计算管线键。这个数字只覆盖该压力图的 CPU 调用。

覆盖混合整数和浮点多目标、mip 与层视图、深度模板、颜色解析、并发建图与取消。RDG 负责公共契约内的资源声明和附件一致性，实际格式用途组合仍需设备支持。例如不能由附件的采样数推断出设备支持多重采样存储图像。最新整体结果见[图形验收](GraphicsAcceptance.md)。
