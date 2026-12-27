# NanoMesh

从 InputWindy/Maho2 的 `73e19235e3582d60f33721dd2b0cdc250f52cec6` 移植。图划分、属性二次误差简化、分层、分页和页块编解码源自该版本。许可见仓库根目录的 `LICENSE.Maho2.txt`。

## 离线构建

- `Maho::NanoMeshTypes` 提供独立的资产数据、编解码器与 `INanoMeshBuilder` 接口。`Maho::NanoMesh` 提供默认构建器。工具通过构造参数或工厂注入其他实现，无需创建 ECS 世界、图形设备或装载渲染插件。
- 每次构建处理一个共享相同材质的三角形区段。位置、法线、UV、额外属性与索引在构建期间由调用方保活。切线流若提供给 GPU Driven，使用四分量，最后一项表示副切线方向。未提供切线时使用与法线正交的确定性基底。需要切线空间法线贴图时应提供与 UV 匹配的切线。
- 默认同步串行构建。要并行简化独立的簇组，由图的驱动线程先调用 `Advance`，再传入 `FNanoMeshBuildOptions::TaskSystem`。构建返回前会等待本次并行任务。不要从同图的工作任务内嵌套构建。已取消的构建返回失败并清空目标资产。

```cpp
auto Builder = Maho::CreateNanoMeshBuilder();
Maho::FNanoMeshAsset Asset;
std::vector<std::byte> Payload;
if (!Builder->BuildClusterHierarchy(Input, Options, Asset)
    || !Maho::FNanoMeshCodec::Encode(Asset, Payload))
    return false;
```

## 几何选级与误差

- 每个三角簇保留 `SelfError` 和 `ParentError`。同一组合并的全部子簇与替代簇共享交接误差。对象空间预算满足 `SelfError <= Budget < ParentError` 时选中该簇，根的上界视作无穷。零预算只保留原始三角。误差取折叠点到局部源平面的加权均方根距离，与子级最大误差合并后严格递增，用于选级，不能当作整个表面的最大偏移保证。
- 默认保留网格边界。只有独立的开放表面（例如单独的遮罩叶片）可启用 `bSimplifyOpenEdges`。该模式保留组间共享顶点，限制单次折叠的局部有向面积变化不超过 10%，外轮廓仍可能变化。具有重合但分别编号的接缝、与其他区段拼接的边界必须保持默认值。遮罩投影须提供实际 UV，并在目标纹素尺度下检查投影覆盖。
- `TargetReduction` 是组内尝试的减面比例。`MinLevelReduction` 是整级实际收益门限，例如 `0.1f` 表示下一层至少需减少 10% 的三角形。默认遇到完全无法减少的层就停止。Morton 排序在空间跳变处切分，簇同时受 `MaxClusterTriangles` 和 `MaxClusterVertices` 约束。
- [NanoMeshHierarchy.h](Public/NanoMesh/NanoMeshHierarchy.h) 的 `TraverseNanoMeshHierarchy` 使用同一投影尺度剪枝节点和筛选簇，再按视锥剔除。正交投影设置 `bOrthographic=true`、`LodScale=1 / 每纹素世界长度`，以纹素数作为 `LodErrorThreshold`。`NanoMeshInstanceScale` 给出有限仿射变换下的长度放大上界。透视模式使用同一资产的整体球和视图的垂直投影尺度。调用方保留输入资产到查询返回，结果追加到调用方提供的容器。
- 构建要求位置、三角形叉积的平方长度和空间距离可由单精度浮点数表示。位置平方长度以最大有限值的四分之一为上限，给相反坐标间的距离留出范围。遍历内存层次时，遇到向前驱节点回连、子区间越界或超出访问总量的记录会撤销本次部分结果，沿用线性切面并返回 `false`。
- [选级测试](../../../Tests/Integration/NanoMeshCutTests.h) 对照树遍历、线性筛选和直接切面，覆盖阈值边界、缩放、剪切、非有限输入、开边 UV 和投影面积保持。

## NMC3 数据布局

本项目使用带强制校验的 `NMC3` 标签。此前的 `NSM3` 数据需要重新构建。页目录中的 `FileOffset` 相对有效载荷开头。读取压缩块时使用 `DiskBytes`。`ByteSize` 仅描述展开后的索引字节数。头与元数据使用现有 `ComputeAssetHash64` 进行错误检测。每页目录保存对应压缩块校验值的低 32 位。

完整解码使用 `FNanoMeshCodec::Decode`。需要范围读取时，先读 `PrefixBytes` 字节并调用 `MetadataBytes`，检查返回值与预算，再读取余下元数据，调用 `DecodeMetadata`。此时顶点与索引为空。根据目录调取需要的压缩块后，调用 `DecodePage(Descriptor, Block, Page)`。页内索引只引用该页的局部顶点。

编码时为同一资产的所有页选择共同的位置精度。各页保留独立的整数原点，重复引用的顶点对齐到同一网格。旧版 NMC3 仍按各页原有精度解码。若旧数据已将共享顶点舍入到不同位置，需要从源网格重新编码才能消除这些接缝。

## GPU Driven 接入

内存资产使用 `BuildNanoMeshTree` 展开单个刚性区段。磁盘资产使用 `FVirtualStreaming::Open`。后者先加载元数据和固定根页，按已完成的 GPU 反馈调用 `Update`，对重复的文件范围共享页数据。驱动线程调用 `Poll` 接收只读场景。每批工作使用独立的 VFS 服务借用，旧场景在新批次失败、取消或过期时仍然可用。一个流同一时刻只有一个在途批次。源文件在流存续期间必须保持不变。重新导入后使用新版本号重新打开。

按页安装数与可驻留页数是调度预算，根页常驻。单批读取字节上限是硬限制。超限时拒绝发布，需由调用方调小安装数或增大读取预算。新旧快照可能同时在内存中存活。

流送时只解码和转换新安装的页。每个文件根据全部簇的元数据确定一个固定的 GPU 位置量化域。仍驻留的页共享不可变数据，优先保留原顶点和索引窗口，预算收缩或空闲区间不足时可移动窗口。驻留不变时共享已发布的场景和剔除记录。页预算按每个顶点 16 字节及每个索引 4 字节计算，另计可选切线、公共解码表和普通场景。

集成测试见 `Tests/Integration/GPUDrivenVirtualGeometryTests.h`。
