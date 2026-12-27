# VirtualShadowMap

方向光、点光和聚光的虚拟阴影页提供方。源自 [Maho2 VirtualShadowMap](https://github.com/InputWindy/Maho2/tree/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/VirtualShadowMap)，授权见 [LICENSE.Maho2.txt](../../../LICENSE.Maho2.txt)。

| CMake 目标 | 适用场合 |
| --- | --- |
| `Maho::VirtualShadowMapTypes` | 绘制端只读取 [FVirtualShadows](Public/VirtualShadowMap/Types.h) 和投影数据 |
| `Maho::VirtualShadowMapInterface` | 上层通过 [ILiveShadowMap 或 IVirtualShadowMap](Public/VirtualShadowMap/VirtualShadowMap.h) 编排，或实现其他页分配与投影策略 |
| `Maho::VirtualShadowMap` | 使用 `Maho::VirtualShadow::CreateLive` 或 `Create` 构造默认实例，分配独立的物理深度池 |

## 当前视图的方向光

在设备和图资源域内创建一个 `CreateLive(Context, Config, Error)` 实例。默认图集是 32 × 32 页，每页 128 × 128，R32_UInt 常驻占 64 MiB，另有图内深度附件、命令及临时缓冲。按设备限制设置 `PoolPagesXY` 与 `MaxCommands`。要求支持带数量的间接索引绘制、非零 firstInstance 和相应的多绘制能力。需要采样遮罩贴图时还须有已启用的 bindless。检查工厂结果和每次声明结果。

- 在接收面深度完成后、光照之前声明 `ILiveShadowMap::Record`。提供单采样反向 Z 的 D32 或 R32 浮点采样纹理、裁剪到场景空间矩阵、方向光和 [FPageGeometry](Public/VirtualShadowMap/Types.h)。生产方验证索引、材质与簇范围，保证包围盒覆盖顶点。空几何仍须清除失效页。
- `MarkDepth` 从本图深度标记需求。保留仍被请求的物理页，按虚拟地址顺序将缺页与空槽配对。分配在 GPU 上按位图和前缀计数完成。只有缺页或失效页参加几何分类。按投影层将簇包围盒投到页表，压紧间接命令，在一个作用域里清脏页并绘制。输出的 `Shadows` 在同图光照时使用，主路径无反馈读回。
- `Revision = 0` 每图重绘。非零版本一致且投影兼容时，复用上一张已接纳图中仍被请求的页，支持整页平移。局部变化可维持版本并传入前后两个包围盒。坐标相对场景原点。提交前保留所有未确认的失效区域。跨原点、几何、材质、贴图或投影策略变更时须同步更新数据和版本，避免旧内容继续生效。
- `Counters` 的前八个 uint32 依次为已发出命令、请求页、命中页、安排重画页、池不足页、命令不完整页、所需命令和已发出三角形。命令数与三角形数使用 32 位计数。完整发布页数为请求数减去两种缺页。命令超预算时整页撤销并清除其缓存与绘制任务，已发命令中可能含作废任务。并行竞争命令预算时不保证哪一页完整。监控两种缺页以调整容量。
- 实例由同一驱动线程串行使用，一次只允许一张未观察的图。声明失败须放弃图。执行后用该图的 `Observe` 交接结果。Pending 允许再次观察或直接开始下一次重建，只有 Accepted 能复用。资源和实现保活到在途图全部退出，然后调用 `Shutdown`。设备故障不能排空时改用 `OnDeviceFault`。

[实时路径验收](../../../Tests/Integration/GPUDrivenLiveShadowTests.h) 覆盖贴图裁剪、滚动复用、局部失效、稳定分配、池和命令容量耗尽、拒绝提交、弃图及多图在途。极大三角形跨越多个物理页时，片元边界裁剪仍可能产生额外光栅开销。

## 显式接收点与局部灯

以下为 `Create` 和 `IVirtualShadowMap` 的独立接口。

1. 在驱动线程按实例调用。每实例绑定同一个 RHI 设备和 RDG 资源域，独立的图集使用独立实例。每页 128 × 128，`FConfig::PoolPagesXY` 指定每边的物理页数。
2. 在光照声明前调用 `Record`，提供方向光或局部灯、接收点及世界空间的不透明投影三角形。二选一使用 CPU 位置列表或图内 `float3` 存储缓冲，坐标原点与该视图一致。可提供接收掩码、页面扩张和按最远反向深度构造的遮挡层级。项目负责选择投射几何和接收点。
3. 默认修订号 0 按动态内容绘制。非零修订号允许缓存静态内容。局部改变时传入变化前后的包围盒。投影变化、失效和驱逐均须重新绘制相关页。通过 `FResult::Stats` 区分申请、复用、绘制、失效、驱逐和当前驻留。
4. 在同一图内把 `FResult::Shadows` 交给光照。图内快照不可跨图保留。需要从实测深度生成下一批页需求时使用 `MarkDepth`，反馈留在 GPU。如需读回，由宿主选择异步传输和完成点。
5. 每实例同时只允许一张尚未执行的图。声明失败时放弃该图。执行后立即用该图的 `FRDGExecution` 调用 `Observe`，即使仍为 Pending 也无需阻塞下一张图。只有 Accepted 允许复用此次内容。Pending 可以在下次声明前再次查询，否则下一张图重新填充。中途取消或失败不能提交新缓存。
6. 停止前排空所有使用该实例的图，再调用 `Shutdown`。无法安全排空的设备故障走 `OnDeviceFault`。提供方代码须保活到实例释放。

[集成测试](../../../Tests/Integration/GPUDrivenVirtualShadowTests.h) 包含同图深度标记、物理页渲染、局部失效、页池压力、交错声明、弃图、录制失败和连续提交。级联阴影是 [GPU Driven](../Features/GPUDrivenRenderFeature/README.md) 的另一种输入，同一视图只能选择一种阴影来源。
