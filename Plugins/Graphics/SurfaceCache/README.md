# SurfaceCache

这套 PC 图形后端为 GPU Driven 生成可复用的卡片辐射图集和天空数据。网格分卡、光栅捕获、页布局、天空积分、重照明、屏幕探针和混合反射源自 [Maho2 SurfaceCache 73e19235](https://github.com/InputWindy/Maho2/tree/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/SurfaceCache)，归属见 [LICENSE.Maho2.txt](../../../LICENSE.Maho2.txt)。

| 构建目标 | 用途 |
|---|---|
| `Maho::SurfaceCacheTypes` | 只引用卡片记录、对象表和本图的 `FBinding` |
| `Maho::SurfaceCacheInterface` | 引用 `ISurfaceCache`、`IScreenSpace` 和请求协议，项目可注入自己的实现 |
| `Maho::SurfaceCache` | 默认实现，工厂为 `CreateSurfaceCache()` 和 `CreateScreenSpace()` |

## 数据与更新

1. 以一个捕获材质为单位传入三角网格。顶点位置、法线和光源均使用视图的相对世界坐标。调用 `Build` 烘焙卡片并打包到 128 × 128 的物理页，卡片的两边按宽高比分别选择 16 至 128 的二次幂。默认每方向生成一张卡，开启 `Clustered` 时按表面采样聚类。输入非法、对象 ID 重复或图集容量不足会返回失败并保留旧输出。材质输入是常量基色、发光和不透明度，取值范围均为 [0,1]。
2. 调用 `BakeSky` 生成 RGBA16F 立方体的六面和完整 mip 链，同时对球面立体角积分得到 9 组 RGB 系数。烘焙步骤只使用 CPU。重复使用同一个烘焙结果，无需逐图重复光栅或做天空积分。
3. 驱动线程在挂接时调用 `Initialize`。每张图在 GPU Driven 之前调用 `Record`，将 `FOutput::Binding` 交给 `GPUDriven::FSurfaceCache::Provider`。绑定中的资源句柄仅属于本图。提供方使用 RDG 调度复制和计算，录制时不访问可变场景，不阻塞上传或回读。
4. 单图任务省略 `Resident`，每次得到独立临时图集。跨图使用时创建 `FAtlas`，将 `Describe` 返回的描述与对应的八个物理纹理句柄交给提供方导入。应用独占图集的寿命，所有图使用同一 RDG 服务，只有这个提供方更新它。销毁前等待所有在途访问结束。每个独立更新的图集使用单独的提供方。
5. 捕获和天空以不可变共享快照提交。重新烘焙应产生新对象，已交付对象即使有其他引用也禁止原位修改。卡片、天空和图集各自保留到使用结束。驻留声明获取本图的提交票据，下次声明时自动核对。构图取消或录制失败保留旧图集。设备可能已部分写入时重新初始化。只有获接纳后才推进照明版本与延期计数。正在等待确认的写入不产生可命中的历史，下一次写入可全量初始化，不在 CPU 上等待。图集停止使用、贡献者全部移除或设备失效时调用 `Reset()`，释放后端持有的 CPU 引用和提交结果，再释放 RDG 服务。

## 卡片失效与预算

提供方对照上一份接纳的输入，自动选择本次 `FOutput::Update`。GI 消费方只借用本图绑定。外部预建图集的内容更新仍归外部提供者。

| 场景 | 行为 |
|---|---|
| 首次使用、纹理换代、换捕获或天空 | `Upload` 初始化全部卡片，跳过旧的辐射、矩和帧数。 |
| 太阳或遮挡变化 | 比较光照值、投影矩阵、偏差和 `SunDepthRevision`。使用太阳深度时由生产者标识深度内容，零版本表示内容未知，每次按变化处理。图内深度句柄不跨图比较。 |
| 局部光变化 | 用同一份捕获的对象索引查询变化前后两段影响范围，按卡片包围盒裁剪。移动和删除也清除旧位置的影响。光照失效走 `Relight`，重建卡片的时域计数和矩，不混入过期辐射。 |
| 输入稳定 | 关闭反弹时 `ReadOnly` 只发布当前图的卡片和对象记录，无需重照明、纹理上传或复制。启用反弹时只在所需历史有效时复制上一张辐射图。 |
| 允许延期且没有可执行的有效工作量 | `Deferred` 发布有标识的旧照明。部分重照明同样在 `FBinding::DeferredCards` 和 `OldestDeferred` 中给出剩余数量和最久延期次数。 |

每张卡按一个工作项计，额度取 `CardBudget` 与当前 Feature 剩余额度的较小值。默认不限制工作量。零额度关闭可选刷新。首次初始化和已到期的卡片必须完成，超支量见 `OverBudgetCards`。字节硬限包括卡片表、对象索引、上传缓冲、调度数据、临时图集与反弹历史副本，不重复计入应用持有的驻留纹理。超限时拒绝当前图，不能继续发布。

默认 `MaxDeferredUpdates=0` 保证不使用过期照明。项目可显式允许有限次数的延期，按图集获接纳的更新次数计算，最大取值为 `UINT32_MAX-1`。到期卡片优先，其余按当前捕获的反馈命中数、距离和轮转次序选取。非空反馈必须带 `FeedbackSource` 快照，来自旧捕获的反馈会被忽略。相同卡片的命中数相加，溢出或越界时拒绝更新。光照变化期间停用依赖旧数据的反弹。可选反弹按轮转次序保留一个更新机会，避免冷热差异造成长期饥饿。

`Build` 在对象超过 8 个且存在有效覆盖半径时生成 [FCardLookup](Public/SurfaceCache/CardLookup.h)。前 N 个对象保留原顺序，后接每节点 32 字节的包围盒树和每对象 4 字节的索引。每叶最多 8 个对象，查询在着色器中跳过无关子树后仍执行逐对象、逐卡片的精确筛选。零半径等无界记录始终参与，深度容差大于 1 时遍历原表。对象表变动后需要重建索引，旧内容会在图声明时被拒绝。独立提供方通过 `FBinding::IndexedObjects` 说明布局，原始表使用 `GPUDriven::FSurfaceCache::Lookup` 显式传入。

多视图可共享同一份只读图集。每份 `FBinding` 指向图中的实际纹理，后续写入会改变这些纹理的内容。如果两个视图需要各自更新光照，应使用两套独立的 `FAtlas` 和对应的独立提供方。共用纹理的图须在同一 RDG 服务内按数据依赖顺序执行。

## GPU Driven 的实例贡献

场景关联的卡片通过 [`GPUDriven::BuildSurfaceCapture`](../Features/GIRenderFeature/Public/GIRenderFeature/GIRenderFeature.h) 在 CPU 烘焙前选择贡献者。生产方为每份捕获材质选择一种几何表示，给出冻结场景、该场景内的候选下标和对应的世界相对空间网格。引用只在调用期间借用。候选下标只在所属场景版本内有效，不能随场景替换而沿用。`FMesh::Id` 是图集里的独立标识。独立工具的 `ISurfaceCache::Build` 和外部卡片表仍由提供方决定归属。

```cpp
using namespace Maho::GPUDriven;
FView GI{};
GI.Scene = FrozenScene;
GI.IndirectCapture = true;
GI.VisibilityMask = CaptureLayers;
const std::array Sources{
    FCardCaptureSource{FrozenScene.get(), LeftCandidate, &LeftMesh},
    FCardCaptureSource{FrozenScene.get(), RightCandidate, &RightMesh}
};
if (!BuildSurfaceCapture(GI, Sources, Cache, AtlasEdge, Capture, Error)) return false;
```

筛选仅依据视图与候选的层交集及 `ContributeGI`。主视图、普通采集和投影开关互不替代，未参与贡献的对象仍能接收间接光。被排除的候选不消耗图集容量，可省略捕获网格。选择后的网格 ID 必须唯一。

变更参与项、层、几何或捕获材质后，生产方重新选择输入并烘焙。该适配入口会清空上一次输出。失败时终止当前更新。成功且没有贡献者时，调用 `Reset()`，跳过图集的 `Record`，将 `FLighting::SurfaceCache` 置空，独立传入 `SkySH`。这条路径保留天空漫反射，不采样旧卡片或旧天空立方体。再次得到卡片时以 `Upload` 初始化这次捕获，清空旧反馈和光照历史。已发布到其他图的输入和在途存储仍遵守原有生命周期约定。

## 可选屏幕空间计算

在已有场景颜色、反向深度和世界法线/粗糙度后，调用 `RecordGather` 得到逐探针 8 × 8 八面体方向图。调用 `RecordReflections` 生成反射、命中信息和每个 8 × 8 屏幕块的分类，可选择使用探针输出。两者可分别启用。历史输入为空时执行首图路径。跨图累积需要两组独立读写资源和前一视图的投影矩阵，视图切换或分辨率变化时重新开始累积。输出可交由下游合成或显式导出。

屏幕路径使用透视相机，反向深度范围为 [0,1]，图像 Y 轴向下。卡片捕获采用调用方提供的几何和材质值，体素距离场另行接入。图集按不可变捕获快照管理，超出容量时由项目选择下一批已驻留对象。示例和 GPU 回读断言见 [GPUDrivenSurfaceCacheTests.h](../../../Tests/Integration/GPUDrivenSurfaceCacheTests.h)。
