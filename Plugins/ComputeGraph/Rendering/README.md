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

## 活粒数由设备决定

需要让刚体粒子出生和退场时，使用 [DeviceParticles.h](Public/ComputeRendering/DeviceParticles.h)。一个逻辑槽对应一个对象和一个候选。物理粒子存储可以重排，项目的解码函数负责从逻辑槽找到当前行和前一行。活粒数量可为零。

1. 对不可变的 `FScene` 调用 `FParticleSlots::Open(Scene, Ranges)`，检查 `Count()` 大于零。空范围表示整表。非空范围要同时给出对象和候选的起点及相同长度。仅允许连续的一对一刚体区间，检查时会遍历候选，宜在场景发布时完成。紧凑写入须为第一个几何操作。
2. 项目提供静态函数 `bool Accept(const FLayout&, uint32_t Count, uint64_t Step)`，核对设备列布局、支持的步号和槽容量。静态字段 `Source` 提供下列 GLSL 函数体。

```glsl
bool DecodeParticle(uint slot, bool previous, out uvec4 identity, out mat4 world, out uint word)
```

解码器从 `Previous` 或 `Columns` 读取步号相差一的两份状态。`Params.Capacity` 是物理列容量，`Params.Count` 是绘制槽数。`Params.StepLo` 和 `Params.StepHi` 为当前步号的低、高 32 位。返回 false 表示空槽。存活时输出含代次的身份、最终世界矩阵和一个材质载荷字。身份须无冲突，槽号、当前物理行、截短散列都不足以证明前后帧连续性。

3. 编译 `TParticleDrawShader<TProject>`。在 `FBufferState::RecordRDG` 录制完成设备生产者后、回调返回前，用 `ComputeParticlesRDG::FTransition::Capture` 保存列对。录制成功再由 `TDeviceParticles<TProject>` 绑定槽表、列对、管线和上一次绘制该状态的已接纳图编号。跨步、重置或匹配不确定时传 0。主视仍须正确设置 `GeometryHistoryKey` 与相机历史。
4. 本图按容量执行一次投影，重写对象矩阵和载荷，保留候选范围与绘制信息。死槽的候选可见性归零，载荷清空，历史失效。只有同槽的完整身份连续且图编号匹配时才沿用旧矩阵。失去对应关系时保守拒绝历史。逐实例覆盖率与半透明沿用原有运动限制。

每个槽写入 144 字节对象和 64 字节候选，空槽同样写入。紧凑区间还要合入驻留表。GPU 剔除产生实际绘制数。主视、捕获、同图的 `Shadow=true` 深度投影共用结果。独立 CSM/VSM 的主机投影包不能读取这个流。项目要保证最终几何始终位于已发布的保守边界内。适合固定拓扑及有界移动，不提供跨逻辑槽追踪身份或动态扩容。

[解码和接入](../../../Tests/Integration/ComputeGeometry/ParticleScene.h) 与 [图形验收](../../../Tests/Integration/ComputeGeometry/ParticleDraw.cpp) 展示物理行轮转、同槽替换、清空、恢复及晚取消重试。

## 随设备模拟更新透明顺序

默认排序 Alpha 使用发布时的包围盒中心。如果透明刚体在模拟中交换远近，固定中心会给出过期的混合顺序。可用 [FDeviceDepthOrder](Public/ComputeRendering/DepthOrder.h) 读取几何操作写出的本帧刚体矩阵。项目将几何原点放在期望的排序点，并确保经过视图层和用途筛选的透明候选共用一个刚体批次及一个材质程序。

在 Feature 中持有一个 `FDeviceDepthOrder Order`，附加时检查 `Order.Initialize(*Context.ShaderCompiler, Error)`。在每个需要动态排序的彩色视图设置 `View.TranslucentOrder = &Order`。同一实例可以服务多个视图，各视图按独立矩阵计算反向深度 z/w，从远到近，同深度按候选编号递增。只重排索引，模拟行、几何行与历史身份保持不变。无须将粒子数或位置回读到主机。不要为纯深度或加权 OIT 视图指定该提供方。

每视图有 N 个参与候选时，CPU 收集并上传 4N 字节的索引，GPU 输出 4N 字节的排序结果。每 64 项在共享内存内排序，随后每轮通过二分查找归并相邻有序段，最坏工作量为 O(N log² N)。N ≤ 64 无额外键缓冲，65 到 128 项占 8N 字节，更大规模交替使用两份共 16N 字节的临时键缓冲。活粒数为零时仍按候选容量工作。该策略不处理相交表面、同一段内的自遮挡或顶点位移改变的真实逐像素次序。参见[双视图交叉测试](../../../Tests/Integration/ComputeGeometry/Crossing.h)。
