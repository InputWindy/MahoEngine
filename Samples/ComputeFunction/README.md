# 一份函数用于主机模拟、离线检查点与恢复

这个无窗口示例处理 4096 个相互独立的储能单元。每步的电量为 `clamp(0.875 × 上一步电量 + 输入 / 256, 0, 1)`。初值为 `(1 + 全局行号 % 251) / 256`。固定区间内每个单元的当前电量构成完整状态，未来只需绑定新的输入。[同一份纯表达式](Private/Charge.cpp) 用于三个阶段。

1. `Initial` 生成第 0 步的完整状态。唯一演化端口 `Next` 读取上一版本和当前输入，调用 [EvaluateRows](../../Plugins/ComputeGraph/Rows/README.md) 逐步物化电量列。
2. 实时前缀、离线前缀和后续输入都使用 [ReplayTo](../../Plugins/ComputeGraph/Public/ComputeGraph/Replay.h)。[CookEvolution](../../Tools/ComputeBake/PublicGraph/ComputeBake/Graph.h) 从已验证的初态或任一有效检查点请求同一个端口。每一步由 `Produced` 从实际输入和上一版本推导内容身份。热命中省略重演，显式传入的检查点仍须完整验证。
3. 运行时通过 VFS 和 [TSnapshot](../../Plugins/ComputeGraph/Asset/Public/ComputeAsset/Snapshot.h) 取得所需检查点。以它初始化 `TTimeline`，每个后续输入驱动一次 `Evolution`，逐步确认。外部调用只有在整段成功后才收到新状态。加载失败时拒绝继续，无隐式重放。

## 运行

桌面构建中的 `ComputeFunctionQuery` 无需资产编译器或图形设备。`ComputeFunctionBake` 要求打开 `MAHO_BUILD_ASSET_COMPILER`。以下命令在可执行文件目录运行。

```powershell
./ComputeFunctionBake.exe ./Derived 239 37 5 7
./ComputeFunctionBake.exe ./Prefix 239 37 3 7
./ComputeFunctionBake.exe ./Resumed 239 37 5 7 --resume 3 ./Prefix/Source/Charge.mdata
./ComputeFunctionQuery.exe ./Derived/Content/Charge.masset 239 37 5 7 12 -8 3
./ComputeFunctionQuery.exe live 239 37 5 7 12 -8 3
```

路径之后的四个参数依次为首行、行数、检查点步号、前缀每步输入。这里覆盖全局行 239 至 275，在第 5 步结束时保存。首行从 0 开始，区间非空且不越界。检查点步号为 0 至 256。`--resume` 后面依次是起始步号和与该前缀匹配的源文件。从第 3 步续算到第 5 步只执行两次。输入为 -256 至 256 的整数。查询命令末尾可追加多个后续输入，依次推进。两条查询分别加载成品和从初态重放，输出第 5 步与第 8 步的每格单精度位模式。

## 身份和恢复

[领域编码](Private/Checkpoint.cpp) 明确保存格式与初始化规则修订、所选表达式修订、首行、行数、精确步号、前缀输入、按行排列的单精度电量及校验和。所有多字节字段使用小端序。内容身份来自上述固定条件，独立于路径和运行时票据。变化的未来输入仅影响后续状态，分叉后的身份包括上一版本、程序修订、步号和当步输入。此格式只编码指定固定前缀的检查点。

本例允许恢复，因为状态恰好只有电量。读取只含派生量的普通采样、不同类型或缺少历史的结果都不能恢复这个模拟。新领域需要自行列出完整历史、随机流、事件前缀和采样条件。校验和用于识别损坏，输入文件来自可信本地生成流程。

## 验证

[Compute.Function](../../Tests/Integration/ComputeFunction/Cases.cpp) 用独立标量公式逐格核对前缀和动态续算，绝对误差不超过 `1e-6`。同时检查不同未来输入的版本区分、非法输入后的重试、程序修订失效、截断以及校验和正确但数值越界的数据。

[Compute.FunctionCook](../../Tests/Integration/ComputeFunction/CookCases.cpp) 验证单步推进、有限重演、无时间输入、旧缓存失效及生产输入与请求不一致时拒绝发布。

[Compute.FunctionProcess](../../Tests/Integration/ComputeFunction/RoundTrip.cmake) 在独立进程中烘焙和查询。它只复制 `.masset` 到回放目录，比较 37 格的逐位结果。末步输入从 3 改为 9 后，检查点应不变，续算结果应改变。从第 0、1、3、4、5 步分别续算，核对执行次数、源数据和最终包的逐字节一致性。测试还覆盖热缓存、过期请求、损坏资产拒绝、缓存修复与前缀变化后的重建。逐位对照使用同一主机和同一构建，不对不同平台或设备作位级承诺。
