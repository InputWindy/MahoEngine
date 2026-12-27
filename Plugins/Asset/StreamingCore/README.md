# StreamingCore

从 [Maho2 StreamingCore](https://github.com/InputWindy/Maho2/tree/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/StreamingCore) 和 GPUDriven 的页反馈路径迁入。授权见 [LICENSE.Maho2.txt](../../../LICENSE.Maho2.txt)。本目录提供独立的 C++ 目标，不需要安装服务。宿主或上层后端持有状态，按实例串行修改。

## CPU 页管理

链接 `Maho::StreamingCore`，命名空间为 `Maho::Streaming`。不要求 RDG、RHI 或文件系统。

- [PageAllocator.h](Public/StreamingCore/PageAllocator.h) 提供堆分配器、紧凑 LRU 页池和驻留调节。项目选择策略及容量。
- [StreamingFeedback.h](Public/StreamingCore/StreamingFeedback.h) 处理请求位域、优先级、排序和去重。检查字段范围，避免把超过上限的资源号或页范围截断成另一个有效请求。
- [Residency.h](Public/StreamingCore/Residency.h) 的 `PlanPages` 接收父页索引、命中次数、当前驻留集、页数和安装预算。父页索引 `UINT32_MAX` 表示父链终点。启用字节预算时提供每个可选页的正成本，预先从可用空间扣除根页。计划包含完整父链。非法输入返回失败，原计划保留。独立规划不承担文件读取或资源释放。
- [InstanceTable.h](Public/StreamingCore/InstanceTable.h) 的 `FUnifiedInstanceTable` 用带代数的句柄管理实例，记录修改和移除。使用当前活跃集合驱动下游，不能假定所有容量行都已填充。

## 可选的 GPU 传输

链接 `Maho::StreamingGPU`。图内句柄只在所属图使用。跨图持久存储由宿主提供，按 RDG 协议导入，保活到最后一次在途使用结束。

- [RecordInstanceScatter](Public/StreamingCore/InstanceScatter.h) 将当前 CPU 行复制到图内。目标为三个互不相同、覆盖表容量的缓冲区。首次和扩容使用 `EUpload::Full`，之后可使用 `Dirty`，移除会清空对应行。只有成功发布后才能 `ClearDirty()`，在此之前避免继续修改同一张表。失败时保留脏行供重试。
- [FStreamingReadbackRing](Public/StreamingCore/Readback.h) 借用同一设备上互不相同的等容量读回缓冲。驱动线程通过 `Acquire` 取得目的缓冲与票据，无空槽时由调用方决定何时重试。执行前整图废弃可 `Cancel`。执行后用该图的 `FRDGExecution` 调用 `Commit`，通过 `Poll` 查询实际完成进度。仅 `Ready` 允许消费字节。设备故障或无法确认提交进度时隔离相应槽，不能强制复用。票据不能跨环或跨设备使用。

## 验证与接入

[CPU 契约与压力测试](../../../Tests/Integration/StreamingCoreTests.cpp) 覆盖页池、边界、父链预算与实例代数。[GPU 契约测试](../../../Tests/Integration/ShaderParametersTests.cpp) 验证散射更新。[GPU Driven](../../Graphics/Features/GPUDrivenRenderFeature/README.md) 使用独立的场景数据布局，虚拟几何的文件区间读取和页安装由其后端负责。参见[读回与取消测试](../../../Tests/Integration/GPUDrivenStreamingTests.h)和[驻留变化与复绘测试](../../../Tests/Integration/GPUDrivenVirtualGeometryTests.h)。
