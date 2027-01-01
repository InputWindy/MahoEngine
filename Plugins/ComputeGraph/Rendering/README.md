# 设备计算结果接入 GPU Driven 刚体

应用按需链接 `Maho::ComputeRendering`，引入 [DeviceObjects.h](Public/ComputeRendering/DeviceObjects.h)。这个头文件目标连接 [设备列视图](../Particles/Device/README.md) 和 [IGeometryOperation](../../Graphics/Features/GeometryRenderFeature/Public/GPUDriven/GeometryOperation.h)。逻辑计算图与模拟模块可以单独构建。

1. 在几何声明前，用 [FBufferState](../Device/README.md) 录制一次设备更新。在回调中执行 `AddKernel` 声明的瞬态节点，取出 `Run.Get<FDeviceView>(Output)`。保留设备列视图到本图声明结束。
2. 录制成功后，将视图和 `Ctx.Pipelines.GetOrCreateComputePipeline(Projector)` 传给 `TDeviceObjects<FProjectCS>`。可用 `Ctx.Blackboard->Emplace` 在本图持有操作。将操作地址放进主视图 `Operations`，地址数组也须活到声明结束。捕获可继承主视图操作。
3. 由应用的着色器实现 `static bool BindColumns(const FDeviceView&, FParameters&)`，检查列存在、步幅和其他布局约束，把 `Column(i)->Offset` 等参数传给着色器。偏移单位是 32 位字，已包含切片起点。适配器绑定下表字段并检查调度容量。
4. 设备状态所有者负责提交确认、取消、重试和资源退役。声明失败时放弃整张图。仅在提交获接纳后发布新版本。每次重试重新获得列视图，不能复用旧图的地址或句柄。

| 必需参数 | 访问 | 含义 |
| --- | --- | --- |
| `Columns` | `MAHO_READ_BUFFER` | 本图由上游设备 Pass 写出的列缓冲区 |
| `Original` | `MAHO_READ_BUFFER` | 原始场景完整对象表 |
| `Objects` | `MAHO_WRITE_BUFFER` | 输出对象表，按本次写入范围从零编号 |
| `First`、`Count` | `MAHO_SHADER_VALUE(std::uint32_t, ...)` | 目标在完整对象表中的首行与行数 |

`HasDeviceObjectBindings` 在编译期检查必需字段的访问权限和类型。声明为可读写的 `Columns` 会破坏上游版本。录制时还会核对源缓冲区写入次数，防止额外参数通过别名写回模拟结果。

一维着色器先丢弃 `i >= Count` 的尾线程，再用第 i 个设备元素更新完整表的 `First+i` 行，将完整记录写到结果第 i 行。保留对象身份和未更新的字段。颜色等载荷可通过 [StoreInstanceWord](../../Graphics/Features/GeometryRenderFeature/Public/GPUDriven/InstanceData.h) 写入，材质通过 `GetInstanceWord()` 读取。连续历史还需要与对象身份相符的前一帧矩阵和历史键。

默认写整张刚体对象表。第三个构造参数可指定紧凑区间，只能作为首个几何操作。每个设备元素对应一个物理对象行。适配器拒绝空切片、行数不符、跨图借用和缺少本图写入的视图。提交时不能修改已交付的源缓冲区。仅有写入声明无法证明算法正确填充了每一行。项目负责映射稳定身份、保持保守包围盒以及在需要时另行准备候选流。该操作不处理蒙皮、地形、独立阴影或可变数量的拓扑生成。

[完整调用示例](../../../Tests/Integration/ComputeGeometry/Device.h) 在图内把模拟结果交给几何操作，不回读模拟数据。测试另行回读主色、运动、深度和剔除计数。
