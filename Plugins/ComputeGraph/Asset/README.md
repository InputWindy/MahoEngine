# 从异步资产加载计算图样本

链接 `Maho::ComputeAsset`，宿主选择 `Asset` 和对应存储插件。模块仅依赖 Asset 公共协议与 ComputeGraph。每个 `TSnapshot<T>` 管理一个在途请求和最近一次确认的独立样本，全部操作在同一驱动线程上完成。销毁世界时先销毁读取器，再关闭服务。

1. 用清单里的 GUID、内容版本和时间要求组成 `ComputeAsset::FDemand`。同一图端口的版本须能区分不同内容，包括不同资产产生的内容。
2. 调用 `Source.Begin(Wanted, Decode)`，保存票据。运行时优先使用已登记的 GUID。独立程序可传虚拟路径作为第三个参数，首次查找未登记路径时 Asset 会同步读取该文件的头部。
3. 宿主在每帧统一调用有预算的 `IAssetService::PumpCompleted`。随后对等待中的票据调用 `Source.Poll(Ticket)`。它只查对应句柄。返回 `Pending` 时可继续其他工作。无帧循环的测试和命令行程序可用 `PumpUntil` 设等待上限，它会在调用线程派发 Asset 完成事件。
4. 当 Asset 已就绪时，`Poll` 在驱动线程调用领域解码器。它接收 `const IAssetObject&`，应核验类型、布局和内容，返回 `Compute::TSample<T>{Value, Version, Step}` 或空样本。版本、步数取自解码结果，数据须独立于资产句柄。大型解码可交给已有 `IAssetFactory::DecodeOnIOThread`。读取器只请求自身资产的全部块，外部依赖由宿主管理。
5. 成功发布后调用 `Source.Bind(Run, Port, Wanted)`，或用 `Source.Find(Wanted)` 获取样本。允许滞后时，下游接收的仍是样本实际步数。新请求、取消、超时和失败均保留上次已确认样本，调用方仍须明确指定可接受的身份和时间。旧票据不能取消或覆盖新一代。

同一 GUID 在 Asset 中可命中已驻留对象。版本不匹配时读取器会拒绝发布。内容替换和缓存淘汰归资产宿主管理。

参见 [独立回放](../../../Samples/ComputePlayback/Private/Playback.cpp) 和 [设备回读与再加载测试](../../../Tests/Integration/ComputeRDG/DeviceBake.cpp)。
