# 子进程与环境变量

## 启动与回收

引入 [Process.h](../Engine/Core/Public/Core/HAL/Process.h)。`Maho::HAL::FProcess` 独占一个直接子进程，可以移动。Windows 使用 [CreateProcessW](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-createprocessw)，Linux 和 macOS 使用 [posix_spawn](https://man7.org/linux/man-pages/man3/posix_spawn.3.html)。

Android 默认构建在运行时[查询系统提供的入口](https://developer.android.com/ndk/guides/using-newer-apis)。API 28 起可调用 `posix_spawn`，执行权限仍由 Android 决定。应用私有目录受[执行权限限制](https://developer.android.com/about/versions/10/behavior-changes-10)。缺少入口的 Android 设备和 iOS 目标会返回 `std::errc::not_supported`。

```cpp
#include <Core/HAL/Process.h>
#include <array>

using namespace std::chrono_literals;
using namespace std::string_view_literals;

std::optional<std::uint32_t> RunTool(const std::filesystem::path& tool,
                                     std::error_code& ec)
{
    const std::array arguments{"--name"sv, "示例 项目"sv};
    auto child = Maho::HAL::FProcess::Start(tool, arguments, ec);
    if (ec)
        return std::nullopt;
    auto code = child.WaitFor(10s, ec);
    if (ec == std::errc::timed_out)
    {
        std::error_code stopError;
        if (!child.Terminate(stopError))
            ec = stopError;
    }
    return code;
}
```

- `Start` 接收可执行文件路径，按进程当前目录解析相对路径，不搜索 PATH，也不调用 shell。参数为 UTF-8 字符串，调用方省略 `argv[0]`，无需添加引号。Windows 遵循 [Microsoft CRT 参数解析规则](https://learn.microsoft.com/en-us/cpp/c-language/parsing-c-command-line-arguments)，使用 `CREATE_NO_WINDOW` 启动控制台子程序。子进程继承当前工作目录和进程环境。
- `IsValid()` 表示成功持有子进程或其退出状态。用 `WaitFor(0ms, ec)` 轮询，`Wait(ec)` 一直等待。超时返回空值和 `std::errc::timed_out`，子进程仍由原对象持有。正常返回的状态可重复读取，非零退出码也属于有效结果。POSIX 平台上因信号退出的状态记为 128 加信号编号。
- `Terminate(ec)` 强制终止直接子进程并回收，已退出时保留原退出码。它不影响后代进程。**析构和移动赋值会等待原先持有的子进程退出**。长时间运行的任务需显式安排退出。
- 由同一线程串行操作进程对象。POSIX 宿主需保留子进程的等待状态，避免忽略 `SIGCHLD` 或由其他代码回收同一 PID。

## 修改环境变量

引入 [Environment.h](../Engine/Core/Public/Core/HAL/Environment.h)。五端都可以调用 `Maho::HAL::SetEnv(name, value, ec)` 和 `Maho::HAL::UnsetEnv(name, ec)`，只修改当前进程的环境。读取直接使用 `std::getenv`。在启动其他线程前完成修改，或由宿主保证环境读写及创建子进程之间互斥。修改后重新获取变量值，避免继续使用之前的指针。

名称不可为空或包含等号。名称和值均不可包含 NUL。Windows 使用 [`_wputenv_s`](https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/putenv-s-wputenv-s)，写入时将 UTF-8 转换为 UTF-16，`std::getenv` 的窄字符串读取仍受系统代码页影响。Windows CRT 将空值解释为删除，在该平台设置空值会返回 `std::errc::not_supported` 并保留旧值。POSIX 可设置空值。各平台均使用 `UnsetEnv` 显式删除。

[桌面测试](../Engine/Core/Tests/HAL/ProcessTests.cpp) 以测试程序自身为子进程，覆盖空参数、特殊字符、中文、环境继承、超时、强制终止、无效输入、所有权移动和退出状态缓存。
