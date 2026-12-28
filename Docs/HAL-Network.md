# Core HAL 网络操作

[Network.h](../Engine/Core/Public/Core/HAL/Network.h) 随 `Maho::Core` 提供。数值地址转换、同步解析、非阻塞套接字和限时等待彼此独立。零插件宿主可以直接使用这些机制。只链接 Core 不会创建套接字、监听端口或启动后台线程。连接身份、消息边界、队列容量和超时策略交由 [Network](../Plugins/Network/Public/Network/INetwork.h) 或使用方选择。

## 可观测行为

| 输入 | 必须区分的结果 | 验证方法 |
|---|---|---|
| 非阻塞 TCP 连接 | 未完成、连接成功、终态失败 | 对同一个回环地址分别使用监听端口和仅绑定的端口。重复查询失败结果，不能因系统错误已读取而变为成功 |
| TCP 发送后暂停接收 | 部分成功、当前不可写、连接中断 | 始终只推进实际发送的字节数。恢复接收后逐字节比对，且总接收量始终小于等于已发送量 |
| UDP 报文长度为 0、缓冲区长度、缓冲区长度加 1 | 空数据报、完整报文、截断 | 同时检查来源、已复制前缀和下一次读取。截断后的余量不可再次读取 |
| 唤醒先于等待、与等待并发、重复发生 | 合并同一批请求、保留新请求、限时返回 | 连续唤醒一万次后消费一次。独立线程与等待者再交接两百轮，最后一次限时检查不得观察到旧请求 |

## 地址与名称

macOS 的 `FProcess::Start` 仅为允许继承的标准流显式开放文件描述符，其他描述符在执行子程序时默认关闭。并发启动子进程时，宿主需保持 0、1、2 的标准流身份稳定，避免网络描述符占用已关闭的标准流编号。已经验证编译，Darwin 原生并发行为待验。

`FEndpoint` 包含地址族、网络序的地址字节、主机序的端口和 IPv6 接口索引。IPv4 仅使用前四个字节，其余字节和索引必须清零。地址族须与套接字一致，IPv6 套接字只处理 IPv6。双栈服务应分别绑定。使用 `Any` 可允许来自所有本机接口的连接。仅需本地连接时选择 `Loopback`。

```cpp
#include <Core/HAL/Network.h>
#include <utility>

Maho::HAL::ESocketError OpenLocalListener(Maho::HAL::FSocket& out, Maho::HAL::FEndpoint& endpoint)
{
    using namespace Maho::HAL;
    if (out.IsOpen()) return ESocketError::InvalidState;
    FSocket socket;
    auto result = socket.Open(EIPFamily::IPv4, ESocketType::TCP);
    if (result == ESocketError::None) result = socket.Bind(FEndpoint::Loopback(EIPFamily::IPv4));
    if (result == ESocketError::None) result = socket.Listen(16);
    if (result == ESocketError::None) result = socket.LocalEndpoint(endpoint);
    if (result == ESocketError::None) out = std::move(socket);
    return result;
}
```

端口 0 仅用于请求系统分配端口。用 `LocalEndpoint` 查询实际绑定结果。`ParseAddress` 接收不带方括号和端口的数值地址，允许在 IPv6 地址后附加十进制 `%索引`。`FormatAddress` 只输出地址及非零索引。

`ResolveEndpoints` 接收数值地址或最多 254 字节的 ASCII 主机名。成功时按系统返回顺序去重并替换输出，失败时保留旧输出。主机名查询可能阻塞到系统返回，`Wake` 不能取消它。用于启动准备，或由 [Runtime/Async](Async.md) 调度并等待实际结束。对退出时间有硬性限制的路径应使用事先解析好的地址。HAL 不发起隐式解析或重试。

## 资源与收发

`FSocket` 独占句柄，可以移动。一次操作仅借用参数中的数组和地址，返回后无需保持缓冲区。包括等待、移动和关闭在内的访问由调用方串行化。`Open` 和 `Accept` 的目标必须关闭，失败时目标保持关闭。成功后由该对象负责关闭，移动赋值先关闭原资源。`Close` 可重复调用，析构也会关闭资源。禁止在系统动态库装卸回调中进行网络初始化或清理。

| 操作 | 契约 |
|---|---|
| TCP 服务端 | `Open → Bind → Listen → Accept`。积压请求数必须大于零。未到达连接时返回 `WouldBlock`。接入后新套接字独立于监听者 |
| TCP 客户端 | `Open` 后可先绑定本地端口。`Connect` 返回 `None` 可立即使用。返回 `WouldBlock` 后反复查询 `FinishConnect`，终态失败须关闭后重新打开 |
| TCP 收发 | 非空缓冲区，单次处理最多 `INT_MAX` 字节。成功按 `Bytes` 前进，`WouldBlock` 不前进。`ShutdownWrite` 结束本端发送，接收仍可继续。读到有序结束返回 `Closed`，对端仍可接收回传数据 |
| UDP 收发 | 发送可使用空数据报。首次 `ReceiveFrom` 前先绑定或成功发送。接收缓冲区必须非空。报文过大时返回 `Truncated`、已复制的字节数和来源，余量已丢弃。完整数据报的 `Bytes` 可以为零 |
| 长度限制 | UDP 单次发送上限为 IPv4 65,507 字节、IPv6 65,527 字节。实际路由和平台可能进一步降低上限，失败返回 `MessageTooLarge` 等错误 |

原生写入成功仅说明本机接受了指定字节。`Close` 不承诺对端已收到、解码或应用。UDP 可能丢失、重复或乱序。Windows 可在 UDP 读取中报告先前发送对应的端口不可达，应用须结合操作类型判断。[Winsock recvfrom](https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-recvfrom)

## 等待、唤醒与退出

`FSocketWaiter` 由一个线程驱动。`Wait` 接受零到 `INT_MAX` 毫秒，零表示立即检查，可只等待唤醒。每条 `FSocketWait` 指向一个打开的套接字，至少选择一个读写方向。结果按输入顺序返回，处理成本和复用的等待数组容量随条目数线性增长。系统的文件描述符和等待数量限制仍然适用。

- `TimedOut` 表示本次未观察到事件。信号中断、迟到的内部通知不会重置截止时间。实际返回还受操作系统调度影响。
- 成功时同时检查 `woke`、`Readable`、`Writable` 和 `Error`。挂断可能伴有未读数据。就绪仅用于选择下一次调用，仍应检查收发或连接查询的实际结果。
- `Wake` 可以与 `Wait` 及其他 `Wake` 并发。请求通过原子标记合并，通知字节只用于缩短等待。即使发送通知时发生错误，标记仍然保留，等待者最长每 250 毫秒复查一次。调用方须检查 `Wake` 返回值。应用的数据和停止标志另行同步。
- 停止时先关闭新工作入口，设置停止标志并唤醒等待者。等待者返回后检查停止标志，结束其余工作。所有 `Wake` 和 `Wait` 调用结束后才能执行关闭或析构。禁止用另一个线程并发关闭套接字来解除等待。

## 错误和平台差异

`ESocketError` 将状态错误、参数错误、权限不足、功能不支持、地址冲突、地址不可用、资源耗尽、解析失败、连接拒绝、连接重置、不可达和超时分别报告。未映射错误返回 `Failed`。`WouldBlock` 表示此次无法推进，调用方决定是否以及何时重试。所有公共操作均不向调用方抛异常。

- Windows 按操作或资源寿命配对使用 Winsock。等待使用 `WSAPoll` 和一对互连的本机 IPv4 回环 UDP 套接字，需系统允许本地回环。连接查询用 `select` 检查可写和异常集合，再读取并缓存 `SO_ERROR` 对应的终态。[Winsock select](https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-select)
- Linux、Android、macOS 和 iOS 使用 `poll`、本地套接字对及 `recvmsg`。连接就绪后读取 `SO_ERROR`。Linux 和 Android 在发送时使用 `MSG_NOSIGNAL`，Apple 通过套接字选项 `SO_NOSIGPIPE` 避免写入断开的连接终止进程。[Linux connect](https://man7.org/linux/man-pages/man2/connect.2.html)
- Android 应用通过 `maho_add_application(... NETWORK)` 选择网络权限。Apple 端的网络访问还取决于平台授权和宿主打包设置。详见[应用构建入口](../cmake/MahoApplication.cmake)。

## 复验

桌面测试为 [Core.HAL.Network](../Engine/Core/Tests/HAL/NetworkTests.cpp)，要求本机 IPv4 与 IPv6 回环可用。只使用系统本机名称和回环地址，不依赖外部服务器。系统发送缓冲区大小不同，测试记录短写和暂不可写次数，验收条件是两端数据和关闭顺序正确。

```sh
cmake --build --preset windows-development --target MahoNetworkHALTests
ctest --preset windows-development -R "^Core[.]HAL[.]Network$" -V
cmake --build --preset windows-shipping --target MahoNetworkHALTests
ctest --preset windows-shipping -R "^Core[.]HAL[.]Network$" -V
```

本轮以相同的 8,388,615 字节序列验证每个地址族。Windows x64 Development 单次提交整段时未观察到背压。改为每次最多 262,147 字节，暂停读取后再恢复，观测到 `WouldBlock`。Linux x64 在禁用虚拟网卡的 QEMU Debian 6.1 中运行 Development 和 Shipping，两种配置、两个地址族都观测到短写和 `WouldBlock`。全部重试按实际字节数推进，接收内容完全一致。该实验只验证语义，不据虚拟机耗时推断真机吞吐。

Android ARM64 API 26 在两种配置下完成交叉链接和联网、离线应用权限对照，Development 另核对了两个 APK 中的实际权限。Apple 只用 Zig 随附的 Darwin 头文件为两个 ARM64 目标编译了 HAL 网络对象，未使用 Apple SDK。Android 设备运行和 Apple 原生构建、运行待验。
