# GPU Driven 场景后端与绘制

适用于 PC 的 `ERenderProfile::GPUDriven`，消费项目选定的 3D 场景快照。后端与绘制分开链接。使用者可以在工具里只做场景转换，也可以向绘制端交付自己生成的只读数据。参考 [Maho2 GPUDriven](https://github.com/InputWindy/Maho2/tree/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/GPUDriven)，归属见 [LICENSE.Maho2.txt](../../../../LICENSE.Maho2.txt)。

| CMake 目标 | 用途 |
| --- | --- |
| `Maho::GPUDrivenTypes` | [输入、场景数据及 IBackend](Public/GPUDriven/Backend.h)。替代生产者只依赖此接口 |
| `Maho::GPUDrivenBackend` | `CreateBackend()` 提供默认转换实现，无需启动设备、ECS 世界或模块管理器 |
| `Maho::GPUDrivenRenderFeature` | [FGPUDrivenRenderFeature](Public/GPUDriven/GPUDrivenRenderFeature.h) 消费 `shared_ptr<const FScene>`，不链接默认生产者 |

## 如何接入

1. 项目按图选取 `Gameplay::FRenderSceneSnapshot`，另行提供网格的全部 LOD 载荷、实例流、姿态、地形参数和材质 GUID 行表。它们只需活到同步的 `Build` 返回。使用同一后端实例时串行调用，失败检查空结果和诊断。替代后端也须保证数据不可变、所有顶点及活跃骨骼索引有效、变形满足对应工厂契约。
2. 用同一顺序的 `FSurface` 数组创建绘制 Feature。宿主初始化 RenderFramework，检查 `AttachExternalFeature` 的返回值。由宿主推进 Material 异步编译，确认 `IsReady()` 后提交第一张图。宿主在构建时声明 RHI、ShaderCompiler、RDG、Material 和所需依赖。只有需要实际发布 Gameplay 快照的宿主才需安装 RenderScene。
3. 在项目的 `OnBeforeRecordInline` 或更早执行的 Feature 内把 `FView` 写入图的黑板。若使用项目的 `UserFrameData`，由项目解释其类型。采用相对于快照原点的列主序视投影矩阵和 [0,1] 裁剪深度。颜色视图使用反向 Z。提供与每个地形 GUID 对应的高度纹理。视图内的借用覆盖本图声明阶段。
4. 在后续 Feature 里读取黑板的 `FOutput`。使用图内颜色与深度、可见列表、间接指令、每批计数时，向 RDG 声明对应访问。颜色也可通过 `GPUDriven.Color` 取得。纯深度视图只交付深度与相应间接数据。空场景按目标的载入约定处理且 `BatchCount == 0`，此时没有间接缓冲区。宿主按需组合 UI、后处理或呈现。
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

## 量化池

`FScene` 保存 CPU 原始顶点，`VertexDomains` 必须与 `Vertices` 等长，逐项索引 `QuantizationBounds`。同一普通网格各 LOD 共用一个模型空间域。独立后端须保证几何经过量化仍可绘制，提供覆盖解码和形变后几何的保守包围盒。网格以同一文件为单位共享 NanoMesh 解码域。新烘焙的 NMC3 在文件内统一量化精度。旧文件可以读取，如页间已产生坐标差异则须重新烘焙。跨文件或与普通几何拼接时仍需资产生产方保证接缝一致。

[Material 顶点工厂](../../../../Docs/ShaderParameters.md#量化顶点与深度) 统一管理读取和格式。刚体与样条每顶点基础数据 16 字节，其中位置 8 字节。只要本次候选中的刚体或样条使用法线贴图，整个池追加每顶点 16 字节的切线流。可见性、软件光栅和材质解析复用同一存储缓冲。蒙皮顶点和地形高度图沿用各自格式。

- 普通几何按 4096 顶点分块。域表与布局稳定时只重新编码发生变化的块，分别对各流按 4 KiB 比较并上传差异。更换快照仍会比较 CPU 输入，复用同一个不可变快照可以直接命中驻留包。
- 文件页安装时只编码一次，CPU 页面保留可选切线供不同材质使用。按飞行槽匹配强引用和地址，驱逐无需清空旧范围。布局变化即使字节容量相同也会重写各平面。
- `EncodedVertices` 统计普通几何的 CPU 重编码数。`QuantizedPoolBytes` 为本槽量化缓冲容量，包含表头、域及选用的切线，不含索引和蒙皮。`VertexDecodeUploadBytes` 单列解码元数据。`VertexUploadBytes` 包含顶点和可选切线，后者另见 `TangentUploadBytes`。以上上传量都计入 `ResidentUploadBytes`。

## 绘制与边界

| 代理 | 顶点工厂与数据 |
| --- | --- |
| StaticMesh、InstancedStaticMesh、Foliage、DynamicMesh、HLOD | Quantized 共享量化顶点、索引和对象表。动态几何匹配版本。每个实例独立剔除，材质优先级从实例、组件到网格默认值 |
| SkeletalMesh | Skin 使用当前和上一姿态的骨骼矩阵，包含逆绑定变换。未指定姿态时使用绑定姿态 |
| SplineMesh | QuantizedSpline 使用轴向区间、Hermite 曲线、参考轴和滚转。转换时检查实际采样顶点的变形是否退化 |
| Landscape | Landscape 以网格索引和高度图驱动顶点。相同规格的网格共用索引，LOD 步长依次为 1、2、4 等，保留末行末列 |

- `GPUDriven.ResetCounts` 清计数，`GPUDriven.Cull` 按掩码、包围盒视锥和投影大小选择可见 Section 与 LOD。每个候选最多输出一项，分批原子追加到互不重叠的区间。上游应提供覆盖变形后的保守包围盒。HLOD 依照已发布代理绘制，源对象与合并对象的互斥由发布方决定。
- `GPUDriven.Opaque` 在同一组颜色和深度附件上切换工厂。刚性对象共享一个 `DrawIndexedIndirectCount`，按 `FirstInstance` 查可见行，再取对象变换和材质。硬件完成索引。骨骼、样条和地形按对象绑定各自的数据，每对象一组间接指令。GPU 计数直接供绘制使用。每批候选数须满足设备间接绘制上限。
- 桌面路径要求 Bindless、间接绘制计数、非零 FirstInstance、单采样和 D32 反向深度。软件光栅另外要求 64 位缓冲原子。缺少能力时拒绝相应路径。单层地形拒绝权重图，地形跨块接缝与上帧样条参数没有相应输入。

## 从快照到绘制

每次记录以一张图为单位。项目通过 `FView` 选择所需资源与阶段。后端不自行接管呈现、线程调度或项目帧循环。项目可以给同一张图增加 `FCaptures`，共享场景和设备资源，分别声明相机、可见层、遮挡历史、光照。下游从 `FCaptureOutputs` 取出同序结果。`LodScale` 为正数，默认 1，较大时选择较细的层级。没有消费者的临时结果允许 RDG 裁剪。

| 阶段 | 生产者、输入和输出 |
| --- | --- |
| CPU 空间层次 | [BuildHierarchy](Public/GPUDriven/Hierarchy.h) 用借用中的 SpatialAccel 构建并导出扁平 BVH。传入旧快照可以按候选索引重拟合。新旧快照可以同时在途，候选数量变化重新建树。大量空间重排后可以主动传空重建，以恢复树的剔除效率 |
| GPU 初筛 | 各工作项遍历自己的子树，按跳转位置略过整支。虚拟几何再做实例筛选、间接分层遍历、簇选择与按页统计。对同一发布的所有视图都须提供匹配的虚拟切面 |
| 深度图集 | 在 `FView::DepthOnly` 指定单采样 D32 图内目标和可选的矩形区域。深度捕获按列表顺序先于主视图，颜色捕获在主视图之后。每张图集仅首个视口可执行整图清除，后续区域使用载入。同一图集统一使用常规或反向 Z。不透明物体仅执行顶点阶段，遮罩物体另取 UV 和 alpha 裁剪，透明物体不投射深度。纯深度视图不接入 HZB、可见性解析和光照。其遮罩来自材质 alpha，不执行可见性路径的风摆和独立 R8 蒙版 |
| 遮挡与补画 | 每个相机按 `FOcclusion::Describe` 创建独立的两张金字塔。首图、尺寸改变和相机切换时不传历史图。前一图遮挡的物体会用本图首轮深度再测一次，解除遮挡时在同一图加载原附件并补画。提交被接纳后才交换历史和目标。对具有有效包围球的 NanoMesh 簇，在支持的投影下对屏幕矩形做保守收紧。近裁剪面相交、非对称透视、风摆或缺少包围球时保留包围盒 |
| 可见性 | [FVisibility](Public/GPUDriven/Visibility.h) 选择按三角形 ID 解析、每 8×8 像素的材质分类，或精确的计数、预留、散射和校验。小三角形可启用计算光栅，以一次 64 位原子写入深度和 ID。硬件与软件批次共同生成间接参数，风摆和 R8 蒙版在两条路径使用相同的参数 |
| 材质 | `FSurface` 的模型包括 DefaultLit、StylizedToon、SubsurfaceFoliage、Unlit、WaterOptical。支持 UV 缩放偏移、基色与法线、ORM、自发光和卡通阴影色。ORM 的 G、B 通道分别乘以材质的粗糙度和金属度。第三个附件存放共享指数自发光、模型、阴影色和环境遮蔽。Masked 在写深度前用材质透明度与基色贴图的 alpha 做裁剪。可编程风摆和单独的 R8 蒙版用于走可见性路径的不透明刚体 |
| 光照 | [FLighting](Public/GPUDriven/Lighting.h) 接入快照和项目灯光。可选 16×9×24 分簇网格，或 MegaLights 候选采样与空间复用。延迟光照使用法线、金属度、粗糙度、模型、场景深度和间接光。延迟光照可选指数高度雾，以相对坐标的 Y 轴表示高度，密度 0 时关闭。轻量直绘与透明前向只使用方向光参数 |
| 阴影 | 接入独立的虚拟阴影页，或提供已有的 2×2 级联阴影图、矩阵和强度。级联路径按投影覆盖选级并做九点 PCF。两种阴影输入互斥。图集可以由同图的四个纯深度视图生成，级联矩阵和分割策略由项目选择。见[图集测试](../../../../Tests/Integration/GPUDrivenDepthTests.h) |
| 透明绘制 | 光照完成后只读深度，使用独立的单颜色附件前向 Pass 做 alpha 混合。遵循上游分桶语义，桶内不保证透明层的前后排序。主计数与补画计数均不包含该透明桶 |

## 独立提供方

- [NanoMesh](../../../Asset/NanoMesh/README.md) 提供 `Maho::NanoMeshTypes`、`Maho::NanoMesh` 和可替换构建器。离线按材质区段构建簇、层次、简化误差和压缩页。带必选校验的 NMC3 使用独立标识。旧 NSM3 数据需重新构建。
- [StreamingCore](../../../Asset/StreamingCore/README.md) 的 CPU 目标包括页分配、反馈排序和实例表。可选的 `Maho::StreamingGPU` 提供 RDG 脏行散射和非阻塞读回环。GPUDriven 不会替调用方等待 GPU 或从回调线程访问 ECS。
- [VirtualShadowMap](../../VirtualShadowMap/README.md) 的纯数据目标为 `Maho::VirtualShadowMapTypes`，提供方接口为 `Maho::VirtualShadowMapInterface`，默认提供方为 `Maho::VirtualShadowMap`。上游 Feature 通过 `IVirtualShadowMap::Record` 提交接收点、光源、遮挡数据和世界空间投射三角形或图内缓冲。输出的 `Shadows` 交给同图的光照。方向光、点光六面和聚光使用独立页表区间，128×128 物理页按驻留和失效状态更新。同一实例一次只允许一张尚未执行的图。执行后用 `Observe` 关联图，只有接纳的结果可以复用。独立图集使用不同实例，局部失效覆盖变化前后包围盒。可选 `MarkDepth` 在后续 Pass 根据真实深度计算接收掩码与页需求。参见 [VSM 接入测试](../../../../Tests/Integration/GPUDrivenVirtualShadowTests.h)。
- [SurfaceCache](../../SurfaceCache/Public/SurfaceCache/SurfaceCache.h) 在 CPU 构建网格卡片和天空 SH、立方体各级 mip。项目选用默认 `Maho::SurfaceCache` 或自行装配 `ISurfaceCache`。首次 `Upload` 后，使用同一组持久纹理进行按预算的 `Relight` 或 `ReadOnly`。通过 `FSurfaceCache::Provider` 交付同图卡片、深度、辐射图集和天空。也可单独选择 [屏幕探针和混合反射](../../SurfaceCache/Public/SurfaceCache/ScreenSpace.h)。历史和当前目标不能共用同一资源。只读视图可以共享图集。需要不同光照结果时分别持有驻留集，或先消费前一版结果再更新。覆盖球能排除较远对象，卡片查询仍会遍历对象表。VoxelSDF 单列，当前路径不依赖它。参见 [图集与屏幕空间测试](../../../../Tests/Integration/GPUDrivenSurfaceCacheTests.h)。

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
