# 计算结果离线烘焙

桌面构建打开 `MAHO_BUILD_ASSET_COMPILER=ON`。只需要任意领域的原始二进制数据烘焙时，链接 `Maho::ComputeBakeData` 并包含 [ComputeBake/Data.h](PublicData/ComputeBake/Data.h)。此目标不依赖求解器、计算图和图形设备。运行时加载资产无需链接离线工具。

## 接入一种输出

1. 调用方固定本次需求，向 `FDataCodec` 提供类型名、长度上限和两个回调。类型名允许 ASCII 字母、数字、点、下划线和连字符，最多 512 字节。负载非空，长度须满足领域上限及 `FDataAssetMeta::PayloadBytes` 的 32 位范围。
2. `Accept` 按领域格式解码，检查版本、校验和与语义范围。版本应覆盖所有影响结果的输入。相同的 GUID 只标识同一资产位置，无法判断当前内容是否适用。
3. 调用 `CookData`。源文件及类型标记通过检查时跳过 `Encode`，否则调用它执行求值并编码，接着用同一 `Accept` 验证新数据。两个回调只在调用期间运行，不保留指向临时字节的引用。工具无法代替领域判断异步工作是否已经完成。
4. 工具写入暂存文件，经 `CompileSingleFile` 生成平台中立、未压缩的原始 `DataBlob`。逐项比对资产标识、布局、元数据及全部负载。命中错误封装时，工具绕过磁盘缓存重试一次。目标文件内容一致时保留原文件和时间戳。即使源文件命中缓存，也会核对并修复损坏的运行时文件。

[导航边代价表示例](../../Tests/Integration/ComputeField/ComputeDataBakeCases.cpp) 演示独立编解码、版本失效、损坏缓存回退及 VFS 加载。CTest 名为 `Integration.ComputeDataBakeCases`。

### 直接烘焙计算图输出

对已有可在主机求值的图，链接 [Maho::ComputeBakeGraph](PublicGraph/ComputeBake/Graph.h)。`CookOutput` 接收类型化输出端口、持久内容版本、精确采样步、视图键和预算。领域提供编解码回调，以及仅在未命中时调用的输入绑定函数。首次求值使用独立实例，拒绝时刻不符、录制依赖或无效输出。命中有效源时跳过输入绑定、图执行与编码，仍验证目标资产。领域必须核对解码后的真实版本，不能用运行时递增序号代替内容身份。

[粒子世界行](../../Tests/Integration/ComputeSparkBake/Cases.cpp) 同时使用这个接口和运行时 [Maho::ComputeAsset](../../Plugins/ComputeGraph/Asset/README.md)。生成器依赖事件和种子，视图与条带宽度留到运行时求值。GPU 独有的计算由宿主在设备完成后交给 `CookData` 或领域入口。等待尚未提交的工作会导致死锁，因此工具不会自行驱动设备。

### 采样和续算

高度样本只保存输出。另一个类型 `ComputeField.Checkpoint` 保存高度与速度，供本求解器无损恢复。使用 [IdentifyCheckpoint、DecodeCheckpoint、Resume](../../Plugins/ComputeGraph/Field/PublicBake/ComputeField/Height.h) 校验原始初态和截至检查点的有序冲击。未来冲击可以修改，修改已确认前缀则必须重做检查点。显式恢复失败不会自动从头重算。下例使用 [Ripple.wave](../../Samples/ComputePlayback/Ripple.wave)，将其放到命令行当前目录。

```powershell
./MahoComputeBake.exe ./Ripple.wave ./SavedState --checkpoint 4
./MahoComputeBake.exe ./Ripple.wave ./Result --resume 4 ./SavedState/Source/Ripple_state.mdata
```

工具使用中间源文件续算，游戏运行时通过 Asset 加载对应的 `Content/Ripple_state.masset`。第 4 步到第 8 步应只推进 4 步。热缓存可免去全部求值，仍会验证显式输入的检查点。其他模拟的历史、随机流或约束数据由其领域 Codec 定义。

## 发布与恢复

- 每个输出根目录由调用方指定。工具在其中管理 `Source`、`Content` 和每个目标的暂存目录。使用单个 ASCII 文件名，保持大小写一致。各桌面平台统一拒绝设备名，如 `CON`、`NUL`、`COM1`。输出子目录和目标文件不得经符号链接重定向。
- 烘焙开始时独占创建 `.bake-<小写文件名>`。同一路径的并发请求或回调重入会立即失败。不同目标可分别烘焙。两个回调都应只读外部输入，烘焙期间请勿从别处修改输出路径。共享 DDC 使用可信目录，放在 `Source`、`Content` 和暂存目录之外。工具限制源数据长度，但 AssetCompiler 读取磁盘 DDC 后才交给工具校验，领域长度上限不约束它读取缓存时分配的内存。
- 工具先备份需要替换的旧源文件与元数据，最后通过文件系统的重命名操作替换 `.masset`。普通发布失败会逆序恢复已改动的源文件，调用方原有的 `FDataProduct` 保持不变。运行时只读取已发布的 `Content`。各文件独立替换，多个文件没有共同的原子提交点，也没有断电持久性保证。
- 如果进程中断或回滚本身失败，下一次调用会拒绝覆盖遗留的暂存目录。先确认没有同名写入任务，将该目录改名隔离，保留其中的 `.previous` 文件。使用原输入重新烘焙，核对版本并重载确认后再清理隔离目录。只有源文件受损且无法重建时，才从隔离目录恢复与上次成功版本匹配的备份。

## 水面高度

链接 `Maho::ComputeBakeOffline` 可使用 [Cook 和 CookHeight](Public/ComputeBake/Bake.h)。`Cook` 在源文件失效时运行 [水波求解与采样图](../../Plugins/ComputeGraph/Field/Private/Sampling.cpp)。`CookHeight` 接收已完成的只读高度快照和当前需求，检查两者身份一致后直接编码。使用设备结果时，调用方应等到读回完成，再附上该次计算的原始身份。该路径无需再运行 CPU 求解器。

命令行工具 `MahoComputeBake` 读取文本输入，使用同一 `Cook` 入口。

把以下内容保存为 `Wave.wave`。文件名使用 1 到 128 位 ASCII 字母、数字、下划线或连字符。

```text
# 网格宽、高、采样步
field 13 7 8
# 坐标 x、y，初始高度、初始速度
cell 5 0 0 0.125
# 步号、坐标 x、y、速度增量
impulse 1 0 0 0.25
impulse 1 0 0 0.125
impulse 3 6 4 -0.5
impulse 3 12 6 0.75
```

每格 1 米，每秒推进 60 步。原点为 `(0, 0)`，行优先，初态为第 0 步，未指定的格子高度和速度均为 0。速度单位为米每步。边界复制最近的格子。第 n 步使用前一步的四邻域，先按 `(v + 0.125 × Δh) × 0.96875` 更新速度，再按输入顺序叠加第 n 步的冲击，最后把速度加到高度。每次采样最多 16,777,216 格，工具接收的目标步最大为 1,000,000。求解时间随步数及格子数增长。

```text
MahoComputeBake Wave.wave Derived Cache
```

最后一个参数为可选的磁盘 DDC 目录。工具生成 `Derived/Source/Wave.mdata`、`.mdata.meta` 和 `Derived/Content/Wave.masset`。同一输出由单个写入者维护。工具验证暂存的资产后再替换运行时文件。命令成功返回 0，输入错误返回 2，烘焙失败返回 1。

| 观察项 | 预期 |
|---|---|
| 空目录第一次执行 | `executed=2`，求解和高度提取各运行一次。 |
| 原样重跑且 DDC 可用 | `height_hit=1`、`package_hit=1`、`executed=0`。 |
| 只改采样步之后的冲击 | 现有高度仍可复用。 |
| 改变采样范围内的冲击、初态或采样步 | 高度失效，重新求解。虚拟路径和资产 GUID 保持不变。 |
| 命中损坏的封装缓存 | `package_rejected=1`，本次跳过磁盘 DDC，从已验证的高度重新封装。工具不会清除共享 DDC。 |

## 运行时

链接 `Maho::ComputeFieldBake`，挂载 `Derived/Content` 至 `/Content`。调用方通过资产服务加载后，用 [Identify、Decode 和 Sample](../../Plugins/ComputeGraph/Field/PublicBake/ComputeField/Height.h) 检查所请求版本并绑定高度。命中时，换视图不会触发求解。请求速度时仍实时执行求解节点。第 1 版格式保存单精度高度，逐点绝对误差上限为 0.00001 米。只有高度的资源无法恢复求解状态，`EDemand::ContinueSimulation` 会被拒绝。解码失败保留旧快照，调用方可明确请求重新求解。

实测入口为 [FieldBakeCases](../../Tests/Integration/ComputeField/FieldBakeCases.cpp)，CTest 名为 `Integration.FieldBakeCases`。[设备结果烘焙](../../Tests/Integration/ComputeRDG/DeviceBake.cpp)覆盖 GPU 读回，再经 VFS 加载。`Compute.BakeProcess` 使用[两个独立进程](../../Samples/ComputePlayback/README.md)验证冷烘焙、缓存命中、回放和版本拒绝。
