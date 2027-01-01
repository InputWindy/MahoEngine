# GPU Driven 场景后端与绘制

适用于 PC 的 `RenderPolicyMixins::TGPUDrivenArch`，消费项目选定的 3D 场景快照。后端与绘制分开链接。使用者可以在工具里只做场景转换，也可以向绘制端交付自己生成的只读数据。参考 [Maho2 GPUDriven](https://github.com/InputWindy/Maho2/tree/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/GPUDriven)，归属见 [LICENSE.Maho2.txt](../../../../LICENSE.Maho2.txt)。

| CMake 目标 | 用途 |
| --- | --- |
| `Maho::GPUDrivenTypes` | [输入、场景数据及 IBackend](Public/GPUDriven/Backend.h)。替代生产者只依赖此接口 |
| `Maho::GPUDrivenBackend` | `CreateBackend()` 提供默认转换实现，无需启动设备、ECS 世界或模块管理器 |
| `Maho::GeometryRenderFeature` | [TGeometryRenderFeature](Public/GPUDriven/GeometryRenderFeature.h) 消费 `shared_ptr<const FScene>`，不链接默认生产者 |
| `Maho::GPUDrivenCascadeCasters` | 可选的 [CSM 场景适配器](Public/GPUDriven/CascadeCasters.h)，可独立用于前向管线 |
| `Maho::GPUDrivenShadowCasters` | 可选适配器，将准备好的场景转换为 VSM 投影几何，独立于主绘制 Feature |

## 如何接入

1. 项目按图选取 `Gameplay::FRenderSceneSnapshot`，另行提供网格的全部 LOD 载荷、实例流、姿态、地形参数和材质 GUID 行表。它们只需活到同步的 `Build` 返回。使用同一后端实例时串行调用，失败检查空结果和诊断。替代后端也须保证数据不可变、所有顶点及活跃骨骼索引有效、变形满足对应工厂契约。
2. 用同一顺序的 `FSurface` 数组创建绘制 Feature。宿主用 `AssemblePipeline` 组装所选特化，再初始化 RenderFramework。两次都须检查返回值。由宿主推进 Material 异步编译，用 `GetProgramState(&Diagnostic)` 查询，在 Ready 时提交第一张图。Failed 和 Unavailable 必须处理，避免无限等待。宿主在构建时声明 RHI、ShaderCompiler、RDG、Material 和所需依赖。只有需要实际发布 Gameplay 快照的宿主才需安装 RenderScene。
3. 在项目的 `OnBeforeRecordInline` 或更早执行的 Feature 内把 `FView` 写入图的黑板。若使用项目的 `UserFrameData`，由项目解释其类型。采用相对于快照原点的列主序视投影矩阵和 [0,1] 裁剪深度。颜色视图使用反向 Z。提供与每个地形 GUID 对应的高度纹理。视图内的借用覆盖本图声明阶段。
4. 用 [FRenderViews](../../RenderFramework/Public/RenderFramework/RenderResources.h) 传递本图主视图与各捕获视图的附件。主视图的专用中间数据在 `FOutput`，捕获数据在 `FCaptureOutputs`。捕获按 `FCaptures` 的下标对应，实际声明顺序可以不同。空场景 `BatchCount == 0`，没有间接缓冲区。声明期保持输入视图及其借用不变，给后续 Pass 复制需要的句柄和参数。黑板中的句柄不会自动保留 Pass，也不能作为下一张图的历史。
5. 同一 Material 服务上，此 Feature 独占 Quantized、Skin、QuantizedSpline、Landscape 四个表面工厂、对应深度变体、QuantizedGPUScene 工厂及绘制模板的注册。资源所有者保证外部纹理、实际描述、ShaderRead 初始状态与 Bindless 登记一致。外部资源、Feature 以及生产者的对象和删除器必须存活到最后一次使用结束。宿主检查卸载结果，排空并解除挂载后再回收所借纹理与槽位。设备故障按 RenderFramework 的设备销毁协议处理。

最小转换和视图交接片段如下。完整宿主、构建清单和下游计数读回见 [GPUDrivenTests.cpp](../../../../Tests/Integration/GPUDrivenTests.cpp) 和 [测试构建](../../../../Tests/Integration/CMakeLists.txt)。

```cpp
using namespace Maho::GPUDriven;
auto Backend = CreateBackend();
std::string Error;
auto Scene = Backend->Build({Snapshot, Meshes, Instances, Poses, Heights, MaterialIds}, Error);
if (!Scene) return false;
FView View{Scene, ViewProjection};
View.Heights = HeightImages;
Context.Blackboard->Emplace<FView>(View);
```

## 实例意图和图内数据

[实例的参与项](../../../../Docs/RenderParticipation.md)和可见层独立。GPUDriven 的第零个视图使用 `MainView`，后续视图使用 `Capture`。间接光视图使用 `ContributeGI`，阴影深度目标优先使用 `CastShadow`。普通相机深度与相应的颜色视图采用相同的资格。批次预筛按用途分别合并层掩码，最终逐候选判断。

- `FCandidate` 仍是 64 字节。候选中的材质行保持原值。图内 `FOutput::Visible` 和 `LateVisible` 的每条记录含 4 个 uint，第四个字的低 30 位为材质行，第 30 位表示禁用材质顶点位移，第 31 位表示禁用接收阴影。读取端在访问材质表、分类和排序前必须先取低 30 位。
- `FVirtualGeometryOutput::Mask` 的前缀每候选占一个 uint。0 为未选，1 为已选且无球，大于 1 为已选且球索引为该值减一。索引从缓冲末尾开始，1 指最后四个浮点数。球供 HZB 收紧投影范围。候选是否参与仍取决于视图和意图。
- 紧凑 GBuffer 用 `NormalRoughness.w` 的负号表示不接收阴影。光照按绝对值读取粗糙度并钳制在 0.04 到 1，禁用接收时不会写入负零。单独关闭投射不影响该编码。
- 开启速度时，几何后端按最后一次已接纳的场景、物体和实例身份取得前态。实例化网格与植被在冻结流中提供稳定的 `Identity`。主绘制、直接绘制和材质解析共用同一份连续性判定。材质换槽、位移开关改变、重现或身份不明会拒绝受影响的历史。相机换源或切镜按视图重置。详见[对象身份与历史连续性](../../../../Docs/RenderHistory.md)。

## 材质、速度和预算

- 参见[美术材质](../../../../Docs/ArtMaterials.md)。`FSurface::Program` 可以在相同光照模型下定义不同表面计算。`SetSurfaceData` 更新两组预设参数，`SetSurfaceValue` 按名称或索引更新仅供表面读取的数值。多个实例共用一个材质 GUID 时共享变化。覆盖率与位移共享不可变输入和显式时间，投影、深度与主视图使用相同的轮廓语义。
- 每份不同的计算及绑定契约有自己的程序与排列。直接绘制按批次和程序分组。排序透明只合并排序后相邻的同类项。解析路径对多程序使用 GPU 分类和间接绘制。视图图层排除的程序不需要绑定上游资源。遮挡、视锥和逐像素可见性稍后在 GPU 上确定，不能用其结果免除构图时的资源声明。
- 视图的 `Resources` 只接收本图的上游快照。目标附件不能成为自身采样输入。`GetProgramState` 汇总所有已配置的程序，异步编译完成后方可绘制。正常拆卸后检查 `WasReleased()`。框架移除外部 Feature 成功并不代替后端释放确认，若释放失败，应保留外部对象并停止使用相关宿主，按宿主退出协议收尾。
- `TGeometryTraits<TTransparency, Resolve, Velocity, TShading>` 的 Velocity 默认关闭。开启后，在模型附加属性之前需要四个颜色附件和至少 144 字节的统一缓冲范围。主视图和每个颜色捕获都须提供本图的 `FTemporalViews` 投影，光栅矩阵与该视图完全一致。深度捕获和透明阶段不写速度。直接绘制和可见性解析均用前后世界位置和稳定投影写 `Velocity`。变形运动的准确性受到工厂上一时刻姿态数据的限制。历史管理见[时域重建](../TemporalRenderFeature/README.md)。
- 主视图 `FView::Residency` 限制本图使用的设备本地几何缓冲容量和唯一材质纹理的紧密 mip 字节数。默认无限制。覆盖其他视图共享的常驻集。用 `FSceneUploadStats::DeviceResidentBytes`、`MaterialTextures` 和 `MaterialTextureBytes` 查询。纹理依句柄去重，按块压缩格式向上取整。预算不足时拒绝该图，之前已经确认的版本可继续使用。这些数值不含驱动对齐、其他飞行槽、暂存和着色附件，也不自动触发资源淘汰。
- `FLighting::Background` 可明确提供线性上下半球背景。逆投影同时适配透视和正交相机。只处理深度为空的像素，透明阶段在其上合成。留空时背景透明。它与照亮表面的天空 SH、环境反射贴图彼此独立。

## 绑定材质文档与半透明输出

[BindSurfaceDocument](Public/GPUDriven/SurfaceDocument.h) 在挂载前将一份 `FSurfaceDocument` 与一组实例数据绑定为独立的 `FSurface` 行。同一份文档可以多次绑定。分别传入唯一的材质 GUID，按 `FSurfaceParameter::Property` 提供外部属性，按 `FSurfaceTexture::Name` 提供采样图像。必需属性缺失、图像缺失、未知键或重复键会返回失败并保留原行，未覆盖的可选属性使用文档默认值。挂载后用 `FSurfaceParameter::Name` 更新允许编辑的数值。

图像由调用方按资产标识解析并保持存活。依据 `SRGB` 选择硬件解码或预先线性化的颜色数据，Alpha 使用线性值。按 `Clamp` 与 `Nearest` 选择地址模式和过滤方式，在 RHI 登记对应采样器。不同的采样方式要传入各自的登记槽。绑定函数不读取文件，也无法从槽号反查采样器或预处理过程。

GPU Driven 的半透明表面程序可调用 `SetOpticalOpacity(value)`。最终送入排序 Alpha 或加权 OIT 的不透明度为覆盖率乘以限制在 [0,1] 的光学系数，未设置时系数为 1。该系数仅影响混合，不能用于遮罩裁剪、深度或投影。可用 `normalize(mp.WorldPos - mp.CameraPosition)` 取得 MaterialX 从眼睛指向表面的世界方向。每个视图的相机与网格共用场景原点，来自 `Lighting->Camera`、`Visibility->Camera` 或仅直绘时的 `DirectCamera`。使用光学系数的程序必须选择 `ESurfaceBlend::Translucent` 并装配半透明 Pass。见[多实例与相机移动的像素回读](../../../../Tests/Integration/MaterialXRenderTests.cpp)。

## 局部更新刚体实例

[IBackend::UpdateTransforms](Public/GPUDriven/Backend.h) 接收上次构建的不可变包、直接后继快照和 [Gameplay 的实例变换记录](../../../Gameplay/Features/RenderFeature/README.md#实例流动态网格与样条)。项目在提取时按变化实例生成记录。只允许实例化静态网格和植被的局部变换、相应的流版本与批次包围盒发生变化。相机、光源、精灵与贴花可在原位置保持同键更新。首次输入、跨场景、漏掉中间发布、改动布局或资源时调用 `Build`。默认实现要求整个几何包只含刚体且批内实例均有身份，替代后端可明确报出需要完整输入。更新被拒绝时原包保持可用。

```cpp
const FMeshInstanceTransformChange Move{Proxy.Key(), Item.Identity, Item.LocalTransform};
auto Next = Backend->UpdateTransforms(*Previous, Snapshot, {&Move, 1}, Error);
if (!Next) Next = Backend->Build(FullInput, Error); // 同一份新快照和对应的完整资产及实例流
if (!Next) return false;
View.Scene = Next;
```

多份静态网格、实例化网格、植被和其他刚体代理共同装配为一个刚体批次，代理键与实例代数一起确定身份。身份表、顶点、索引、模型空间域索引和编码后的顶点通道载荷在发布间共享。通过排序身份表定位变动行，重新计算变换、量化误差和全部 Section 的位移边界。对象与候选表每页 128 行，目录每 64 页一组。修改时只分离涉及的组和数据页，比较两个版本时直接跳过共享基底上的同组目录。读者可直接按下标、迭代器或 `Page` 读取。可编辑副本调用 `Edit()` 或使用可写迭代器时会展开该表。每次修改仍需复制顶层目录、场景的小表和通道描述。单表有 N 行、修改 G 组中的 P 页时，目录和数据比较量级为 `O(ceil(N / 8192) + 64 G + 128 P)`，另计身份查找与变更实例的分段数。多份新包共享基底和未改动的页面，不会串联保留全部前态。

速度与上传分别比较两个基准。速度使用最后一次接纳的场景，跳过绘制或插入拒图后，仍能按共享布局比较所有不同页。上传只使用实际槽位的镜像，包含该槽上次写入的前一变换，停止运动时也会更新。满足同布局、独占槽、已有上传获确认、无额外程序拆分窗口、无透明排序表、无空间层次与虚拟切面时，复用绘制计划并按连续的变动行在 `OnSlotReady` 写入。冷槽和仍由其他槽共享的存储可能需要完整初始化。通用路径仍按整包校验与比较。GPU 的逐候选剔除、独立阴影和空间层次更新另计。

默认多个槽可引用同一份静止场景。如果项目要求长时间静止后的第一处编辑也能局部写入，提前在主视图设置 `View.Residency.bReserveInstanceTables = true`，让每个槽处理该包直至预热完成。符合上述条件的槽共享已接纳的静态几何和绘制表，各自保留可写的对象与候选缓冲。每个额外槽需要一次完整初始化，增加 `144 × 对象数 + 64 × 候选数` 字节的主机可见存储和相应的上传量。十万对象且每个只有一个候选时，额外一个槽需 20,800,000 字节。该开销单列，设备本地几何预算不包含主机表。中途关闭选项后不再要求独占，已分配表随槽位替换或排空释放。

[CPU 对照](../../../../Tests/Integration/GPUDrivenBackendTests.cpp)在一万和十万实例上比较多 Section 的对象、候选及历史行。[整图对照](../../../../Tests/Integration/GPUDrivenMotionTests.h)在相同数量的单 Section 实例上回读颜色与速度。先跨槽共享静止包，再预热独占表，比较首改、连续改动、停止运动。增量侧额外插入一次主机写入后的录制失败。整图的 `pack_p50_us` 包含代理发布与 CPU 装配，`enqueue_p50_us` 是宿主推进和构图调度用时，均不含等待提交与像素回读。`FSceneUploadStats` 的行计数排除页指针比较，`ResidentUploadBytes` 为计划写入量，只有通过接纳后才可计为已执行。

## 量化池

`FScene` 保存 CPU 原始顶点，`VertexDomains` 必须与 `Vertices` 等长，逐项索引 `QuantizationBounds`。同一普通网格各 LOD 共用一个模型空间域。独立后端须保证几何经过量化仍可绘制，提供覆盖解码和形变后几何的保守包围盒。网格以同一文件为单位共享 NanoMesh 解码域。新烘焙的 NMC3 在文件内统一量化精度。旧文件可以读取，如页间已产生坐标差异则须重新烘焙。跨文件或与普通几何拼接时仍需资产生产方保证接缝一致。

[Material 顶点工厂](../../../../Docs/ShaderParameters.md#量化顶点与深度) 统一管理读取和格式。刚体与样条每顶点基础数据 16 字节，其中位置 8 字节。只要本次候选中的刚体或样条使用法线贴图，整个池追加每顶点 16 字节的切线流。可见性、软件光栅和材质解析复用同一存储缓冲。蒙皮顶点和地形高度图沿用各自格式。附加顶点流按区间存储，着色器只为实际引用的语义生成取数和插值代码。屏幕坐标、相机位置和切线基使用与 Material Resolve 一致的像素输入。

- 普通几何按 4096 顶点分块。域表与布局稳定时只重新编码发生变化的块，分别对各流按 4 KiB 比较并上传差异。更换快照仍会比较 CPU 输入，复用同一个不可变快照可以直接命中驻留包。
- 文件页安装时只编码一次，CPU 页面保留可选切线供不同材质使用。按飞行槽匹配强引用和地址，驱逐无需清空旧范围。布局变化即使字节容量相同也会重写各平面。
- `EncodedVertices` 统计普通几何的 CPU 重编码数。`QuantizedPoolBytes` 为本槽量化缓冲容量，包含表头、域及选用的切线，不含索引和蒙皮。`VertexDecodeUploadBytes` 单列解码元数据。`VertexUploadBytes` 包含顶点和可选切线，后者另见 `TangentUploadBytes`。以上上传量都计入 `ResidentUploadBytes`。

## 几何驻留与提交确认

主视图和捕获共享量化顶点、蒙皮顶点、索引、空间层次和 NanoMesh 记录。它们与独立的阴影顶点、索引、簇和材质表均放在 `GpuOnly` 缓冲中。频繁变化的对象、候选、批次窗口和材质行映射表仍在对应槽位就绪后由主机更新。发生几何变化时，生产方将变化区间打包到一份主机缓冲，RDG 声明复制 Pass，按目标地址合并相邻区间。共享同一次上传的各个槽位分别保活源缓冲，直到对应槽位再次就绪或所有者完成排空。

驱动线程通过 `Renderer.RenderFrame(Tasks, Params)` 调度并检查结果。几何上传、投影几何和页缓存在图声明时取得同一张 [RDG 提交票据](../../RDG/README.md)，下一次使用时各自核对。宿主无需遍历后端手动通知。保持提供方、RDG 和设备有效直到排空与资源释放。

提交仍在进行、执行失败或缺少确认时，下一次使用会重试未确认的复制。只有提交获接纳后才能复用设备数据。宿主照常检查异步提交和设备错误。`DeviceResidentBytes` 统计主场景设备本地缓冲的容量，排除暂存、主机表和独立阴影提供方。`DeviceCopyBytes`、`DeviceCopyRanges` 统计本图声明的设备复制字节和区间数，含重试，不与逻辑更新量 `ResidentUploadBytes` 相加。

## 由项目组装绘制链路

项目在[阴影管线](../ShadowRenderFeature/README.md)中列出支持的采样策略，将同一个管线类型 `FShadows` 交给阴影生产者和延迟光照。无阴影选择 `Shadow::TShadowPipeline<>`。只选 CSM 时不需要虚拟阴影头文件和库。只选 VSM 时无需级联采样或深度生成目标。消费者的硬件条件只合并所选采样器需求。实时生成由对应生产者另行声明。

[四种管线组合](../README.md)列出了具体的类型和装配实例。下表的顺序约束图声明。RDG 根据实际读写确定 GPU 依赖和资源寿命。

| 顺序 | Feature | 输入与交付 |
| --- | --- | --- |
| 0 | [Geometry](Public/GPUDriven/GeometryRenderFeature.h) | 管理材质、槽位和常驻几何，每图共享导入和上传结果，交付只读筛选输入和绘制接口 |
| 1 | [Visibility](../VisibilityRenderFeature/Public/VisibilityRenderFeature/VisibilityRenderFeature.h) | GPU 筛选、BVH 粗剔除、NanoMesh 误差与驻留选择、生成间接命令 |
| 2 | [MaterialResolve](../MaterialResolveRenderFeature/Public/MaterialResolveRenderFeature/MaterialResolveRenderFeature.h) | 光栅和材质解析。颜色视图交付反向 Z 深度和 GBuffer 或直绘 HDR。纯深度视图可用普通或反向 Z |
| 3、4 | [HZB](../HZBRenderFeature/Public/HZBRenderFeature/HZBRenderFeature.h) 与 `FRetestTraits` | 生成本图深度金字塔、复测历史遮挡。启用反馈须装配两步 |
| 100 | [Shadow](../ShadowRenderFeature/README.md) | 按视图发布阴影采样结果 |
| 160 | [GI](../GIRenderFeature/Public/GIRenderFeature/GIRenderFeature.h) | 天空 SH 和所选的 SurfaceCache 卡片、天空立方体 |
| 180 | [LightCulling](../LightCullingRenderFeature/Public/LightCullingRenderFeature/LightCullingRenderFeature.h) | 交付光源表和分簇列表或 MegaLights 采样结果。连续使用同一快照的视图共用光源索引 |
| 200 | [Lighting](../LightingRenderFeature/Public/LightingRenderFeature/LightingRenderFeature.h) | 从延迟附件和所选参数生成 RGBA16F `SceneColor`。已直绘的视图保留其结果 |
| 400 | [Translucency](../TranslucencyRenderFeature/Public/TranslucencyRenderFeature/TranslucencyRenderFeature.h) | 只读深度，按所选材质模板做排序 Alpha 或加权 OIT |
| 500 | [Sprite](../SpriteRenderFeature/README.md) | 可选的场景精灵叠加 |
| 800、900、1000 | [后处理](../PostProcessRenderFeature/README.md)、[屏幕 UI](../../../../Docs/UI.md)、[输出](../OutputRenderFeature/README.md) | 在主视图完成颜色变换、显示线性合成和最终编码 |

纯深度视图跳过颜色步骤。捕获若需保留，项目应在本图声明读者或写入独立的外部资源。`TGeometryTraits<void>` 不注册透明排列，选择 Alpha 或 OIT 时须装配相符的消费者。图声明结束前将录制所需的数据冻结到 RDG，关闭后才释放所借外部对象。

## 绘制与边界

| 代理 | 顶点工厂与数据 |
| --- | --- |
| StaticMesh、InstancedStaticMesh、Foliage、DynamicMesh、HLOD | Quantized 共享量化顶点、索引和对象表。动态几何匹配版本。每个实例独立剔除，材质优先级从实例、组件到网格默认值 |
| SkeletalMesh | Skin 使用当前和上一姿态的骨骼矩阵，包含逆绑定变换。未指定姿态时使用绑定姿态 |
| SplineMesh | QuantizedSpline 使用轴向区间、Hermite 曲线、参考轴和滚转。转换时检查实际采样顶点的变形是否退化 |
| Landscape | Landscape 以网格索引和高度图驱动顶点。相同规格的网格共用索引，LOD 步长依次为 1、2、4 等，保留末行末列 |

- `GPUDriven.ResetCounts` 清计数，`GPUDriven.Cull` 按掩码、包围盒视锥和投影大小选择可见 Section 与 LOD。每个候选最多输出一项，分批原子追加到互不重叠的区间。上游应提供覆盖变形后的保守包围盒。HLOD 依照已发布代理绘制，源对象与合并对象的互斥由发布方决定。
- `GPUDriven.Opaque` 在同一组颜色和深度附件上切换工厂。刚性对象共享一个 `DrawIndexedIndirectCount`，按 `FirstInstance` 查可见行，再取对象变换和材质。硬件完成索引。骨骼、样条和地形按对象绑定各自的数据，每对象一组间接指令。GPU 计数直接供绘制使用。每批候选数须满足设备间接绘制上限。
- [框架装配检查](../../RenderFramework/README.md) 要求几何路径已启用 Bindless 和多绘制间接，支持间接计数和非零 FirstInstance，并使用单采样 D32 反向深度。构造时从固定材质的四类贴图提取最高有效槽位和最大边长。稀疏槽位按最高索引加一计算所需容量。按视图选择的 HZB 和局部光计算依实际尺寸核对工作组上限，软件光栅另外要求 64 位缓冲原子。缺少能力时拒绝相应路径。[多层地形](../../../../Docs/LandscapeLayers.md) 按材质和权重图组查找独立的表面实例。地形跨块接缝与上帧样条参数没有相应输入。

## 从快照到绘制

每次记录以一张图为单位。项目通过 `FView` 选择所需资源与阶段。后端不自行接管呈现、线程调度或项目帧循环。项目可以给同一张图增加 `FCaptures`，共享场景和设备资源，分别声明相机、可见层、遮挡历史、光照。下游从 `FCaptureOutputs` 取出同序结果。`LodScale` 为正数，默认 1，较大时选择较细的层级。没有消费者的临时结果允许 RDG 裁剪。

| 阶段 | 生产者、输入和输出 |
| --- | --- |
| CPU 空间层次 | [BuildHierarchy](Public/GPUDriven/Hierarchy.h) 用借用中的 SpatialAccel 构建并导出扁平 BVH。传入旧快照可以按候选索引重拟合。新旧快照可以同时在途，候选数量变化重新建树。大量空间重排后可以主动传空重建，以恢复树的剔除效率 |
| GPU 初筛 | 各工作项遍历自己的子树，按跳转位置略过整支。虚拟几何再做实例筛选、间接分层遍历、簇选择与按页统计。对同一发布的所有视图都须提供匹配的虚拟切面 |
| 深度图集 | 在 `FView::DepthOnly` 指定单采样 D32 图内目标和可选的矩形区域。深度捕获按列表顺序先于主视图，颜色捕获在主视图之后。每张图集仅首个视口可执行整图清除，后续区域使用载入。同一图集统一使用常规或反向 Z。不透明物体仅执行顶点阶段，遮罩物体另取 UV 和 alpha 裁剪，透明物体不投射深度。纯深度视图不接入 HZB、可见性解析和光照。静态不透明批次仅取位置，有位移的批次额外取 UV0 并执行同源变形。遮罩片元只依赖基础贴图与覆盖率程序 |
| 遮挡与补画 | 每个相机按 `FOcclusion::Describe` 创建独立的两张金字塔。首图、尺寸改变和相机切换时不传历史图。前一图遮挡的物体会用本图首轮深度再测一次，解除遮挡时在同一图加载原附件并补画。提交被接纳后才交换历史和目标。对具有有效包围球的 NanoMesh 簇，在支持的投影下对屏幕矩形做保守收紧。近裁剪面相交、非对称透视、簇有材质位移或缺少包围球时保留包围盒 |
| 可见性 | [FVisibility](Public/GPUDriven/Visibility.h) 选择按三角形 ID 解析、每 8×8 像素的材质分类，或精确的计数、预留、散射和校验。小三角形可启用计算光栅，以一次 64 位原子写入深度和 ID。硬件与软件批次共同生成间接参数，两条路径与解析阶段使用同一套材质行、位移函数和采样时间。遮罩仍经直绘裁剪 |
| 材质 | `FSurface` 的模型包括 DefaultLit、StylizedToon、SubsurfaceFoliage、Unlit、WaterOptical。支持 UV 缩放偏移、基色与法线、ORM、自发光和卡通阴影色。ORM 的 G、B 通道分别乘以材质的粗糙度和金属度。第三个附件存放共享指数自发光、模型、阴影色和环境遮蔽。Masked 使用基础覆盖率、可编程覆盖率和材质阈值裁剪。项目可用模型名指定自定义直接和间接光照，按声明添加 GBuffer 属性。具名纹理、多组顶点语义、动态位移及历史失效见[材质约定](../../../../Docs/ArtMaterials.md) |
| 光照 | [FLighting](Public/GPUDriven/Lighting.h) 接入快照和项目灯光。可选 16×9×24 分簇网格，或 MegaLights 候选采样与空间复用。用 `FMegaLights::ReservoirBytesFor` 估算单视图缓冲总字节数，`MaxReservoirBytes` 非零时超过预算会拒绝该图。`SpatialSamples=1` 省去复用 Pass 和一份缓冲。延迟光照使用法线、金属度、粗糙度、模型、场景深度和间接光。延迟光照可选指数高度雾，以相对坐标的 Y 轴表示高度，密度 0 时关闭。轻量直绘与透明前向只使用方向光参数 |
| 阴影 | 延迟光照按视图消费 `FShadows::FViews`。`FLighting::bRequireShadows` 要求本视图有有效的采样输入。无阴影视图不绑定深度图集或页表。`AmbientLift` 由光照控制。项目可交付本图纯深度视图生成的级联图集，见[图集测试](../../../../Tests/Integration/GPUDrivenDepthTests.h) |
| 加权 OIT | RGBA16F 附件累积加权颜色与权重，R16F 附件累积光学深度，合成时恢复覆盖率。无需 CPU 排序。颜色近似，重叠半透明层不保证与精确排序逐像素一致。详见 [OIT 测试](../../../../Tests/Integration/GPUDrivenOITTests.h) |
| 排序 Alpha | 光照完成后只读深度，使用独立的单颜色附件前向 Pass 做 alpha 混合。CPU 只对通过视图掩码的透明候选按包围盒中心投影深度从远到近排序，同深度按候选编号排序。GPU 继续判断 LOD、空间可见性、遮挡和实际绘制，剔除的间接指令写零。排序成本为 O(T log T)，T 为参与排序的透明候选数量。相交表面和同一段内的自遮挡仍可能出现混合误差。主计数与补画计数不含半透明。若排序列表非空，`TranslucentCount` 记录所有批次通过剔除的数量 |

### 设备生成几何的透明排序

排序 Alpha 的彩色视图可单独设置 [FView::TranslucentOrder](Public/GPUDriven/View.h)。提供方仅在本图声明期间借用。主视和各捕获可以共享同一提供方，分别录制。通过视图层和用途筛选的透明候选须属于同一刚体批次和同一材质程序。这样一次间接绘制可以消费任意合法排列。若涉及多个批次或程序、深度视图或加权 OIT，指定提供方会导致声明失败。保留空指针时沿用原有行为。

`ITranslucentOrder::Record` 只读当前视图矩阵、几何操作后的对象和候选表、按编号递增的候选索引。在传入的输出缓冲写入全部索引的排列，每项为 32 位无符号候选编号。不得改变索引集合或覆盖输入。图声明检查输入写入次数和输出首次写入，排列内容由提供方保证。排序之后仍由原剔除阶段选择可见项并生成间接指令。若索引超出候选表物理容量，剔除着色器会在读取掩码前将对应绘制指令清零。此防护无法发现范围内的错号、重复或漏写。可用[设备排序示例](../../../ComputeGraph/Rendering/README.md)按刚体原点的当前投影深度重排。

如果同图任何颜色视图需要 CPU 排序，或启用了空间层次，候选写入者仍须声明并遵守 `PreservesBounds()`。纯设备排序配合平坦剔除可以在几何操作中更新包围盒。每个更新后的范围必须包住最终绘制几何。排序索引输入和输出合计每候选 8 字节，计入透明合成 Feature 的预算。排序提供方自行预留临时资源。

## VSM 的投影失效

[CreateVirtualCasters](Public/GPUDriven/ShadowCasters.h) 接收可选的 `FVirtualCasterHistory*`。原始投影输入不变时直接复用已有投影包。反复发布同一场景时，可由发布者保留一份历史，串行传给创建函数。成功发布才替换上一份 CPU 基线，保留位置、索引、簇和材质输入，不持有 Gameplay 对象或 GPU 资源。设备换代时重置历史，卸载实现前释放历史和在途投影包。一次发布的成本包含按簇排序和比较被引用的几何数据，逐图声明只提交有界改动范围。

- 比较变换后的投影几何、LOD、遮罩，以及实际参与位移和覆盖率的参数与顶点通道。主视图可见性、接收阴影和粗糙度等变化不影响投影。实例移动时同时失效旧、新范围，移除或关闭投射只失效旧范围。单次变更多于 64 个范围时保守合并。
- `History.ImageRevision` 非零表示调用方保证本代的采样内容、采样器和注册不变。原地修改、回收复用或重绑时须更新代号并重新发布。默认零对跨包采样保守失效，单凭相同的纹理句柄或槽号无法保证内容一致。
- `ILiveShadowMap` 按各视图最后成功提交的版本应用局部变更。重复使用同一版本不会重复失效。跳过版本、回退或提交状态不明时整图重建。采样时间改变只让读取时间的投影区域失效。手动失效范围仍然叠加生效。

[集成测试](../../../../Tests/Integration/GPUDrivenShadowAdapterTests.h) 同时核对命中页、脏页和接收面像素，覆盖材质输入、纹理代号、移除、跨页移动和版本跳转。

## 独立提供方

- [NanoMesh](../../../Asset/NanoMesh/README.md) 提供 `Maho::NanoMeshTypes`、`Maho::NanoMesh` 和可替换构建器。离线按材质区段构建簇、层次、简化误差和压缩页。带必选校验的 NMC3 使用独立标识。旧 NSM3 数据需重新构建。
- [StreamingCore](../../../Asset/StreamingCore/README.md) 的 CPU 目标包括页分配、反馈排序和实例表。可选的 `Maho::StreamingGPU` 提供 RDG 脏行散射和非阻塞读回环。GPUDriven 不会替调用方等待 GPU 或从回调线程访问 ECS。
- 相同的 `FScene`、[FSurface](Public/GPUDriven/Surface.h) 材质表和投影掩码在 [FShadowScene](Public/GPUDriven/ShadowScene.h) 中交接。按 [投影包示例](../ShadowRenderFeature/README.md#同一份场景输入) 从同一份 Gameplay 快照准备 CSM 和 VSM。由渲染管线按视图传入相机和光照，几何只随投影内容重建。
- 独立 CSM 和 VSM 按选中投影物共同需要的材质输入校验。若同一行的投影物都关闭 `VertexDisplacement`，专供位移的采样和常量槽可留空。覆盖仍读取的槽必须保留原索引。主绘制挂载时仍提供完整材质，场景中整行都关闭位移后，专供位移的纹理不计入该场景驻留预算，也不声明读取。
- 宿主选择 [ShadowRenderFeature](../ShadowRenderFeature/README.md) 的 Traits。实时 VSM 在 `Shadow::FLiveVSM` 里指定 `ILiveShadowMap`、`IVirtualCasters` 和相机、光线方向。使用一致的相对原点、视投影和光照。默认实现分别由 `Maho::VirtualShadowMap` 的 `CreateLive` 和 `Maho::GPUDrivenShadowCasters` 的 [CreateVirtualCasters](Public/GPUDriven/ShadowCasters.h) 提供。`Shadow::FVSMFeedback` 可供图内诊断。延迟光照使用公共采样接口。
- 投影层掩码独立于相机层，屏幕外的遮挡物也能投影。对同一份原始 `FScene`，将 `std::span<const FNanoSection>` 分别交给 `BuildNanoMeshTree` 和 `CreateVirtualCasters(Device.ResourceAccess(), {*Scene, Surfaces, Mask}, Error, Sections)`。传入投影端的区段只包含选中的非半透明刚体。同一区段在完整 NanoMesh 层次和手工 LOD 中二选一。相机的 `NormalizedError`、`OneSided` 和当前页驻留切面不限制光源选择。
- 默认投影实现按实例展开完整的静态几何，常驻全部投影层级。NanoMesh 误差按实例线性变换的保守尺度换到世界空间。手工 LOD 用同一物体的包围盒对角线和 1024 像素参考视图折算屏幕阈值，各层按从细到粗的连续区间提供。遮罩使用半精度 UV、UV 变换、基色贴图 alpha、颜色透明度与阈值。半透明表面不投影。骨骼、样条、地形使用当前姿态、曲线或 CPU 高度图。投影共用材质轮廓程序和时间。仅交付流送冷页的场景仍需独立的投影提供方。
- `Shadow::FLiveVSM::Resolution` 和 `Filter` 分别选择 [VSM](../../VirtualShadowMap/README.md) 的分辨率策略和光源采样。默认按实际视图的深度、投影与屏幕尺寸选择 Clipmap，方向光采用 4 × 4 SMRT。硬阴影设置 `Filter.Rays = 0`。页表、滤波和跨级查找均归 VSM。
- 每个实时虚拟页视图有独立的缓存提供方。投影数据、遮罩图像及 bindless 槽保活到最后一次使用退休，正常退出先排空再释放。设备故障时分别调用投影数据和页提供方的 `OnDeviceFault`。更新版本及局部失效的规则见 [VirtualShadowMap](../../VirtualShadowMap/README.md)。参见[当前图接入测试](../../../../Tests/Integration/GPUDrivenLiveShadowTests.h)。
- [VirtualShadowMap](../../VirtualShadowMap/README.md) 的纯数据目标为 `Maho::VirtualShadowMapTypes`，提供方接口为 `Maho::VirtualShadowMapInterface`，默认提供方为 `Maho::VirtualShadowMap`。上游 Feature 通过 `IVirtualShadowMap::Record` 提交接收点、光源、遮挡数据和世界空间投射三角形或图内缓冲。输出的 `Shadows` 填入同图的 `Shadow::FVSMRequest::Prebuilt`。方向光、点光六面和聚光使用独立页表区间，128×128 物理页按驻留和失效状态更新。同一实例一次只允许一张尚未执行的图。声明时自动关联本图，只有接纳的结果可以复用。独立图集使用不同实例，局部失效覆盖变化前后包围盒。可选 `MarkDepth` 在后续 Pass 根据真实深度计算接收掩码与页需求。参见 [VSM 接入测试](../../../../Tests/Integration/GPUDrivenVirtualShadowTests.h)。
- [SurfaceCache](../../SurfaceCache/Public/SurfaceCache/SurfaceCache.h) 在 CPU 构建网格卡片和天空 SH、立方体各级 mip。项目选用默认 `Maho::SurfaceCache` 或自行装配 `ISurfaceCache`。首次 `Upload` 后，使用同一组持久纹理进行按预算的 `Relight` 或 `ReadOnly`。通过 `FSurfaceCache::Provider` 交付同图卡片、深度、辐射图集和天空。也可单独选择 [屏幕探针和混合反射](../../SurfaceCache/Public/SurfaceCache/ScreenSpace.h)。历史和当前目标不能共用同一资源。只读视图可以共享图集。需要不同光照结果时分别持有驻留集，或先消费前一版结果再更新。默认烘焙为多对象表建立空间索引，原始表可通过 `FSurfaceCache::Lookup` 显式使用同一布局。VoxelSDF 单列，当前路径不依赖它。参见 [图集与屏幕空间测试](../../../../Tests/Integration/GPUDrivenSurfaceCacheTests.h)。

## 主视图的层次选择

同一实例的 NanoMesh 替换组共用投影包围盒，在每个视图中只计算一次投影尺寸。发布时向上汇总子树的最小可见尺寸。GPU 遍历可以提前跳过整棵过细的子树，簇级再按 `(MinSize, MaxSize]` 选择，保留缺页反馈和整组就绪检查。组的粗细两侧必须属于同一实例并共享切换阈值。投影数据从逐簇移到实例后，GPU 簇记录从 96 字节减至 80 字节。普通替换树仍按各节点自己的阈值细分。

## 流送与资源寿命

1. 资产已完整驻留时，可以用 `BuildVirtualTree` 或 `BuildNanoMeshTree` 配合 `PrepareVirtualGeometry` 发布。需要冷页流送时使用 [FVirtualStreaming](Public/GPUDriven/VirtualStreaming.h)。每批给出新的 VFS 借用，向任务系统提交按范围读取和解码。驱动线程轮询 `Poll`。短读、损坏、取消、过期反馈与错误预算保留上一版发布。
2. 根页常驻。增量计划按需求、父页闭包、驻留页数、单批安装数和可用几何字节数选择页面，先卸后装。预算不足以容纳根页时只保留根页。`GeometryBytes` 统计驻留页，`ConvertedBytes` 统计当批新转换的页，`PoolBytes` 包括池内空闲窗口。三者与预算统一按每个顶点 16 字节（位置及域号 8、法线 4、UV 4）、每个索引 4 字节计费。法线贴图所需的可选切线每顶点另计 16 字节。公共解码表、普通场景、CPU 元数据、临时内存与其他在途版本均不计入页预算。
3. 使用 `FVirtualGeometry::Scene` 作为视图场景。每份在途反馈使用独立目标，目标必须实际具有描述的容量与用法。回收环等待的是对应执行结果和同一设备的完成点。不要覆盖在途页或把一个视图的目的缓冲分配给另一视图。
4. 流送时每个飞行槽独占几何缓冲，固定前缀保存普通场景。几何按页分配窗口，比较该槽实际保留的地址和不可变页身份。移入或移动时写入对应区间。卸出仅撤掉引用。空洞继续复用，超预算时压紧。容量变化可能导致单个缓冲重建。候选和簇元数据仍需更新，等尺寸时按 4 KiB 区块合并连续变更。
   普通网格按网格版本共享所有 LOD 的模型空间位置量化域。NanoMesh 按文件共享所有簇和页的域，由元数据一次确定，换页不改域号。每个池最多容纳 65,536 个域，超限时拒绝发布。刚体的源包围盒应覆盖全部 LOD，后端按需补齐位置还原误差。样条等变形代理由调用方提供覆盖还原误差和完整变形范围的包围盒。
5. `FVirtualStreamStats` 分别记录读取、转换、有效几何和含空洞的池容量。`FOutput::Uploads` 是主视图本次入槽的写入计划，统计顶点、索引、变化窗口、全部场景字节和新建常驻缓冲数。只在图被接纳后计入提交量，口径不含 RDG 临时数据和独立提供方。录制阶段尚未改写旧资源。写入部分失败时撤销本槽缓存，重试重新准备。项目保活外部资源、Bindless 登记、服务借用和提供方，直到最后一次使用结束。

## 验证

[CPU 契约](../../../../Tests/Integration/GPUDrivenBackendTests.cpp)、[整图宿主](../../../../Tests/Integration/GPUDrivenTests.cpp)、[着色参数](../../../../Tests/Integration/ShaderParametersTests.cpp) 和 [页管理](../../../../Tests/Integration/StreamingCoreTests.cpp) 分开验证。启用 PC 样例和外部提供方测试后，从仓库根目录执行两套 Windows 预设。

```powershell
foreach ($preset in 'windows-development', 'windows-shipping') {
    cmake --preset $preset -DBUILD_TESTING=ON -DMAHO_BUILD_SAMPLES=ON -DMAHO_TEST_EXTERNAL_PROVIDERS=ON
    cmake --build --preset $preset
    ctest --preset $preset --output-on-failure
    ctest --preset $preset -V -R '^Graphics[.]GPUDriven' --repeat until-fail:5
}
```

重复测试中会主动拒绝提交并触发一次录制异常以检查阴影页缓存恢复。开发配置下可见预期的 RDG 失败诊断。验证层错误和警告均须为零。配置、计时口径和已验范围见 [Graphics 验收记录](../../../../Docs/GraphicsAcceptance.md)。
