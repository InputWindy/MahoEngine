# Scene Asset 与 Prefab 的持久化格式

[SceneAsset.h](../Plugins/Asset/Public/Asset/SceneAsset.h) 定义一份可复用的场景。[SceneAssetCodec.h](../Plugins/Asset/Public/Asset/SceneAssetCodec.h) 读写这份定义。两者都不依赖 Gameplay，数据里不保存世界、实体句柄、代理或服务借用。

## 从定义到运行时

根资产解码后，调用方还需将结果的 `Guid` 与请求的 GUID 比较，防止扫描后同一路径被另一份有效文件替换。组合器会对嵌套引用执行相同检查。角色和运行态约定见[场景装配](SceneAssembly.md)。

| 操作 | 结果 |
|---|---|
| `SerializeSceneAsset(Scene, Bytes)` | 将单份定义写为 MCEL v1 二进制载荷。 |
| `DeserializeSceneAsset(Bytes, Scene)` | 校验并还原单份定义。节点、组件、字段、角色、绑定及覆盖的顺序保持不变。 |
| `CollectSceneAssetDependencies(Scene, Guids)` | 收集挂载的 Prefab 和字段值中的非空 `FAssetGuid`，包含局部覆盖。按 GUID 升序去重。 |
| `BuildSceneAssetFileImage(Scene, VirtualPath, Image)` | 生成可直接交给 VFS 写入的 `.masset` 文件，使用现有 `WorldCell` 类型和 `Maho.SceneAsset` 类型标记。 |
| `ReadSceneAsset(Object, Scene)` | 从已驻留的 `IAssetObject` 读取场景，核对类型、版本、身份、元数据、载荷及依赖表。 |

函数同步返回 `bool`，失败时保留调用前的输出。独立输入输出可并发使用。调用方负责在读取期间保持输入不变，独占输出。读取驻留对象时持有其所属服务的借用和有效资源引用，并避开修改驻留块的时间段。成功解码后，定义自行持有全部数据。

MCEL v1 可单独保存为二进制 `.mcell`。要发布给运行时，可直接调用 `BuildSceneAssetFileImage`，也可以用 [AssetCompiler](../Tools/AssetCompiler/Public/AssetCompiler/AssetCompiler.h) 离线编译。

运行时文件使用 `.masset` v1 的两个第 0 级块。第一块是标准 `Metadata`，记录 Raw 编码、载荷字节数和类型标记。第二块是 `DataBlob`，完整保存 MCEL 字节。两块均写入内容校验值。`BuildSceneAssetFileImage` 生成未压缩文件，离线编译默认对能缩小的块使用 LZ4。资产 GUID 来自定义，移动文件、重排数组或变更数值不会自动换号。

依赖表只包含该文件的直接引用。网格、材质等资源使用有类型的 GUID 字段，字符串不会被推断为资源。默认值和覆盖值都计入，具体实例最终选用哪个值由组合决定。Asset 默认只预取一层依赖。项目应确认所需定义全部就绪后再组合，根资源加载成功不能证明所有引用都已解析。

## 离线编译与发布

把导出的 `Room.mcell` 和引用的 `Rooms/Door.mcell` 放入同一输入目录。输出和派生数据缓存使用各自的目录。

```sh
MahoAssetCompiler --input Art --output Cooked --ddc Cache --pak Rooms.mpak
```

1. 工具复用运行时编解码器校验 MCEL v1，提取 GUID 和直接依赖。初次生成的 `.meta` 记录源身份。已有侧车必须给出相同 GUID，类型不可冲突。可用 `--no-meta` 禁止创建侧车，已有侧车仍会校验。旧的对象或数组 JSON、MARC 单元沿用各自的编码，不能冒用 `Maho.SceneAsset` 类型。
2. 命中缓存仍会校验输入并提取依赖。缓存键包含源内容、类型、版本、身份、虚拟路径和压缩选项。缓存项另带与键绑定的校验值，损坏时重建。使用 `--no-compress` 与直接生成的文件逐字节对照。
3. 目录编译会拒绝重复 GUID 和产物路径。`--pak` 只打入本次产物，单文件模式不自动补全引用。独立的 `PackageDirectoryToPak` 仍打包整个指定目录。挂载包后，使用 `ScanContentRoot`、`LoadSync`、`ReadSceneAsset` 取得定义，备齐嵌套定义后再调用 `ComposeScene`。离线编译不代替跨资产组合校验。
4. 散件发布请使用干净的专用输出目录。未指定 `--pak` 时，目录编译会检查旧散件是否与本次场景 GUID 冲突。单文件调用只检查本次输入。工具不删除旧文件，失败时可能已写入部分产物，只发布成功批次的清单或包。

[专项测试](../Tests/Integration/SceneCompilerTests.cpp) 覆盖两扇门组合、实例覆盖、改名、缓存损坏、侧车冲突、截断、重复身份和运行时加载。计时与验证范围见[场景编译验收](Freeze/SceneCompiler.md)。

## MCEL v1 字节布局

全程小端，无结构体填充。GUID 依次写入 `High`、`Low` 两个 u64。数组以 u32 元素数开头，字符串以 u32 字节数开头，不追加结束符。布尔值只接受 u8 的 0 或 1。浮点数保留二进制位模式，拒绝无穷大和 NaN。

| 记录 | 按写入顺序排列的字段 |
|---|---|
| 文件 | 四字节 `MCEL`、u32 版本 1、资产 GUID、节点数组、绑定数组、覆盖数组、u64 校验值 |
| 节点 | u64 本地键、u64 变换父键、Prefab GUID、3 个 f64 位置、4 个 f32 旋转 XYZW、3 个 f32 缩放、3 个 f32 半尺寸、i32 楼层、组件数组、角色数组 |
| 组件 | 类型名、u32 组件版本、字段数组 |
| 字段 | 字段名、u8 值标签、对应值。标签 1 至 5 依次表示布尔、i64、f64、字符串、资产 GUID |
| 角色 | 角色名、目标组件类型名、是否必需 |
| 绑定 | 源路径、角色名、目标路径 |
| 覆盖 | 目标路径、组件类型名、字段 |
| 路径 | u64 键数组，经过各级挂载点后以本地节点键结束 |

校验值由 `ComputeAssetHash64` 计算，覆盖从魔数开始到校验值前的全部字节。未知版本、未知标签、非法长度、截断、多余字节和校验失败都会拒绝整份载荷。文件版本和组件版本互相独立。

## 校验和预算

- 资产 GUID、本地键、路径中的每一段和组件版本必须非零。父键为零表示根节点，空 Prefab GUID 表示没有挂载。名称必须非空，角色的目标组件类型允许留空。
- 单个 MCEL 载荷最多 128 MiB。节点、组件、组件内字段、角色、绑定和覆盖合计最多 1,000,000 条。读取数组前同时检查剩余记录预算和按最短记录长度计算的容量。名称最多 1,024 字节，字符串值最多 1 MiB，路径允许 1 至 256 个键。打包时还受 `KAssetMaxDependencies` 的 16,384 个唯一依赖上限约束。
- 上述限制只约束单份文件。组合阶段另行检查展开预算、层级深度、单位四元数、半尺寸、重复身份、循环引用、角色和覆盖冲突。解码成功的内容仍可能无法组合。

[格式测试](../Tests/Integration/SceneAssetCodecTests.cpp) 包含固定字节样本、带嵌套引用和材质覆盖的往返、逐字节破坏及截断、重新计算校验值后的非法记录、依赖数量边界、失败重试和 65,536 节点的编解码计时。计时只覆盖内存转换，不包含磁盘读取、场景组合或实例化。
