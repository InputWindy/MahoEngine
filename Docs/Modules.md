# 模块与服务

`FEngineBase` 在 `OnStartup()` 前用 `FModuleManager` 安装构建清单，项目清理后按依赖逆序卸载。省略清单即可零插件运行。项目和插件通过 [Runtime/Async](Async.md) 提交工作，基座按实例等待工作和捕获对象清理。完整示例见[入口集成测试](../Tests/Integration/EngineAsyncTests.cpp)。

## 构建时选择实现

服务接口、逻辑模块名称和实现目标各自独立。[Contracts.h](../Tests/Integration/Contracts.h) 中的 `Test::IValue` 是公共接口，`Provider` 是逻辑名，`TestProvider` 和 `AlternativeProvider` 是候选实现。消费者只需要接口头和逻辑名。

```cmake
add_library(Contracts INTERFACE)
target_include_directories(Contracts INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}")
maho_add_plugin(NAME TestProvider MODULE Provider DEFAULT
                SOURCES Provider.cpp PRIVATE_DEPS Contracts)
maho_add_plugin(NAME AlternativeProvider MODULE Provider
                SOURCES AlternativeProvider.cpp PRIVATE_DEPS Contracts)
maho_add_plugin(NAME TestConsumer MODULE Consumer DEFAULT
                SOURCES Consumer.cpp PRIVATE_DEPS Contracts)

maho_link_plugins(MyApp Consumer Provider)
maho_link_plugins(OtherApp Consumer Provider OVERRIDES Provider=AlternativeProvider)
```

- 每个宿主创建后调用一次 `maho_link_plugins`，显式列出全部逻辑模块。每个选用的模块只能选一个实现。省略 `MODULE` 表示默认实现与逻辑名同名。已有工程中若目标名与描述符不同，须补写 `MODULE 逻辑名 DEFAULT`。
- 每个实现用 `MAHO_IMPLEMENT_MODULE(FProvider, "Provider", nullptr)` 导出工厂。在消费者的描述符中给出具有静态存储期、以空指针结尾的依赖名数组，见 [Consumer.cpp](../Tests/Integration/Consumer.cpp)。宏静态校验名称，装载时还会核对清单中的 `ExpectedName`。模块 ABI 已升级为 **2**，所有实现和宿主须一起重编。
- 应用入口自动读取生成的 `<MahoPlugins.h>`。动态模式只接受受信任的绝对目录和相邻库文件名。Windows、Linux 部署在可执行文件旁，macOS 应用放在 `Contents/Frameworks`。静态模式直接引用唯一工厂符号，忽略目录。
- 同一构建使用兼容的 C++ 工具链及运行库。服务类型标识采用编译器类型拼写，只用于本次构建。跨模块接口须放在独立、具名的共享头文件中。

## 服务借用

插件只通过自己的 `Context.Services.Register<IValue>(&Value)` 发布服务。默认根表和宿主自建根表的直接注册只用于宿主负责全程保活的服务。宿主提供的注册表必须比管理器活得久。

```cpp
if (auto value = Context.Services.Acquire<Test::IValue>())
    result = value->Read();
```

`Acquire<T>()` 和默认根表的 `Maho::GetService<T>()` 返回可移动、不可复制的 `TServiceLease<T>`，查询失败时为空。用完即离开作用域或调用 `Reset()`，不得在凭证失效后继续使用取出的指针、引用或函数。服务接口自行约定并发调用规则。

同一提供方的所有服务共享一份借用控制。关闭借用入口与并发获取由同一把锁协调。提前 `Unregister` 或 `Clear` 只能撤销自己的登记，旧借用依然有效，提供方仍须保留对象。最后一份凭证归还只通知 Core，由宿主下一次推进操作时决定能否销毁。阻塞等待前应先归还自己持有的相关凭证。

## 宿主如何推进装卸

以下管理器操作由基座或独立的 Core 契约测试宿主执行。应用运行期间保持构建清单不变。基座在安装前注册 `IAsyncRuntime` 并设置 `SetQuiescenceFence`，使正常退出和启动失败回滚都经过同一套异步检查。

同一管理器的全部操作与状态查询由宿主在同一线程串行执行。服务借用可以跨线程。安装先检查 ABI、名称、依赖和环，按依赖顺序同步执行 `Startup`。正常退出按相反顺序逐个停止，消费者清理时仍能借用依赖。单模块卸载会拒绝仍被依赖的提供方，其余模块继续运行。

| 调用 | 约定 |
|---|---|
| `BeginInstallBatch`、`BeginUninstall`、`BeginUninstallAll` | 启动并推进一次。同步部分可能立即完成，异步停止或失败回滚可能返回 `Pending` |
| `Poll()` | 推进当前操作，遇到尚未满足的停止条件就返回。需要主线程继续处理事件时使用 |
| `Wait()`、`WaitFor(milliseconds)` | 通过同一个 `Poll` 推进。超时返回 `Pending` 和 `TimedOut=true`，原操作仍在，可再次轮询或等待 |
| `InstallBatch`、`Uninstall`、`UninstallAll` | 对应的 Begin 与等待组合。仅适合继续执行不依赖当前线程处理事件的情况 |
| `GetOperationStatus()`、`GetModuleState(name)` | 查询操作与模块状态。`IsInstalled` 和 `InstalledCount` 包括尚未移除的停止中实例 |

`FModuleOperationResult` 仅在 `Succeeded` 时转为真。忙时发起新请求或在生命周期回调内重入会收到 `Rejected`，不会改写原操作。初始状态为 `Idle`。安装验证失败或安全回滚完成时返回 `Failed`，可修正后重试。停止失败时进入 `Blocked`，保留实例、库和必要依赖，拒绝后续装卸。宿主必须在管理器析构前完成安全卸载。若仍有模块或未完成的操作，析构会报告致命错误并终止进程。

## 模块何时可以销毁

1. Core 先关闭此模块的服务注册和新借用，再调用幂等的 `RequestStop`。模块应停止接收工作并启动清理，保留已有借用需要的服务。
2. `PollStop` 返回 `Pending`、`Ready` 或 `Failed`。前两个停止接口均为非阻塞、`noexcept`。同步模块可沿用默认实现。异步模块须确认自己的工作、回调和闭包析构均已结束后才报告永久有效的 `Ready`。此时模块状态为 `Quiescent`，仍可能有外部访问。
3. 如有借用以外的外部入口，宿主须预先用 `SetQuiescenceFence` 注册按逻辑名检查的非阻塞回调。第一次检查就要封闭新入口，待在途调用及回调对象全部清理后才返回 `Ready`。回调及其捕获必须由常驻代码保活，检查失败或抛出异常将阻止卸载。无此回调表示宿主保证不存在这类访问。错误回调同理，不能把可卸载的插件函数直接留给 `SetErrorSink`，清空指针不会等待在途调用。
4. 模块就绪、全部借用归还、外部访问结束后，Core 对成功启动者调用一次同步 `Shutdown`，清除残余登记，调用提供方的销毁函数，最后释放动态库。
5. 进入过 `Startup` 的实例即使返回失败或抛出异常，也先走相同的安全停止流程，跳过 `Shutdown`，通过 RAII 清理部分初始化资源。然后只逆序回滚本批已启动的模块。先前安装的模块继续运行。

## 原始内存

`<Core/Memory/Memory.h>` 提供 `FMemory::Malloc(bytes, alignment)` 和 `FMemory::Free(ptr, bytes, alignment)`。省略分配对齐时，释放传入 `FMemory::DefaultAlignment`。非空指针的原始字节数和对齐值必须随释放责任一同交接。调用方负责构造和析构对象。零字节或分配失败返回空指针，释放空指针无操作。

默认 `FDefaultMalloc` 使用标准 C++ 的非抛出分配和配对释放，支持目标允许的超额对齐。全局 `new/delete` 和标准容器行为保持原样。项目可配置 `-DMAHO_MALLOC_SOURCE:FILEPATH=<绝对路径>`，将一个定义 `Maho::Detail::GetMallocBackend() noexcept` 的源文件编入 Core，返回唯一、线程安全、在静态初始化与退出阶段均存活的 `IMalloc&`。运行期间不可切换。将缓存值清空即可恢复默认后端。示例见 [测试替代后端](../Engine/Core/Tests/Memory/TestMalloc.cpp)。

## 验证

桌面构建启用 `BUILD_TESTING` 后运行 CTest。`Core.Memory` 在两种后端下使用相同源码，测试后端还检查退出时传回的原指针、字节数与对齐。`Integration.Modules` 与 `Integration.Modules.Alternative` 运行同一消费者和契约测试。`Integration.ModuleLifecycle` 通过[测试插件](../Tests/Integration/LifecycleConsumer.cpp)分别验证三种装卸场景中的四种等待条件，`Integration.UnsafeShutdown` 在子进程中检查停止失败后的析构保护。

模块接口、依赖排序和服务查找沿用 Maho2 的设计，来源与许可见 [LICENSE.Maho2.txt](../LICENSE.Maho2.txt)。
