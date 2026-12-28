# Core HAL

HAL 是 [MahoCore](../Engine/Core/CMakeLists.txt) 内部的平台适配代码。项目可包含 `<Maho.h>`，也可只包含用到的公共头文件。全部接口位于 `Maho::HAL`，使用 `CORE_API`，随 Core 一起静态或动态链接。平台头文件只在实现中使用。

下表列出已提供的能力。五平台差异和实测范围见[窗口与输入](HAL-WindowInput.md)，移动端接线和待定范围见[移动端窗口与输入](HAL-MobileGaps.md)。

## 能力和边界

| 级别 | 公共头文件 | 使用场景 |
|---|---|---|
| P0 | [DynamicLibrary.h](../Engine/Core/Public/Core/HAL/DynamicLibrary.h) | 加载、查找函数符号、释放动态库 |
| P0 | [Debug.h](../Engine/Core/Public/Core/HAL/Debug.h) | 探测调试器、条件中断、向平台发送原生诊断 |
| P1 | [Paths.h](../Engine/Core/Public/Core/HAL/Paths.h) | 获取宿主程序的路径和应用数据、缓存、配置目录。见[路径约定](HAL-Paths.md) |
| P1 | [System.h](../Engine/Core/Public/Core/HAL/System.h) | CPU 型号、指令集特性、物理核心数、操作系统、设备型号及内存信息 |
| P1 | [Thread.h](../Engine/Core/Public/Core/HAL/Thread.h) | 当前线程命名、优先级和 CPU 亲和性。见[系统与线程](HAL-System.md) |
| P1 | [Environment.h](../Engine/Core/Public/Core/HAL/Environment.h) | 设置、删除当前进程的环境变量 |
| P1 | [Process.h](../Engine/Core/Public/Core/HAL/Process.h) | 直接启动子进程、等待、超时、终止和回收。见[子进程与环境变量](HAL-Process.md) |
| P1 | [MemoryMappedFile.h](../Engine/Core/Public/Core/HAL/MemoryMappedFile.h) | 映射已有普通文件，按只读或读写方式借用字节视图 |
| P1 | [DirectoryWatcher.h](../Engine/Core/Public/Core/HAL/DirectoryWatcher.h) | 监听指定目录下的直接子项，报告增删和修改 |
| 按需启用 | [Network.h](../Engine/Core/Public/Core/HAL/Network.h) | IPv4、IPv6、名称解析、非阻塞 TCP 和 UDP、可唤醒的限时等待。见[网络操作与验证](HAL-Network.md) |
| 按需启用 | [Window.h](../Engine/Core/Public/Core/HAL/Window.h) | 驱动系统事件、查询显示器、管理原生窗口、短借窗口资源、保护[跨帧呈现目标](WindowSurface.md)、对接系统输入法和键鼠、触点、笔与文件拖放事件 |
| 按需启用 | [Input.h](../Engine/Core/Public/Core/HAL/Input.h) | 读取手柄、加速度和角速度，控制设备振动 |

按 [R1](../AGENTS.md) 直接使用 C++20 的能力。路径运算、目录遍历和创建用 `std::filesystem`，普通文件读写用文件流，环境变量读取用 `std::getenv`，计时与休眠用 `std::chrono` 和 `std::this_thread`，同步用互斥锁、条件变量和原子操作。项目和插件的异步业务由 [Runtime/Async](Async.md) 管理。HAL 不管理资源挂载、项目路径别名、任务队列或游戏主循环。

## 使用约定

- 带 `std::error_code&` 的操作成功时清空错误码。平台缺少某项操作时返回 `std::errc::not_supported`。权限不足和无效参数可通过错误码区分。系统信息中不可用的字段用空的 `std::optional` 表示。
- 文本参数使用 UTF-8，文件路径直接传 `std::filesystem::path`。Windows 路径可从宽字符串或 C++20 的 `u8` 字面量构造。
- 动态库、子进程、文件映射和监听器均为独占资源，可以移动。一个对象的操作由调用方串行化。**析构或移动赋值会等待对象原先持有的子进程退出**，限时任务应在超时后显式决定是否终止。
- iOS 不提供通用子进程操作。Android 受系统版本与执行权限限制。Apple 平台不支持硬绑定线程到指定逻辑 CPU。调整线程优先级也可能因权限不足而失败。不要把不支持、无权限和查询结果为零混为一谈。

## 动态库与诊断

`FDynamicLibrary` 仅在 `MAHO_MODULAR=ON` 时加载文件。传入受信任的绝对路径，`FindSymbol` 返回借用的函数地址，调用前要核对真实签名。关闭库前必须结束所有调用、撤销相关回调、销毁来自该库的对象。静态构建沿用编译期链接的入口，模块清单、ABI 检查、依赖排序和失败回滚由[模块管理器](Modules.md)负责。

`IsDebuggerAttached()` 在无法确认时返回 false。`BreakIfDebuggerAttached()` 只在检测到附加调试器后请求中断。`MAHO_ENSURE_BREAK` 在 Development 下通过它工作。应用通常调用 `Maho::ReportError`，需要直接写原生诊断时可调用 `WriteDiagnostic`，后者不触发应用错误回调。Android 使用 logcat，其他平台写入 stderr，Windows 在调试器附加时也写入调试输出，Apple 同时使用系统日志。

## 文件映射

```cpp
#include <Core/HAL/MemoryMappedFile.h>

bool UpdateFirstByte(const std::filesystem::path& path, std::error_code& ec)
{
    Maho::HAL::FMemoryMappedFile file;
    if (!file.Open(path, Maho::HAL::EMapAccess::ReadWrite, ec))
        return false;
    auto bytes = file.WritableBytes();
    if (bytes.empty())
    {
        ec = std::make_error_code(std::errc::invalid_argument);
        return false;
    }
    bytes.front() = std::byte{1};
    return file.Flush(ec);
}
```

映射整个现有文件。零长度文件允许打开并返回空视图。只读映射的 `WritableBytes()` 始终为空。映射期间须防止其他代码截断文件。关闭后所有借用的 `std::span` 失效。`Flush` 请求写回映射页，不承诺断电后数据和元数据已持久化。Windows 的语义见 [FlushViewOfFile](https://learn.microsoft.com/en-us/windows/win32/api/memoryapi/nf-memoryapi-flushviewoffile)。

## 文件变化监听

```cpp
#include <Core/HAL/DirectoryWatcher.h>

std::error_code ec;
Maho::HAL::FDirectoryWatcher watcher;
if (!watcher.Open(directory, ec))
    return;

// 由应用定期调用，保留同一个 watcher。
auto changes = watcher.Poll(ec);
if (ec)
    return;
for (const auto& change : changes)
{
    if (change.Kind == Maho::HAL::EFileChange::Rescan)
    {
        // 队列发生溢出，重新枚举整个目录。
        break;
    }
    auto path = directory / change.Name;
    // 按 Added、Removed 或 Modified 处理 path。
}
```

- 仅覆盖指定目录的直接子项。关注单个文件时监听其父目录并按 `Name` 筛选。改名通常对应旧名删除和新名添加。事件可能重复、合并或分批返回。轮询出错后检查 `ec` 并重新打开监听器。
- Windows 通过 [ReadDirectoryChangesW](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-readdirectorychangesw) 提交异步读取，关闭时等待[取消完成](https://learn.microsoft.com/en-us/windows/win32/api/ioapiset/nf-ioapiset-cancelioex)。Linux 和 Android 用 [inotify](https://man7.org/linux/man-pages/man7/inotify.7.html) 非阻塞读取。收到 `Rescan` 时用标准库重新枚举，恢复应用维护的状态。
- macOS 和 iOS 在调用线程上使用 `std::filesystem` 比较两次目录快照，开销随子项数增长。两次轮询间短暂出现又消失的条目，或大小和时间戳都未变化的内容替换可能无法观察到。
- 映射写入不保证产生文件事件。应用知道自己修改了映射时，应直接通知使用方。监听结果仅提示刷新，读取前仍需处理文件已消失或尚未写完的情况。

## 验证

[HAL 测试](../Engine/Core/Tests/HAL/) 随桌面 CTest 构建。下面的命令只重跑 HAL 测试。移除 `-R` 过滤条件可同时验证模块集成、诊断和示例应用。

```sh
cmake --preset windows-development
cmake --build --preset windows-development
ctest --preset windows-development -R "Core[.]HAL[.]"
```

另一种配置使用 `windows-shipping`。Linux 与 macOS 使用各自的同名平台预设。移动端还需在目标设备上验证沙盒目录、日志可见性和权限行为。
