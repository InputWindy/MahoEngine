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
4. 单次任务可省略 `Resident`，使用临时图集。跨图复用时按 `Describe` 创建应用持有的八张纹理，每张图重新导入。首次使用、替换捕获或天空后选 `Upload`。只有确认该图提交成功后，才能复用已上传内容。所有在途访问完成后才可销毁纹理。编图或提交失败时中止该图，丢弃本次输出，必要时重新上传。
5. `Relight` 支持方向光、投影深度遮挡、局部灯、天空 SH、逐像素历史和一次间接反弹。有刷新预算时将重复反馈按卡片合并，根据命中数和距离挑选待更新卡片。零反弹路径对同一像素原位更新，开启反弹才复制上一张辐射图。缓存不变时可选 `ReadOnly`。热路径仍为当前图提供卡片及物体记录，照明更新还需小型参数和工作列表。

`Build` 在对象超过 8 个且存在有效覆盖半径时生成 [FCardLookup](Public/SurfaceCache/CardLookup.h)。前 N 个对象保留原顺序，后接每节点 32 字节的包围盒树和每对象 4 字节的索引。每叶最多 8 个对象，查询在着色器中跳过无关子树后仍执行逐对象、逐卡片的精确筛选。零半径等无界记录始终参与，深度容差大于 1 时遍历原表。对象表变动后需要重建索引，旧内容会在图声明时被拒绝。独立提供方通过 `FBinding::IndexedObjects` 说明布局，原始表使用 `GPUDriven::FSurfaceCache::Lookup` 显式传入。

多视图可共享同一份只读图集。每份 `FBinding` 指向图中的实际纹理，后续写入会改变这些纹理的内容。如果两个视图需要各自更新光照，应使用两套独立的 `FImages`，或在第二次更新前声明完第一次更新的全部读取操作。共用纹理的图须在同一 RDG 服务内按数据依赖顺序执行。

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

变更参与项、层、几何或捕获材质后，生产方重新选择输入并烘焙。该适配入口会清空上一次输出。失败时终止当前更新。成功且没有贡献者时，跳过图集的 `Record`，将 `FLighting::SurfaceCache` 置空，独立传入 `SkySH`。这条路径保留天空漫反射，不采样旧卡片或旧天空立方体。再次得到卡片时以 `Upload` 初始化这次捕获，清空旧反馈和光照历史。已发布到其他图的输入和在途存储仍遵守原有生命周期约定。

## 可选屏幕空间计算

在已有场景颜色、反向深度和世界法线/粗糙度后，调用 `RecordGather` 得到逐探针 8 × 8 八面体方向图。调用 `RecordReflections` 生成反射、命中信息和每个 8 × 8 屏幕块的分类，可选择使用探针输出。两者可分别启用。历史输入为空时执行首图路径。跨图累积需要两组独立读写资源和前一视图的投影矩阵，视图切换或分辨率变化时重新开始累积。输出可交由下游合成或显式导出。

屏幕路径使用透视相机，反向深度范围为 [0,1]，图像 Y 轴向下。卡片捕获采用调用方提供的几何和材质值，体素距离场另行接入。图集按不可变捕获快照管理，超出容量时由项目选择下一批已驻留对象。示例和 GPU 回读断言见 [GPUDrivenSurfaceCacheTests.h](../../../Tests/Integration/GPUDrivenSurfaceCacheTests.h)。
