# FEngineBase 的线程与任务

`FEngineBase` 在参数解析成功后创建一套线程资源，启动插件后进入项目的 `OnStartup()`。项目通过 `TaskSystem()` 使用内置的帧任务系统。专用线程和邮箱由使用它们的对象声明。三个接口沿用 [Maho2 73e19235](https://github.com/InputWindy/Maho2/tree/73e19235e3582d60f33721dd2b0cdc250f52cec6/Engine/Core/Public/Core/Task)，包含 `<EntryPoint.h>` 或 `<Runtime/Async/Async.h>` 即可使用。

| 上层对象 | 调用方式 | 谁决定执行时机 |
|---|---|---|
| [FTaskSystem](../Engine/Runtime/Public/Runtime/Async/TaskSystem.h) | `Advance`、`AddTask`、`Dispatch`、`ParallelFor`、`Submit`、`Wait` | 调用方声明读写范围与前置任务，任务图在依赖满足时调度 |
| [FThreadedServer](../Engine/Runtime/Public/Runtime/Async/ThreadedServer.h) | `Initialize`、`Post`、`Invoke`、`Flush`、`Shutdown` | 每个实例在一条固定线程上按接收顺序执行 |
| [TMailbox<T>](../Engine/Runtime/Public/Runtime/Async/EventChannel.h) | `Push`、`Emplace`、`Drain`、`DrainTo`、`Empty`、`Clear` | 任意生产者投递数据，消费方自行选择收取时机。邮箱不执行任务 |

## 从后台移交一批结果

这个最小应用用专用线程生成一个只可移动的结果。帧任务显式取走它，另一个任务读取事件。两者对同一 `Events` 对象分别声明写和读，任务系统据此推导先后顺序。

```cpp
#include <EntryPoint.h>
#include <memory>

using namespace Maho;

class FExample final : public FEngineBase
{
    FThreadedServer AssetIO{"AssetIO"};
    TMailbox<std::unique_ptr<int>> Completed;
    TEventChannel<std::unique_ptr<int>> Events;
    int Value = 0;

    bool OnStartup() override { return AssetIO.Initialize(); }

    int OnRun() override
    {
        AssetIO.Post([this] { Completed.Push(std::make_unique<int>(42)); });
        AssetIO.Flush();

        auto& system = TaskSystem();
        system.Advance(1);
        system.AddTask("Drain", [this](FTaskBuilder& b) {
            auto inbox = b.Write(Completed);
            auto events = b.Write(Events);
            return [inbox, events] { inbox->DrainTo(*events); };
        });
        system.AddTask("Consume", [this](FTaskBuilder& b) {
            auto events = b.Read(Events);
            auto out = b.Write(Value);
            return [events, out] {
                for (const auto& item : *events)
                    *out += *item;
            };
        });
        system.Wait();
        return Value == 42 ? 0 : 1;
    }

    void OnShutdown() override { AssetIO.Shutdown(); }
};

MAHO_IMPLEMENT_ENGINE(FExample)
```

示例只跑一帧，所以用 `Flush()` 保证消息已经入箱。持续运行时，可以每帧直接取走当时已有的结果，稍后到达的消息留到下一批。也可以在业务同步点调用 `Completed.Drain(vector)`，将本批数据追加到已有数组。跨线程到达顺序可能变化，需要确定顺序的业务可携带请求序号并在收取后排序。多帧复用同一事件通道时，在上批读者完成后清空，或按帧槽轮换通道。

## 帧与依赖

- 由宿主驱动线程串行推进帧并提交任务，提交过程不可重入。第一帧从 `Advance(1)` 开始，帧号严格递增。默认允许两帧在途，`Advance` 返回当前帧号、槽位和已退休的帧号。基座不代替项目驱动帧循环。
- `AddTask` 的第一层函数在提交时调用，使用 `Read`、`Write`、`ReadSpan`、`WriteSpan` 和 `DependsOn` 声明依赖，返回实际执行的闭包。按值捕获访问句柄，底层对象和内存范围必须在使用期间有效。不同实例的任务图各自维护依赖，任务句柄只在所属图内有效。
- `ParallelFor` 按粒度分块，后续读写等待所有分块汇合。可复制的函数对象每块各有一份，只可移动的函数对象由所有分块共享，须允许并发调用。每块只能修改自己负责的元素或已经同步的共享数据。
- 固定任务可用 `FTaskBuffer` 录制，逐帧配合 `FTaskSupplies` 提交，单次调用可用 `Dispatch<&Function>`。对 `TRead`、`TWrite` 参数传 `Read(value)`、`Write(value)`、匹配的指针或批量元素视图。按值参数直接传值。提交后可以复用供应区，借用的底层对象和地址须保持有效直至任务完成。不要用临时容器创建读视图。示例见 [AsyncTests.cpp](../Engine/Runtime/Tests/AsyncTests.cpp)。
- `Wait(handle)` 等待指定任务。`Dispatch` 接受批量参数时，句柄覆盖整批。`Wait()` 等待本图全部任务。等待线程可协助本图执行。禁止任务等待自身、依赖自己的后续任务或本图的全量 `Wait()`，禁止跨图循环等待。单图最多同时保留 1,048,576 个节点，包括分块和汇合节点。超过上限将触发致命诊断。
- 提交中发生复制或分配异常时，提交函数会等本次已发布的任务完成再向调用方传播异常。已经发生的业务写入不会回滚。执行期间任务体抛出的异常由 Runtime 报告，闭包在完成信号之前释放。业务失败如需影响后续任务，应显式传递结果。
- 依赖仅在同一张图、相同元素类型和标签内按地址区间推导。不要混用容器对象、容器元素或不同标签来声明同一份可变数据。`Snapshot` 会跳过写后读等待，只供调用方已保证读写隔离的快照使用。

## 线程归属和退出

[线程池](../Engine/Runtime/Public/Runtime/Async/ThreadPool.h) 统一创建、跟踪和回收通用工作线程与专用线程。默认通用线程数取硬件并发数，限制在 1 至 8。项目重写 `GetWorkerCount()` 返回正数可指定数量。返回 0 时可用 `MAHO_PARALLELISM` 覆盖默认值，接受 1 至 1024。只读的 `WorkerPool()` 可用于构造 `TParallelEventSink<T>`。

- `FThreadedServer` 的名称用于标识线程，两个同名对象仍独立。生命周期由所属对象串行驱动。成功初始化后可并发 `Post`。需要检测拒绝时用 `TryPost`。`Invoke` 同步返回结果或转抛异常，服务器线程重入时直接调用，停止后拒绝入队时抛出 `std::logic_error`。`Flush` 等待队列和捕获清理，服务器线程内调用直接返回。请从外部线程执行 `Shutdown`。
- 插件目标通过 `PRIVATE_DEPS Maho::Runtime` 使用同一套接口。专用线程和邮箱按构建时的逻辑模块名自动归属。插件若需要帧任务系统，在 `Startup` 中从 `context.Services.Acquire<IAsyncRuntime>()` 取得凭证，检查后用 `runtime->ForModule(MAHO_LOGICAL_MODULE_NAME)` 找到自身实例并调用 `scope->TaskSystem()`。凭证须覆盖完整使用期。参考 [AsyncConsumer.cpp](../Tests/Integration/AsyncConsumer.cpp) 和 [LogModule.cpp](../Plugins/Common/Log/Private/LogModule.cpp)。
- 在 `OnStartup` 或插件 `Startup` 起使用线程和消息接口。把专用线程、邮箱和服务凭证限制在所属实例内。多个目标共用的内联工厂或模板须从调用目标显式传入归属，例如插件用 `std::make_unique<TMailbox<int>>(MAHO_LOGICAL_MODULE_NAME)`，项目传空模块名。这样静态链接合并模板实例时也能绑定正确的所有者。
- `IAsyncRuntime` 的归属查询和 `IsAccepting()` 可跨线程调用。只用自己实例的上下文，并在使用期间保留凭证。项目或插件销毁前须归还凭证，宿主释放线程资源前会检查泄漏。外部回调只将拥有所有权的数据投入邮箱。提供回调源的插件负责注销回调，确认在途访问结束。消息构造、移动和析构均不得重入同一邮箱。普通 `Clear()` 允许继续投递，所属实例停止后邮箱永久关闭，丢弃新消息并解除服务借用。重新启动须创建新邮箱。
- 项目启动失败、运行返回或抛出异常时，基座关闭项目投递，等待任务和专用线程上的闭包销毁，清理未收取的消息。仅成功启动的项目执行 `OnShutdown`。在关闭前完成最后一次需要发布的业务结果收取。不要把工作结束条件留给后续的 `OnShutdown` 或 `Shutdown`。
- 派生对象释放成员后，基座逆序卸载插件。每个插件的 `RequestStop` 返回后，宿主关闭该实例的投递，非阻塞地检查任务、专用线程工作及邮箱清理。若有未完成的图任务或注册过的邮箱，默认后端通过线程池按需启动临时线程，只协助该实例的图，等专用线程上的工作完成后关闭邮箱。这样即使提供方占用唯一的通用工作线程，消费者也能继续退出。清理线程由宿主回收，启动失败时阻止卸载。
- 插件的停止检查、外部访问和服务借用全部就绪后，Core 才会销毁实例并释放动态库。启动回滚使用相同检查。专用线程对象须在其所属实例销毁前关闭或随成员析构。禁止把插件回调、析构函数或对象留到卸载后的静态或线程局部存储清理阶段。

桌面 Development 的宿主和插件共享 Runtime 动态库及同一份类型标识、工作线程状态。Shipping 和移动端静态集成。使用默认注册表的同一进程一次运行一个引擎实例。独立 Core 测试宿主可以不发布 Async，Log 在此情况下同步输出。构建时可通过 `MAHO_ASYNC_SOURCE` 指定实现 [CreateAsyncHost](../Engine/Runtime/Public/Runtime/Async/AsyncHost.h) 的源文件。默认后端和替代实现使用同一组 `ctest -R Async` 测试。
