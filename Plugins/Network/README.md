# Network 通信契约

| 宿主需要的能力 | 头文件和构建清单 |
|---|---|
| 原生非阻塞操作、解析、等待和唤醒 | [Core HAL](../../Docs/HAL-Network.md)，无需插件 |
| 工具或可信连接上的 TCP 与 UDP | [INetwork](Public/Network/INetwork.h)，选 `Network` |
| 一条加密连接上的有序消息与独立样本 | [IGameTransport](Public/Network/IGameTransport.h)，选 `GameTransport`，见[默认实现构建](Private/GameNetworkingSockets/README.md) |
| 按接收方复制世界、输入裁决和恢复 | [ReplicationFeature](../Gameplay/Features/ReplicationFeature/README.md)，可接任一通道 |

## 游戏消息后端

两个通信模块共用编译目标 `Maho::Network`，各自独立选用。仅用 GameTransport 的宿主不需要原生 Network 服务。默认实现将 GameNetworkingSockets 静态链接到私有后端，由库处理加密、拥塞控制、分片和可靠重传。选用替代实现时，项目在完整构建清单中加入 `OVERRIDES GameTransport=MyGameTransport`。没有选用这个后端的项目无需安装 Protobuf。

```cmake
target_link_libraries(Host PRIVATE Maho::Network)
maho_link_plugins(Host GameTransport)
```

1. 宿主使用 `GetService<IGameTransport>()`，插件从自己的服务表借用。判空后调用 `Open`，检查返回值。整个进程同时使用一个会话，每个会话容纳多个入站和出站连接。服务线程由库管理，初始化和关闭可能阻塞。销毁会话后才能归还服务借用。
2. 驱动线程串行调用 `Listen`、`Connect`、`Pump` 和 `PollEvent`。直接 IP 连接使用非零端口，不支持 IPv6 接口索引。对每个 `Incoming` 主动 `Accept` 或 `Disconnect`。只有 `Connected` 后才能发送。未读取的建连事件可能被断开覆盖，每个槽保留终态直至取走。保持推进并排空事件，不能仅依靠后台线程处理连接请求。
3. **默认配置只验证加密链路。** 当前使用直接 IP 和库的默认身份机制，未接入受信任的证书签发、账号认证或对战授权。地址、连接代次及 `Encrypted` 均不能证明对方的身份。项目必须先完成身份与权限校验，再开放玩法。未启用 ICE、信令、NAT 穿透、中继和主机迁移。见 [Valve 连接接口](https://github.com/ValveSoftware/GameNetworkingSockets/blob/27706bd740db333167f4c6b7f7bf7723479f8aaa/include/steam/isteamnetworkingsockets.h)。
4. `EDelivery::Ordered` 在活连接内保序。独立样本 `Independent` 可丢失或乱序，不要求先前样本到达。两种交付使用同一条连接。发送前按 `Window` 取得本次额度，`Send` 成功只说明本地接纳。瞬时拥塞返回 `BackPressure`，没有容量保证。停止前自行等待业务确认，`Disconnect` 和销毁会话会放弃未完成的交付。
5. `MaxPeers` 限定 1 至 8191 个驱动槽，关闭中的连接还可能占用 SDK 句柄。单条正文上限可配置为 63 至 524287 字节，独立样本再限制到 16499 字节，留一个字节给消息标签。超过该界限会直接报错，防止库将不可靠消息自动改为可靠。收发缓冲各为 4096 至 268435456 字节，发送至少容纳正文上限加 1，接收至少容纳正文上限加 1317，以容纳标签、可靠流头和跨消息的一个分段。收件条数 2 至 268435456，连接和空闲时限均为正毫秒数。SDK 的握手、排队回调、内部重传、操作系统和分配器内存另计。

[Delivery](Public/Network/Delivery.h) 只表达交付、标签、消息和额度。原生 [FEndpointRoute](Public/Network/EndpointRoute.h) 管理连接 ID、可选 UDP 地址及路径代次，`FGameRoute` 通过连接代次关联消息。通道负责检查来路，事件拥有内容，消息视图只在原事件未修改时有效。两条路径独立使用各自的线格式。玩法层不解析套接字地址。详见[网络同步验收](../../Docs/NetworkAcceptance.md)。

独立消息窗口的 `SharesOrderedCredit` 表明接纳有序消息是否也会消耗这份额度。原生 UDP 与 TCP 使用各自的额度，GameTransport 默认后端的两种交付共享发送缓冲。替代实现按实际资源关系填写。上层据此决定是否为大消息留出空间。窗口只描述查询时的状态，发送结果仍须单独检查。

## 原生端点

[INetwork](Public/Network/INetwork.h) 只依赖 Core。工具可以独立使用，联机宿主可按需组合 Gameplay 和 Graphics。服务由插件发布，宿主选择通信拓扑、端口、地址族和推进时机。玩家身份、授权、消息结构、应用确认与重建策略由调用方决定。跨进程用法见 [NetworkProcessTests](../../Tests/Integration/NetworkProcessTests.cpp)。

```cmake
target_link_libraries(Host PRIVATE Maho::Network)
maho_link_plugins(Host Network)
```

项目在完整的 `maho_link_plugins` 清单中加入逻辑名 `Network` 即可。默认 `MahoNetwork` 可合并相邻 TCP 帧。桌面契约测试还编译 `MahoDirectNetwork`，通过 `OVERRIDES Network=MahoDirectNetwork` 选择一次写入至多一帧的实现。两者复用相同的帧格式与生命周期代码。项目也可以只依赖头文件目标，提供自己的同名服务。

## 驱动、借用与退出

1. 项目通过 `GetService<INetwork>()`、插件通过 `Context.Services.Acquire<INetwork>()` 借用并判空。对同一服务可并发创建多个独立端点。无效配置、分配失败或停止期间，`CreateEndpoint` 返回空。
2. 同一端点的全部操作及销毁由同一驱动方串行执行。用 `Listen` 监听 TCP、`Connect` 主动连接、`BindDatagram` 绑定 UDP，可任意组合。端口零请求系统分配，分别通过 `LocalAddress` 和 `DatagramAddress` 获取绑定结果。通配地址由调用方替换成对端可达的地址。需要域名解析时可在驱动循环外使用同步 `HAL::ResolveEndpoints`。
3. `Pump` 执行有限次非阻塞操作，驱动连接、心跳、超时、收发。循环调用 `PollEvent` 取走拥有独立数据的事件。端点不建线程、任务队列或回调。停止调用 `Pump` 就停止协议推进。同步 `SocketError` 对应 `LastSocketError()`。异步错误在事件中报告。一个连接失败时其余连接继续推进。
4. 退出前按项目策略排空发送、等待必要的应用确认和处理来包。`Disconnect` 立即终结指定连接，已入收件箱的事件仍按顺序读出。销毁端点会关闭其全部套接字并放弃未处理的数据。**先销毁端点，再归还服务借用。** 模块请求停止后，已有借用可查询状态、排空事件、断开和销毁，禁止新建端点和新 I/O。没有需要等待的后台任务。

## 交付边界

| 操作或现象 | 保证与失败处理 |
|---|---|
| `Connect` 返回 `Ok` | 已分配本地连接代次。待 `Connected` 事件后发送。失败尝试也可直接得到 `Disconnected`。零为无效代次，同一服务实例内不会复用。重新连接产生新代次，旧连接的待发数据不自动转移。 |
| TCP `Send` 返回 `Ok` | 已复制非空负载。默认消息在同一活连接上保序。计数 `MessagesSent` 在整帧交给本地系统后增加。对端应用成功须另行确认。 |
| `ReplaceKey != 0` | 同一连接相同键的新样本可替换尚未开始发送的旧样本。新样本排队尾，拒收时保留仍有效的旧样本。可设置本地单调时钟的 `ExpiresAt`。已写入任一字节的帧必须写完或终结连接。 |
| UDP `SendTo` | 一个调用尝试发送一个数据报，允许空负载。不会自动重试、重排或去重。数据报事件只有来源地址，没有 TCP 身份。接收截断报告 `DatagramError/Truncated`，整包放弃。 |
| `Disconnected` | 连接和组帧缓存已退役，后续查询该 ID 失败。`Reason` 区分主动断开、对端 EOF、帧错误、系统错误、超时、资源不足。`UnsentMessages` 包含部分写入的帧。已完整提交给系统的消息在断线时也可能尚未被对端应用。 |

TCP 帧为 4 字节大端无符号负载长度及后续字节，长度零保留给心跳。接收端在分配完整消息前核对长度。超过本地上限、EOF 截断帧头或负载均以 `InvalidFrame` 终结。完整帧之后收到 EOF 终结整条连接。这里不提供半关闭后的继续回复、业务层确认、身份认证、加密、自动重连或可靠 UDP。两端必须预先约定兼容的消息上限及业务协议。

## 容量、时钟与回压

`FNetworkConfig` 以端点为单位。所有容量和推进额度必须为正。`MaxQueuedBytes` 至少 5 字节，`MaxMessageBytes` 不超过 32 位帧长，`MaxDatagramBytes` 最多 65507，`MaxInboxBytes` 至少容纳一个最大消息或数据报。各计时器非负，设为零可独立禁用。配置不会自动放大。

- **发送。** 每条 TCP 连接独享消息数和字节额度。整帧含 4 字节头，部分写出时仍占用完整额度。单条永久超限返回 `TooLarge`，暂时无余量返回 `BackPressure`。对已连接且可发送的端点，调用 `ConnectionStats(Id, Stats)` 得到 `Stats.AvailablePayloadBytes`，即下一条普通消息的可用载荷上限。若还有消息槽，上限为 `min(MaxMessageBytes, max(0, 剩余字节 − 4))`，否则为零。查询不会主动清理过期样本或预留空间。中间不可交错其他写操作，发送仍须检查分配失败、停止和其他结果。
- **接收。** 端点收件箱受事件数和负载总字节数约束。另预分配每连接一个终态事件槽，满载时也能报告断开。每条连接最多缓存 `MaxMessageBytes + 4` 个未解析字节。已发布数据在 `PollEvent` 时移交调用方。可用额度不足时暂停 TCP 读取或保留已收到的整帧。UDP 读取前预留一份最大数据报额度，系统缓冲区在此期间可能丢包。字节额度只计协议数据，容器容量、临时拷贝、内核缓冲和调用方已取走的事件另计。
- **推进。** 每次最多接受 `AcceptsPerPump` 条新连接、读取 `DatagramsPerPump` 个数据报、访问 `ConnectionsPerPump` 条连接。每条访问的 TCP 连接每个方向至多一次系统收发，分别受字节数与消息数额度约束。解析已有完整帧可能额外拷贝一整条消息。过期扫描受每连接排队条数限制。这些是工作量上限，不保证固定耗时。
- **争用。** 发生回压时轮换最先访问的连接，同时让 TCP 和 UDP 交替优先。调用方须持续消费事件并定期腾出完整消息的字节额度。使用 `Stats` 观察收件箱积压和断开，使用 `ConnectionStats` 区分队列拒收、系统暂不可写、部分写入、心跳、过期与替换。
- **超时。** 连接仍在等待系统完成时检查 `ConnectTimeout`。已连接后，连续未收到字节且实际探测到无数据可读时检查 `IdleTimeout`。因本地收件箱满而暂停读取时不把对端误判为空闲。若长时间无发送，`HeartbeatInterval` 驱动空闲保活。选择这些值时须考虑实际推进频率、轮换间隔与链路延迟。

可独立使用 [FNetworkClock](Public/Network/Clock.h) 观察四个单调时间戳，估计远端时间、往返延迟、抖动与不确定度。调用方负责采集时间戳、确定可接受的样本年龄与时钟漂移，并在时间轴不连续时重置估计器。估计值只用于表现层，模拟步和裁决进度仍来自业务数据。

## 实验与反例

[NetworkTests](Tests/NetworkTests.cpp) 只在本机回环运行。两种实现共用同一份源码。其中的公平性上限针对持续推进且每轮排空收件箱的输入。不同平台的系统缓冲、调度与分段可能改变具体次数，测试以有界、可恢复和接收字节一致为准。

| 输入 | 预测、反例与验证 |
|---|---|
| 四条 TCP 持续积压，每轮访问两条，收件箱一个槽，另有 UDP | 按固定步长二轮转会跳过一半首访机会。发生争用时轮换首访连接。在 Windows Development 的一轮 32 个事件里，TCP 各 4 条、UDP 16 条。 |
| 三条连接分别发送 1、8、1 字节，收件箱上限 8 字节 | 旧策略从最后交付者之后开始，十轮交付 10、0、10 条。改为争用时轮换首访者后，十轮为 7、3、7，叠加 UDP 后为 8、2、8。 |
| 一端停止读取，另一端继续请求 | 每连接发送峰值不超过 262144 字节。观察到 `WouldBlock` 后另一连接仍能收到消息，慢端恢复后逐条比对原始内容与顺序。系统队列若始终未满，实验在 8 MiB 后主动收敛。 |
| 同一批 256 条 32 字节消息 | Windows Development 本机回环实测，默认合批执行 4 次发送，逐帧实现执行 256 次。两者接收的 256 条消息顺序和内容一致。这一对照只测量系统调用数量。 |

另覆盖三字节推进额度、完整帧加截断尾部、过期与替换、心跳写到一半插入业务消息、UDP 空包与截断、旧连接代次、满载断开、服务借用阻止卸载。常规运行可用 `ctest --preset windows-development -R "^Network[.]Transport" --output-on-failure` 及对应的 `windows-shipping` 配置。
