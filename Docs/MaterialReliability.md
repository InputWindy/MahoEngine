# Material 热更新、缓冲版本与停止验收

2026-12-26，针对 `4cf6453` 审查中的反例。接口见 [IMaterialService](../Plugins/Graphics/Material/Public/Material/IMaterial.h)，可重复的断言见 [MaterialTests.cpp](../Tests/Integration/MaterialTests.cpp)。

## 管线何时切换

- 每个主材质绑定默认开关作业，实例绑定自己的非默认开关作业。更新主材质、复用实例槽、重新登记模板都会重新核对绑定。作业按内容共享，未完成的异步结果带有作业编号和服务代次，不能写入替代作业。
- `IsPermutationReady` 仅表示当前着色器就绪。用 `IsGraphicsPipelineReady` 或 `IsComputePipelineReady` 检查精确管线。每个实例按顶点工厂、Pass、目标和图形或计算类型保留上次取得的正式管线。兼容的源码热更新会继续返回旧管线，直到相同目标的正式替代管线可用并被请求。改变参数布局、开关值或移除相关模板会解除旧绑定。首次图形请求可能同步编译回退着色器。计算没有可用旧管线时返回空句柄。
- 主材质、实例、预热及旧管线各自保留作业。最后一份引用释放时移除作业，按 RHI 帧代次延迟销毁 GPU 对象。移除后的编译结果不能恢复旧条目。预热的变体随所属主材质的更新、注销或模板移除失效。不要在仍有 CPU 录制使用旧资源时重置服务或设备。
- 模板拥有者要保证名称、行为及 `GetCodeHash()` 在登记期内稳定。改动发射逻辑须更换代码哈希。材质名称、GUID 和普通参数默认值不参与着色器 IR 身份，模板不能以这些未入键的数据生成不同源码。Pass 可定制图形状态，服务在定制之后绑定该作业的着色器。渲染目标键采用定制后的状态。旧式单颜色目标也会保存首个附件的混合模式。
- DDC 键纳入编译器的 `GetCacheIdentity()`、材质编译版本、设备能力、模板名称与代码哈希、阶段、绑定和开关。材质编译版本升至 4，磁盘头升至 3，旧缓存须重建。磁盘头核对键、版本、长度及校验值。回退着色器按实际发射源码与环境缓存。没有可识别的编译器时不复用旧字节码。

## 录制与更新参数

同一帧需要延迟上传时，先取 `GetParameterSnapshot(Slot)`，将其中的 `Buffer` 和 `Constants` 一起用于该次录制。在槽就绪回调中传入同一份 `Revision`。只有 `Ready` 可以继续提交。扩容或重新初始化后会返回 `StaleSnapshot`，此时放弃旧录制，重新取快照并录制。旧物理缓冲保留原有内容。版本只保护物理布局，调用者仍须安排参数编辑和帧录制的顺序。

```cpp
const auto Slot = Graph.GetSlot();
const auto Params = Material->GetParameterSnapshot(Slot);
if (!Params.Buffer.IsValid()) return false;
// Material 的借用必须覆盖整个回调以及后续录制。
if (!Graph.OnSlotReady([Service = &*Material, Slot, Revision = Params.Revision]
{
    return Service->TryFlushDirtyParameters(Slot, Revision) == EMaterialFlushResult::Ready;
})) return false;
```

旧式独立 getter 和不传版本的上传仅适用于调用方能排除并发扩容、重启的场合。无设备时快照为空。服务重启后请重新取得材质和实例句柄。实例更新时空 `ParentInstance` 表示解除继承，销毁父实例会立即解除直接子实例的继承并重算子树。继承最多八层。有效参数名跨空间唯一，发射到同一宏前缀的名称也必须在规范化后唯一。

## 线程、失败和退出

- 宿主串行驱动服务的初始化、推进、录制边界和关闭。每次使用都须保留服务借用。模板回调在材质锁内同步执行，不能重入服务。注销遇到在途调用可返回 `false`，此时继续保活对象，待调用退出后再注销。注销成功后不会再有内部回调。通过 `Find*` 得到的外部裸指针由使用双方自行同步。
- GLSL 编译和异步 PSO 创建分别使用 Runtime/Async 托管的服务线程。两个推进预算互不占用。显式要求异步时，线程启动失败会使初始化失败并清理已取得的资源。无 Runtime/Async 的独立宿主须将 `bEnableAsyncCompile` 和 `bEnableAsyncPsoCreate` 都设为 `false`。运行中启用异步 PSO 后检查 `IsAsyncPsoCreationEnabled()`。投递被拒或工作抛异常会使作业或预热记录结束，失败后可显式更新材质重试。
- `RequestStop` 关闭入口。`PollStop` 只尝试取锁并检查两条服务线程是否空闲。模块管理器等外部借用归还后才进入同步清理，停止线程并排空 GPU。设备排空失败时由设备终止流程负责剩余资源，旧退役列表不会用于新设备。应用应先结束使用材质资源的 CPU 录制，在关闭 RHI 设备前调用材质服务的 `Shutdown()`。

## Windows x64 验收

在仓库根目录执行以下命令。测试覆盖模板替换及并发注销、移除一万个未编译主材质、失败重试、共享作业、开关与槽复用、GPU 像素和计算缓冲读回、继承与扩容，以及首次写入失败后的重试。

```powershell
foreach ($preset in 'windows-development', 'windows-shipping') {
    cmake --build --preset $preset --target MahoMaterialTests MahoMaterialUploadRetryTests
    ctest --preset $preset --output-on-failure -R '^Integration\.(Material|RHIFailure\.UploadBuffer)$'
}
```

本机 Windows x64 的 Development 与 Shipping 两套构建都分别复制到临时目录。材质集成测试和首次上传失败测试（设置 `MAHO_TEST_RHI_FAILURE=UploadBuffer`）各运行三次，合计 12 次全部通过，未记录 Vulkan 验证错误。

下表为本机审查工作负载的单次复测，使用内存 VFS 和 Vulkan。参数耗时取同一进程三轮的中位数。排队耗时从取得回退后计至精确 PSO 可用，未等其他编译全部结束。首次回退时进程已经编译过其他着色器。结果仅反映这次运行，无法用来预测稳定帧时间。

| 场景 | Development | Shipping |
|---|---:|---:|
| 1,000 个无继承实例逐个改标量 | 0.755 ms | 0.658 ms |
| 8,000 个 | 5.596 ms | 6.095 ms |
| 16,000 个 | 11.754 ms | 11.382 ms |
| 首个未缓存回退管线请求 | 3.477 ms | 3.101 ms |
| 前方 24 个双阶段冷编译作业，等待精确 PSO | 1.237 ms | 1.202 ms |

外部审查程序复用原有测试夹具，调整了重名参数现在应被拒绝的断言，增加旧版上传必须返回 `StaleSnapshot` 的校验。两套配置的验证错误数均为零。

另用 Development 临时程序连续编辑八层继承树的根节点 512 次，再让同一父实例带 16,000 个直接子实例。根节点改标量三轮耗时中位数为 15.388 ms。全部销毁后，主材质、实例和作业数均为零。另一次测试将内存 VFS 中两个有效的阶段缓存文件交换位置，第一次重启得到零次命中、一次编译，第二次重启得到两次命中、零次编译。

独立 Development 宿主另做了两轮故障注入。暂停工厂查询至多 300 ms 时，卸载请求分别在 0.009 和 0.010 ms 返回，查询未超时。只安装 Log 与 Material 时，要求异步的两种初始化均返回失败，显式禁用后可以启动。替代编译器在同步、异步路径抛异常均能结束作业并允许显式重试。阻塞异步编译器时，卸载请求分别在 0.009 和 0.005 ms 返回。旧借用不能登记新工厂，放行任务、归还借用并完成卸载后，注册表为空。

以上为 Windows 单机结果。未在其他 GPU 上验证，也未实际触发设备丢失或内存耗尽。
