# RenderFramework 的 Feature 装配

项目选择渲染档位、Feature 和具体后端。每个后端的 Traits 用 [FRenderRequirements](Public/RenderFramework/RenderRequirements.h) 描述执行这条路径所需的最低条件。[TRenderFramework](Public/RenderFramework/RenderFramework.h) 在装配时统一验证。它不按平台名称挑选算法，也不修改质量、资源预算或设备开关来满足某个 Feature。

## 项目如何选择

```cpp
using namespace Maho;
using FRenderer = TRenderFramework<ERenderProfile::MobileForward3D>;
using FCascades = Shadow::TCSMTraits<2, 512>;
using FShadowPipeline = Shadow::TShadowPipeline<FCascades::FSamplingPolicy>;
using FShadows = FShadowPipeline::TProducer<FCascades>;

static_assert(FRenderer::SupportsFeature<FShadows>());
FRenderer Renderer;
if (!Renderer.AddFeature<FShadows>()) return false;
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

在 [TRenderFeatureBase](Public/RenderFramework/IRenderFeature.h) 的 Traits 中定义 `Name`、`Order`、`Required` 和 `static constexpr FRenderRequirements Requirements`。布尔字段为真表示必需，数值字段为下限，未设置的格式、采样数和深度方向不施加限制。构造参数可以增加需求，例如 [Output](../Features/OutputRenderFeature/Public/OutputRenderFeature/OutputRenderFeature.h) 的 `bPresent`。从静态需求复制后补充，在 `GetRequirements() const noexcept` 返回。禁止在这个函数内探测或修改设备，已挂载实例保持需求稳定。

| 实现 | 选择后主要检查 |
| --- | --- |
| Canvas2D 样例 | Material、单采样、显式图集。材质布局沿用设备 ABI，图集无需 Bindless 槽 |
| Forward3D 样例 | Material、Bindless、反向深度、固定纹理使用的最高槽位和最大边长 |
| GPUDriven 几何 | Material、ShaderCompiler、Bindless、间接绘制及计数、首实例、3 个颜色附件、96 字节推送常量、纹理槽位和尺寸 |
| DeferredLighting | ShaderCompiler、单采样反向 D32、416 字节视图常量。局部光计算按图检查 |
| Translucency | 复用几何程序，使用固定数量的间接绘制，不要求间接计数功能 |
| Shadow | 按 Traits 区分实时 CSM、实时 VSM、无纹理 VSM 和两种预建数据 |
| PostProcess | 普通映射需要 12 字节推送常量，开启 Bloom 需要 16 字节 |
| UI | 可选。需要 ShaderCompiler、一个颜色附件与 12 字节推送常量 |
| Output | 离屏无需窗口。直接呈现另需有效表面和启用的直接交换链路径 |

表中列出主要差异。当前使用 GLSL 编译服务或对应材质程序的实现声明 SPIR-V，框架本身不限定着色器格式。纯采样数据交付不要求编译器。所有校验均使用现有 RHI 公共能力，不在框架里查询平台接口。
