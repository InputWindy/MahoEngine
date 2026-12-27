# VirtualShadowMap

方向光、点光和聚光的虚拟阴影页提供方。源自 [Maho2 VirtualShadowMap](https://github.com/InputWindy/Maho2/tree/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/VirtualShadowMap)，授权见 [LICENSE.Maho2.txt](../../../LICENSE.Maho2.txt)。

| CMake 目标 | 适用场合 |
| --- | --- |
| `Maho::VirtualShadowMapTypes` | 绘制端只读取 [FVirtualShadows](Public/VirtualShadowMap/Types.h) 和投影数据 |
| `Maho::VirtualShadowMapInterface` | 上层通过 [IVirtualShadowMap](Public/VirtualShadowMap/VirtualShadowMap.h) 编排，或实现其他页分配与投影策略 |
| `Maho::VirtualShadowMap` | 使用 `Maho::VirtualShadow::Create` 构造默认实例，分配独立的物理深度池 |

## 接入与寿命

1. 在驱动线程按实例调用。每实例绑定同一个 RHI 设备和 RDG 资源域，独立的图集使用独立实例。每页 128 × 128，`FConfig::PoolPagesXY` 指定每边的物理页数。
2. 在光照声明前调用 `Record`，提供方向光或局部灯、接收点及世界空间的不透明投影三角形。二选一使用 CPU 位置列表或图内 `float3` 存储缓冲，坐标原点与该视图一致。可提供接收掩码、页面扩张和按最远反向深度构造的遮挡层级。项目负责选择投射几何和接收点。
3. 默认修订号 0 按动态内容绘制。非零修订号允许缓存静态内容。局部改变时传入变化前后的包围盒。投影变化、失效和驱逐均须重新绘制相关页。通过 `FResult::Stats` 区分申请、复用、绘制、失效、驱逐和当前驻留。
4. 在同一图内把 `FResult::Shadows` 交给光照。图内快照不可跨图保留。需要从实测深度生成下一批页需求时使用 `MarkDepth`，反馈留在 GPU。如需读回，由宿主选择异步传输和完成点。
5. 每实例同时只允许一张尚未执行的图。声明失败时放弃该图。执行后立即用该图的 `FRDGExecution` 调用 `Observe`，即使仍为 Pending 也无需阻塞下一张图。只有 Accepted 允许复用此次内容。Pending 可以在下次声明前再次查询，否则下一张图重新填充。中途取消或失败不能提交新缓存。
6. 停止前排空所有使用该实例的图，再调用 `Shutdown`。无法安全排空的设备故障走 `OnDeviceFault`。提供方代码须保活到实例释放。

[集成测试](../../../Tests/Integration/GPUDrivenVirtualShadowTests.h) 包含同图深度标记、物理页渲染、局部失效、页池压力、交错声明、弃图、录制失败和连续提交。级联阴影是 [GPU Driven](../Features/GPUDrivenRenderFeature/README.md) 的另一种输入，同一视图只能选择一种阴影来源。
