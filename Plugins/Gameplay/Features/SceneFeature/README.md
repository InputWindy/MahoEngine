# SceneFeature 的分区流送

场景定义、预制体、角色绑定和实例生命周期见[场景装配与木门验收](../../../../Docs/SceneAssembly.md)。分区可以把已经组合的只读 `FScenePlan` 放进 `FCellLoadedPayload::UserData`，由驱动线程在预载分组中装配。

启用 `FSceneFeatureDesc::bWorldPartition` 后，Scene 在每次 `OnBeginFrame` 等待可能占用 ECS 列的任务结束，再驱动当前世界的分区会话。加载器只构造载荷，注册实体、切换分区和回收实体都在 Gameplay 驱动线程执行。项目在装配时选择预算。

```cpp
FSceneFeatureDesc Scene{};
Scene.bWorldPartition = true;
Scene.MaxLoadsPerFrame = 8;
Scene.CompletionBudget = {
    .MaxCompletions = 4,
    .MaxMaterializationCost = 1200,
    .MaxOutstandingLoads = 16,
};
```

## 预算与顺序

| 选项 | 默认 | 约束 |
|---|---:|---|
| `MaxLoadsPerFrame`、`MaxActivationsPerFrame`、`MaxUnloadsPerFrame` | 各 8 | 分区会话每次更新分别限制发起、激活和卸载数量 |
| `CompletionBudget.MaxCompletions` | 8 | 每轮处理的完成项总数，含过期和失败项。规划前后两次领取共享额度 |
| `CompletionBudget.MaxMaterializationCost` | 0 | 每轮进入物化回调的载荷成本之和。加载器填写 `FCellLoadedPayload::MaterializationCost`，默认和最小值均为 1 |
| `CompletionBudget.MaxOutstandingLoads` | 32 | 所有已受理但尚未处理的请求，涵盖排队、正在加载、邮箱和已领取的剩余载荷 |

每项置零可单独取消限制。预算以每次推进为单位，与宿主的帧号无关。成本单位由项目选取，例如待创建实体数。一次物化不可拆分，单项超过整轮成本上限时，桥接允许它在本轮独自物化并报告 `Oversized`。若项目需要严格的单次耗时或字节上限，应在生成数据时拆分过大的载荷。成本与条数不能替代时间测量。

容量已满时，分区会话把尚未发起的请求计入 `PendingCount`，保持未加载状态，不分配代次，不计加载失败，激活和卸载仍可推进。独立替代后端也要在发起请求前检查 `ICellActivationSink::CanRequestLoad()`。分区的优先级和距离决定发起顺序。已完成的载荷按领取批次交付，批内按键和代次排序，先用完旧批再领取新批。剩余成本不足时保留首个待物化项，下一轮优先处理，不允许后到的小项持续插队。异步完成时机可改变批次边界。

进入物化前再次验证分区会话、格子状态和请求代次。加载失败时把对应代次退回未加载状态。过期项释放载荷，无权更改后续请求。物化回调抛出异常时回收本格的实体组并向上报告失败，已发布格子保持原状。回调不能重入推进、清空或关闭所属会话。解绑世界时先关闭入口，等待加载线程退出，释放余下的载荷和捕获，清理归属本世界的实体组。需跨格保留的实体应事先调用 `PromoteToGlobalGroup`。

`SetCellMaterializer` 的回调返回 `bool`。装配成功后返回 `true`。遇到可恢复的内容错误，项目应记录原因并返回 `false`。桥接会执行卸载钩子、清组、通知本代加载失败，再继续处理其他完成项。卸载钩子需要区分已发布实例和被拒绝的预备实例，后者不得覆盖旧存档。异常仍会向上传播。示例见[分区装配测试](../../../../Tests/Integration/SceneAssemblyStreaming.cpp)。

## 切换桥接与重连

独立使用时，在驱动线程的两次更新之间调用 `SetActivationSink`。重复设置相同指针保持当前状态。更换或摘除接收端时，分区会话按键顺序将已激活格子先失活再卸载，撤销全部加载代次，保留格子描述、数据层和流送源。无接收端时已加载的格子也会在首次挂接时退回未加载，下一次更新按实际需求重新加载。卸载前后的项目回调抛出异常时会报告错误并继续清理其它格子。收回实体不保证项目数据已经保存成功。

替代后端须在最后一次卸载后调用旧接收端的 `OnActivationSinkDetached()`，包括重置和销毁会话的路径。`ClearCells()` 仅清空格子，保留接收端。接收端应存活到脱离通知返回。回调内禁止切换接收端或重入会话生命周期。加载请求可在其回调中同步确认对应代次。

旧桥接脱离后立即停止接收请求，解除对会话和 Registry 的引用。已发起的加载仍须由持有者调用 `Shutdown()` 等待并释放载荷，之后才可重新 `Initialize()`。延迟关闭旧桥接不会移除新桥接。项目回调捕获的对象须保持到旧桥接关闭完成。若载荷或回调依赖其它模块，须在释放服务借用前完成清理。

## 观察与验收

`Scene->GetStreamingBridge()->GetCompletionStats()` 提供最近一轮的 `Retired`、`Materialized`、`Failed`、`Stale`、`CostUsed`、`Oversized` 和 `MaxWaitTicks`。等待轮数从请求发起算到本轮处理，取本轮已处理项的最大值。当前积压看 `Outstanding`，本轮峰值看 `PeakOutstanding`。单独的 `GetPendingAsyncLoadCount()` 只反映后台工作，其归零不能证明完成项已交付。统计在驱动线程读取。

工具可用 `PumpAsyncCellLoads()` 单独推进一轮完成项，或调用阻塞式 `FlushAsyncCellLoads()` 等待当前加载并绕过本轮额度处理全部结果。正常 Gameplay 更新已由 Scene 驱动，项目不应额外调用这些入口。

[Gameplay.WorldE2E](../../../../Tests/Integration/GameplayWorldTests.cpp) 验证持续积压、同批超限、旧代次迟到、异步失败、带未交付载荷退出、独立桥接重连、接收端替换、卸载异常和会话先销毁。同步批次基准报告每轮完整世界更新的中位数、P99 和最大耗时，包含分区规划与激活，不能当作真实资产的加载耗时。
