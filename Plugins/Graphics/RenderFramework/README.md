# RenderFramework 的 Feature 装配

项目选择渲染档位、Feature 和具体后端。每个后端的 Traits 用 [FRenderRequirements](Public/RenderFramework/RenderRequirements.h) 描述执行这条路径所需的最低条件。[TRenderFramework](Public/RenderFramework/RenderFramework.h) 在装配时统一验证。它不按平台名称挑选算法，也不修改质量、资源预算或设备开关来满足某个 Feature。

## 管线装配

[四列组合及完整示例](../Features/README.md)给出 2D、移动前向、PC Forward+、PC GPU Driven 的选择。项目显式持有每个实例，先在空框架调用 `Renderer.AssemblePipeline(Stages...)`，再调用 `Initialize`。输入提供方、诊断探针与绘制阶段一起装配。装配失败不会留下半套登记。装配成功后，框架借用全部实例，项目须保持其地址稳定，直至 `Shutdown`。

装配时验证的生产者集合在 `Shutdown` 前保持不变。框架拒绝单项追加和摘除，初始化失败后重试也遵守这一限制。可选项仍能用 `SetFeatureEnabled` 启停。需要动态挂接的独立试验可直接使用 `AddFeature`、`AttachExternalFeature` 和 `DetachExternalFeature`，这种用法只预检各实例的能力需求，项目须自行保证生产者唯一和依赖完整。

[SupportsPipeline](Public/RenderFramework/RenderFramework.h) 在编译期通过 [TRenderWiring](Public/RenderFramework/RenderPipeline.h) 校验静态依赖。类型可用 `std::tuple` 显式声明下列关系。

| Traits 成员 | 约束 |
| --- | --- |
| `FProduces` | 当前管线同一类型只有一个生产者。允许直接加载并混合已有附件的阶段声明消费 |
| `FConsumes` | 对应类型须有更早声明且必需的生产者 |
| `FCompletion` | 本步骤要求更晚的必需阶段完成指定工作，例如生成金字塔后复测历史遮挡 |
| `CanComposeWith` | 允许对等阶段校验共享协议，例如按视图发布的两种阴影布局须与管线的采样集一致 |

`FInput`、`FOutput` 是具体操作的数据类型。`FProduces` 等静态连接还可包含策略标记。它们不生成虚拟资源，不能代替本图实际数据、纹理描述或逐视图验证。公共的 `FSceneColor` 表示颜色交付职责，延迟视图的实际图像须由 Lighting 填入。只有 GBuffer 没有颜色时不得继续后处理。直接产出 `FDisplayColor` 的画布省去后处理。

[图内后端](Public/RenderFramework/IRenderFeature.h) 可用 `TGraphRenderFeature<TTraits>` 统一处理新建、挂接、接收输入和发布结果。持有跨图设备资源的 Feature 须按完整接口处理退出和设备故障。借用指针和视图的黑板条目标记 `static constexpr bool bDeclarationOnly = true`，在交给 `Execute` 前失效。失败时清空本图黑板。调度回调只能访问仍有效的结果，禁止继续访问建图借用。`RequireResult<T>` 用于图内必须收到的完成确认。

## 项目如何选择

项目用 `TComposeRenderPolicy` 组合编译期策略，直接传给 `TRenderFramework<FProjectPolicy>`。后面的 mixin 可以覆盖前面的设置。运行时的 `FRenderDeviceProfile` 仍可收紧设备要求或调整质量。

```cpp
using namespace Maho;
using FProjectPolicy = TComposeRenderPolicy<RenderPolicyMixins::TWindowedSurface,
    RenderPolicyMixins::TEnableMaterial, RenderPolicyMixins::TEnableShaderCompiler,
    RenderPolicyMixins::TMobileTBDRArch>;
using FRenderer = TRenderFramework<FProjectPolicy>;
using FCascades = Shadow::TCSMTraits<2, 512>;
using FShadowPipeline = Shadow::TShadowPipeline<FCascades::FSamplingPolicy>;
using FShadows = FShadowPipeline::TProducer<FCascades>;

static_assert(FRenderer::SupportsFeature<FShadows>());
FShadows Shadows;
FRenderer Renderer;
if (!Renderer.AssemblePipeline(Shadows)) return false;
if (!Renderer.Initialize(WorkerPool(), std::move(Desc))) return false;
```

上例假定宿主持有 `Renderer`，并已准备窗口和 `Desc`。失败原因从 `Renderer.GetLastError()` 读取。项目需要在其构建目标中链接所选 Feature 的目标，并在 `maho_link_plugins` 清单中完整声明用到的服务及其依赖。

1. **编译服务。** `SupportsFeature<T>()` 只检查该类型的静态需求与项目是否编入 Material、ShaderCompiler、窗口表面等能力。这个查询不能保证当前显卡可用。必需类型被裁剪时，`AddFeature<T>()` 返回空且不实例化构造代码。外部实例也要通过服务检查。
2. **档位与设备。** [ResolveRenderCaps](Public/RenderFramework/RenderTraits.h) 将项目硬需求与设备档位追加的硬需求取并集。`bRequire*` 优先于偏好，`bPrefer*` 仅在硬件支持时生效。实际能力还取决于表面、采样数与深度配置。`Raw` 表示设备支持，`b…Active` 表示这条管线可以使用。普通计算着色器不需要独立异步计算队列。
3. **挂载。** 取得设备能力后，先检查已登记的 Feature，通过后才初始化 RDG、Material 和调用 `OnAttach`。必需项不兼容会中止初始化并回滚。初始化后新加的必需项不兼容时拒绝插入，已有实例保持原状。可选项保留注册但禁用，未挂载时不调用 `OnAttach`。主动重新启用会重新检查需求，失败时返回 `false`。真正的 `OnAttach` 失败仍按初始化失败处理。
4. **诊断。** `GetFeatureIncompatibility(*Feature)` 可区分硬件不支持、策略未启用、编译裁剪和数值越界。只由项目开关禁用时没有硬件错误。`SetFeatureEnabled`、`IsFeatureEnabled` 和兼容性查询支持传入实例引用。同名实例并存时，按名称设置会返回 `false`，按名称查询返回空结果。持久保存诊断前须复制返回的视图。
5. **绘制。** `RenderFrame` 不重新读取每个实例的需求。图内资源格式、实际尺寸、可选算法的工作组数量和外部页池预算在这些数据可知时检查。超限的图应明确失败。设备满足最低规格无法保证任意数据量、显存预算或帧率。

把示例中 `FCascades` 对应的阴影 Traits 换成 `Shadow::FVSMTraits`，默认 MobileForward3D 仍能通过编译服务检查。该档位默认不启用多绘制间接和 Bindless，所以实时 VSM 会在挂载前被拒绝，即使同一块显卡在 GPUDriven 档位下可以运行它。只消费现成阴影页时应显式选择 `Shadow::FPrebuiltVSMTraits`。详见[阴影后端](../Features/ShadowRenderFeature/README.md)。

## Feature 如何声明

在 [TRenderFeatureBase](Public/RenderFramework/IRenderFeature.h) 的 Traits 中定义 `Name`、`Order`、`Required` 和 `static constexpr FRenderRequirements Requirements`。布尔字段为真表示必需，数值字段为下限，未设置的格式、采样数和深度方向不施加限制。构造参数可以增加需求，例如 [桌面后处理](../Features/PostProcessRenderFeature/README.md) 的 `FDesktopPostProcessTraits::ForConfig` 计算 Bloom 需求。从静态需求复制后补充，在 `GetRequirements() const noexcept` 返回。禁止在这个函数内探测或修改设备，已挂载实例保持需求稳定。

| 实现 | 选择后主要检查 |
| --- | --- |
| Canvas2D 样例 | Material、单采样、显式图集。材质布局沿用设备 ABI，图集无需 Bindless 槽 |
| Forward3D 样例 | Material、Bindless、反向深度、固定纹理使用的最高槽位和最大边长 |
| GPUDriven 几何 | Material、ShaderCompiler、Bindless、间接绘制及计数、首实例、至少 3 个颜色附件（速度特化为 4 个，再加模型附加属性）、直绘 112 字节或编入可见性解析时 128 字节推送常量、纹理槽位和尺寸 |
| Visibility 与 MaterialResolve | NanoMesh 至少 92 字节推送常量。可见性缓冲路径需要 64×1 和 8×8 工作组、X 方向 32 组以及 4132 字节存储范围 |
| LightCulling 与 Lighting | 分簇清除需要 X 方向至少 1836 组，分桶使用 80 字节视图常量。MegaLights 需要单采样反向 D32 和 112 字节视图常量。延迟光照使用 ShaderCompiler、单采样反向 D32、368 字节视图常量（`LightingRows` × 16）。动态光源数量和分辨率按图检查 |
| Translucency | 复用几何程序，使用固定数量的间接绘制，不要求间接计数功能 |
| Shadow | 按 Traits 区分实时 CSM、实时 VSM、无纹理 VSM 和两种预建数据 |
| 时域重建 | 单采样 D32、可采样场景深度、2 个颜色附件、96 字节推送常量。物体速度是可选输入 |
| PostProcess | 轻量、移动和桌面分别需要 4、8、12 字节推送常量，桌面开启 Bloom 需要 16 字节 |
| UI | 叠加可选，独立画布是必需的颜色来源。需要 ShaderCompiler、一个颜色附件与 12 字节推送常量 |
| Output | 离屏无需窗口。直接呈现另需有效表面和启用的直接交换链路径 |

表中列出主要差异。当前使用 GLSL 编译服务或对应材质程序的实现声明 SPIR-V，框架本身不限定着色器格式。纯采样数据交付不要求编译器。所有校验均使用现有 RHI 公共能力，不在框架里查询平台接口。

## 场景尺寸与显示尺寸

`FRenderFrameParams::TargetExtent` 控制离屏或窗口的逻辑显示尺寸。`RenderExtent` 指定当前图的内部场景尺寸，留空跟随显示。`FRenderFrameContext::TargetExtent` 提供内部尺寸，`GetDisplayExtent()` 提供逻辑显示尺寸。单独改变内部尺寸不会触发 `OnResize` 或排空设备。窗口实际变化继续走 `NotifyResize`，包括表面旋转和失败重试。后处理、UI 和输出均在显示尺寸执行。

管线可装配[时域重建](../Features/TemporalRenderFeature/README.md)，在常规后处理前将场景光重建到显示网格。相机视图通过 `FTemporalViews` 共享投影，`FRenderViewResources::Velocity` 传递可选物体运动。相机所有者确认提交结果，RDG 统一同步外部历史。框架不选择分辨率策略，也不隐式缩放图像。

## 按图分配预算

项目通过 `FRenderFrameParams::Budget` 分配份额。`OnRecord` 访问本次的 `Ctx.Budget`，任何工作线程都不得保留这个对象。未指定份额时不限制该 Feature 的工作量，但它仍受声明的全图字节池限制。统计和计费范围见[渲染失效与预算](../../../Docs/RenderInvalidationBudget.md)。
