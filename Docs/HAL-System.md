# 系统信息和线程控制

通过 [System.h](../Engine/Core/Public/Core/HAL/System.h) 和 [Thread.h](../Engine/Core/Public/Core/HAL/Thread.h) 使用 `Maho::HAL`。线程创建、休眠、锁、原子变量继续使用 C++ 标准库。需要并发度提示时直接调用 `std::thread::hardware_concurrency()`，该值可能为零。

## 查询系统信息

| 调用 | 返回内容 |
|---|---|
| `QuerySystemInfo()` | 系统名称、版本、设备型号、CPU 型号和物理核心数 |
| `QueryCPUFeatures()` | 当前进程可用的 SSE2、SSE4.1、SSE4.2、AVX、AVX2、NEON 和 ARM CRC32 标志 |
| `QueryMemoryInfo()` | 物理内存总量、可用物理内存和当前进程驻留内存，单位为字节 |

系统名称始终存在。设备信息、版本、核心数和内存字段无法读取时返回空的 `std::optional`。CPU 特性标志为假时使用通用代码路径。系统信息可能需要访问注册表或逐个读取逻辑 CPU 的拓扑，适合在启动时按需查询。内存信息是调用时的快照。

- Windows 的版本号取自系统注册表，包含系统构建号。物理核心数由 [GetLogicalProcessorInformationEx](https://learn.microsoft.com/en-us/windows/win32/api/sysinfoapi/nf-sysinfoapi-getlogicalprocessorinformationex) 统计，进程驻留内存取工作集大小。
- Linux 的版本号为内核版本，Android 为系统发行版本。物理核心数按 Linux [CPU 拓扑](https://www.kernel.org/doc/html/latest/admin-guide/cputopology.html) 中在线逻辑处理器的同核列表去重。Android 沙箱可能限制 `/proc` 和 `/sys` 的访问。
- Apple 平台通过系统查询接口获取型号与版本。可用物理内存以空闲页和非活动页之和估算。系统内存信息无法代表 iOS 应用或容器的可用配额。

## 设置当前线程

三个操作均返回 `bool`，最后一个参数为 `std::error_code&`。成功会清空错误码，失败会给出原因。只有调用线程受到影响。

| 操作 | 行为 |
|---|---|
| `SetCurrentThreadName` | 输入非空 UTF-8 字符串，禁止内嵌 NUL。Linux 和 Android 至多 15 字节，Apple 平台至多 63 字节。Windows 使用 [SetThreadDescription](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-setthreaddescription)，缺少入口时返回 `not_supported`。 |
| `SetCurrentThreadPriority` | `EThreadPriority` 提供 Low、Normal、High。Windows 分别映射到低于普通、普通和高于普通的线程优先级，Linux 和 Android 对应 nice 值 5、0、−5，Apple 对应 Utility、Default、User Initiated 三种 QoS。 |
| `SetCurrentThreadAffinity` | 提供一组从 0 开始的逻辑 CPU 编号，空集合无效。Windows 以[当前处理器组](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-setthreadaffinitymask)为范围。Linux 和 Android 的实际可用集合受调度器和进程资源限制。macOS 和 iOS 不支持硬绑定，返回 `std::errc::not_supported`。 |

系统可拒绝优先级和亲和性请求。Linux 上提高优先级可能需要额外权限，即使是恢复之前降低的优先级也可能失败。测试只对短生命周期的工作线程设置这些属性，见 [SystemTests.cpp](../Engine/Core/Tests/HAL/SystemTests.cpp)。
