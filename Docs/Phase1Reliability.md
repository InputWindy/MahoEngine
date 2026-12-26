# 第一阶段底座可靠性与默认世界后端

代码基于 `709716e`，集成验收版本为 `c83c428`。应用的插件清单、模块借用和销毁协议不变。Engine、HAL、Runtime、Common、Window、Input 均未修改。公共接口有变动，已有项目和替代实现要同步重新编译。

后续接口变动、故障复现和量化结果见[渲染和 Gameplay 压测报告](GraphicsGameplayStress.md)。

## 如何接入世界后端

[Gameplay](../Plugins/Gameplay/README.md) 通过 `maho_link_plugins` 选择 ECS 和所需的后端。框架按世界运行显式挂载的 Feature，各 Feature 获取和归还自己的服务借用。工具可只装配一个后端，直接借用该服务并创建世界。示例见[四后端联合测试](../Tests/Integration/WorldBackendsTests.cpp)。

| 后端与接入类 | 默认实现 | 已知边界 |
|---|---|---|
| [Physics](Physics.md) · `FPhysicsFeature` | 固定步与子步，圆或球、旋转盒、摩擦、冲量、传感器、碰撞层和最近射线 | 离散检测，每对一个接触点，射线线性扫描。未实现连续碰撞、网格、关节、休眠 |
| [Navigation](Navigation.md) · `FNavigationFeature` | 三角面连通、区域权重、显式跨层链接、可替换搜索策略、障碍和查询预算 | 需要可行走三角面。障碍整面阻挡，未做体素烘焙、避让、飞行体积或平滑 |
| [Animation](Animation.md) · `FAnimationFeature` | 精灵帧、骨骼轨道、双时钟混合、局部姿态和层级矩阵 | 未做动画图、蒙太奇、IK、根运动提取或 GPU 蒙皮 |
| [AI](AI.md) · `FAIFeature` | 共享状态表、按事实变化与时间条件评估、按实例发布动作、预算和公平调度 | 项目提供事实和执行动作，未实现完整行为树编辑器、感知或环境查询 |

[GameplayFramework](../Plugins/Gameplay/GameplayFramework/Public/GameplayFramework/GameplayFramework.h) 的 `Tick` 返回 `EGameplayTickResult`。遇到步进或重基失败时立即检查结果。框架保留已完成的子步，停止当前世界后续推进。跨后端的原点变动不能作为一个整体回滚，处理方法是停止使用该世界、清理后重建。另一个世界可以继续运行。保存数据须用持久标识，运行时句柄不能跨服务卸载和代次回绕继续使用。

## 图形故障与同步

1. [RHI 公共契约](../Plugins/Graphics/RHI/README.md)去掉原生设备和队列句柄。管线携带格式和字节视图。当前默认图形后端仍为 Vulkan，着色器编译链仍输出 SPIR-V。其他编码可被识别和拒绝，尚未实现其他图形 API。
2. 不支持的能力和无效录制在预检阶段失败。单次录制不可在同一批、跨批或成功提交后重用。重复项预检失败会撤回本轮预留。录制回调抛异常时停止该帧提交，不能只提交成功的一部分。
3. 图形队列和计算队列各自递增信号，多个依赖按来源队列取最大值。最后一个图形批次没有覆盖计算尾部时，在 GPU 上补一次汇合。帧槽栅栏覆盖两个队列，复用时不再额外从 CPU 等计算时间线。顺序约束参考 [Vulkan 同步规范](https://docs.vulkan.org/spec/latest/chapters/synchronization.html)。
4. 设备等待、命令池重置或提交失败时，`GetDeviceFault()` 保留故障。部分提交的槽位保持未完成。失败不会创建一个已发信号的栅栏来替代原栅栏。调用方应停止录制，收回工作和引用，由设备所有者执行 `ShutdownDevice`，确认关闭后重新初始化。参见 [vkWaitForFences 返回值](https://docs.vulkan.org/refpages/latest/refpages/source/vkWaitForFences.html)和[设备丢失规范](https://docs.vulkan.org/spec/latest/chapters/devsandqueues.html#devsandqueues-lost-device)。
5. 启用窗口时由 Runtime 专用线程等待表面变化。只有实际变化才回到 RHI 提交线程。旧图像在提交和呈现前再次检查活动状态、撤销与代次。呈现需分别检查本次 `FRHISubmitResult` 的 `Status` 与 `Presentation`，结果随提交返回。只支持显式可识别的 SDR 格式。无法满足关闭垂直同步的请求时返回失败。
6. 模块停止时封闭入口并排空 GPU。管理器确认旧借用归还后才销毁命令池和设备。现有借用可以结束正在录制的列表，不能提交新的 GPU 工作。独立测试覆盖 [RHI 停机](../Tests/Integration/RHIStopTests.cpp)和[故障注入](../Tests/Integration/RHIFailureTests.cpp)。故障注入仅存在于测试目标，未人为使真实 GPU 掉线。

### 仍会发生等待的路径

- 复用仍在飞行的帧槽时等待对应栅栏。独立异步计算环满时拒绝提交，调用方选择何时重试。
- 同步上传、读回和生成 mip 的暂存路径仍等本次传输栅栏。纹理读回已去掉前置整设备等待。独立计算生产者要先完成，再向图形队列发起读回。
- 获取交换链图像默认最多等待 16 毫秒，`AcquireTimeoutMs = 0` 可轮询。超时、隐藏、需要重建与设备故障的含义不同。
- 交换链销毁或重建前排空相关呈现队列。显式 `WaitIdle`、资源拆卸和设备停机仍可能排空 GPU。无新提交时复用上次成功的空闲确认。当前实现尚无异步读回票据和无等待交换链回收。
- RenderFramework 的跨帧模式先等待提交任务，按帧槽收集失败。销毁 Feature 前先结束 CPU 录制，再处理 GPU 空闲结果。不要在图内任务中全量等待本图。

## 其余可靠性修复

- Audio 停止回调不等待设备打开和退出。专用线程负责结束设备，服务借用归还后由管理器销毁模块。覆盖独立 Core 宿主、真实设备、初始化冲突及启动失败回滚。
- ECS 注册表隔离运行时实体身份。WorldPartition 重置保留加载代次序列。共享资产有多个引用时拒绝全局取消。缓存与块回调会检查是否已逐出及代次是否一致，不能替代消费者在释放前自行封闭外部回调。
- 构建依赖按宿主选择解析。无外部提供方测试配置在关闭 Vulkan 查找和网络下载的条件下仍生成四个世界后端。命令见[构建说明](../README.md)。

## 验收与测量

Windows x64，Development 动态链接、Shipping 静态链接。两套配置全量各 77 项通过。额外将 RHI、四项 RHI 故障、RHI 停机、RenderFramework、WorldBackends 和 Inspect 共九项分别连续执行五次。早期分支的 Inspect IPC 用例曾失败一次，尚未确定当时的根因，后续两套配置全量及重复执行均通过。

| 负载 | Development | Shipping |
|---|---:|---:|
| 窗口尺寸不变的 Resize 调用，旧版每轮中位数 | 15.48～15.60 ms | 15.52～15.62 ms |
| 同一调用，集成版每轮中位数 | 0.8～1.0 μs | 0.8～1.0 μs |
| 集成版双帧槽 96 帧，含批末一次排空，五轮中位数 | 20.351 ms | 7.523 ms |
| 1024 个球和地板，2 子步、6 次求解，30 步均值 | 0.684 ms | 0.622 ms |
| 1152 个导航三角面上并行查询 128 次，单轮总时间 | 16.781 ms | 16.435 ms |

窗口基线在旧版仅添加同一计时循环，每轮 64 次请求，旧版三轮、集成版五轮。显卡为 RTX 5070，Development 启用 Vulkan 校验。测量反映提交线程排队与往返耗时，不能推导游戏帧率。世界后端数据取自各自分支的独立测试。机器有并行构建负载，数据用于复查趋势，未设机器相关的回归门槛。

Windows Development 额外启用 MSVC AddressSanitizer。集成版本 `6595f48` 的 16 项用例共 105 次通过，包括四后端、替代实现、联合世界、资产、音频停机、渲染框架和四项 RHI 故障注入。版本 `c83c428` 又将 RHIRDG、RHIStop、四项故障和 RenderFramework 各跑三次，共 21 次通过，未报告内存错误。调试符号不完整，发生错误时调用栈定位可能受限。上述用例不覆盖实际驱动重置、所有竞争时序或长期内存增长。

Linux x86_64 和 Android arm64-v8a API 26 使用实际插件目标、公开头和已有 Core 导出头交叉编译了四个默认后端的 Shipping 静态库，核对了目标架构。未重链整套应用或在设备上运行。macOS、iOS 原生编译与运行待有 Apple 工具链后验证。四个默认后端共用标准 C++ 和 Maho 实现，没有新增平台 API 或第三方依赖。

### 复测

在仓库根目录运行以下命令。需要离线缓存时在配置命令附加 `-DMAHO_DEPS_CACHE_DIR=<本机目录>`。

```powershell
foreach ($cfg in 'windows-development','windows-shipping') {
    cmake --preset $cfg
    cmake --build --preset $cfg
    ctest --preset $cfg --output-on-failure
    ctest --preset $cfg -V --repeat until-fail:5 -R '^(Integration\.(RHI.*|RenderFramework|Inspect)|Gameplay\.WorldBackends)$'
}
```
