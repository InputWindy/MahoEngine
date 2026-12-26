# RHI 回归记录与图形插件跨平台验证

2026-12-26 对照 `4cf6453` 的独立审查复验。公共约定见 [RHI 使用说明](../Plugins/Graphics/RHI/README.md)。本轮未更改 RHI 的公共虚函数、模块依赖或引擎接口。

## Windows 运行验证

Windows x64 使用 RTX 5070 和 Vulkan 1.3。Development 动态与 Shipping 静态各通过 13 项 `Integration.RHI*`，用例包括 RHIRDG、RHIValidation、RHIStop、RHILifetimeStress 和 9 项 RHIFailure。Development 的 RHIValidation 开启 Khronos 同步验证，设备日志确认启用了独立计算队列和 Bindless。旧路径通过同一驱动的 CVar 强制选择，尚未覆盖实际的 Vulkan 1.1 或 1.2 驱动。

- [RHIValidation](../Tests/Integration/RHIValidationTests.cpp) 在动态渲染和缓存渲染通道两种路径分别录制。D32 与 D24S8 先写入 0.5，再跨列表采样、绑定只读深度附件并重复采样。片元输出和计算结果的 8 位读回为 127 或 128。支持 Bindless 时还用全局纹理表核对一次计算读回。
- 录制测试覆盖无效视口、纹理用途不符、只读清除、同缓冲与别名重叠、整数过滤和管线与附件采样数不一致。超出公共绑定上限的图形与计算管线创建失败，随后能创建有效管线。故障目标另以编译期断言验证模拟每阶段 4 个存储缓冲绑定上限，4 个可用、5 个被拒绝，单纹理布局可用。
- 窗口取图后申请销毁，等待观察到撤销，核对原槽和新槽都无法再取图。逐槽释放旧借用后完成窗口销毁。零尺寸暂停跨开帧保持，传入非零尺寸后恢复。设备关闭后帧槽和工作槽数归零。
- [故障回归](../Tests/Integration/RHIFailureTests.cpp) 在独立测试实现中模拟必需资源初始化失败、初始化途中异常和纹理视图创建后的分配异常。检查失败状态、重试、持有资源时的最后清理和验证错误计数。未模拟真实显卡掉线、驱动内存耗尽或整个进程分配失败。

已有 Windows 构建可分别运行下列命令复验。

```powershell
ctest --preset windows-development --output-on-failure -R "^Integration\.RHI"
ctest --preset windows-shipping --output-on-failure -R "^Integration\.RHI"
```

### 独立复现与性能

另用原审查的三个独立宿主加载本次 Development 动态库。两条渲染路径各有 4 项有效录制和 7 项预期拒绝的录制，22 项均无新增验证错误。独立计算到图形等待并复制共 256 轮，每轮核对 4,096 个 32 位值，零错误。零字节填充没有改变内容。128×128 RGBA8 的 1 倍与 4 倍采样估算分别为 65,536 和 262,144 字节。

下表列出已到期的同类放置缓冲集中回收耗时，单位为毫秒。关闭验证层，预热后交替测量 5 轮，取中位数。直接批量销毁列用于估计后端调用本身的成本。

| 缓冲数 | Flush | FlushAllAfterWaitIdle | DestroyResources |
|---:|---:|---:|---:|
| 512 | 0.0494 | 0.0392 | 0.0388 |
| 2,048 | 0.1555 | 0.1799 | 0.1295 |
| 8,192 | 0.7735 | 0.6886 | 0.5253 |

原审查两次测得 8,192 项 `Flush` 中位数分别为 22.9199 和 14.9702 毫秒。本轮 5 次范围为 0.6118 至 1.0976 毫秒，193,536 次缓冲创建与实际销毁相符，3 个堆均已释放。队列按一次完成快照稳定筛选，连续同类缓冲或纹理最多每 512 项交给后端一次。结果仅反映这种集中回收负载，实际帧耗时取决于资源分布、驱动和调度。

## 交叉编译覆盖

Windows 主机上按 Development、Shipping 两套宏分别验证 UI 7 个源文件、UIRenderFeature 1 个、Material 8 个、RDG 2 个、RHI 5 个、ShaderCompiler 1 个。每组共 24 个翻译单元，包含 UI 随附的 ImGui 实现。针对最后一次输入法和描述符检查调整复验了受影响目标。

| 目标 | 工具与配置 | 已核对产物 |
|---|---|---|
| Linux x86_64 | Zig 0.14.1，glibc 2.31，X11 头 | Development 生成 UI、UIRenderFeature、Material、RDG 动态库，RHI 与 ShaderCompiler 生成对象。Shipping 六项均生成静态归档。 |
| Android ARM64 | API 26，NDK 27.2.12479018 与 30.0.15729638 | 两套 NDK 各自使用匹配的 Clang 和 sysroot，两配置六项均生成静态归档。 |
| macOS ARM64 | 目标 macOS 13.0，Development 使用动态模块宏，Shipping 使用静态模块宏 | 两配置共 48 个 Mach-O 对象。 |
| iOS ARM64 | 目标 iOS 15.0，两配置均使用静态模块宏 | 两配置共 48 个 Mach-O 对象。 |

- Linux 和 Android 共检查 144 个 ELF 对象。缺少 Linux 目标 Vulkan 库和跨平台目标 shaderc 库，相关提供方以现有 Vulkan SDK 1.4.357.0 的可移植头编译。Android 的 RHI 由项目目标配置，找到 NDK 的目标 Vulkan 库。静态归档不验证最终应用能否解析所有外部符号。
- Apple 两项目标使用 Clang 交叉编译器、Zig 提供的 Darwin 头与 libc++，启用可用性检查和 Metal 表面宏。已检查 96 个 ARM64 Mach-O 对象。未使用 Xcode、Apple 原生 SDK 或 MoltenVK 运行环境。
- 默认 NDK 27 缺少 `std::format`，所测 Apple 旧部署版本也无法使用相关浮点转换。RHI 私有诊断使用标准流拼接并调用 `ILog::LogRaw`，Development 保留级别过滤，Shipping 不求值。使用项目原有 Log 接口和部署版本。
- 本次交叉检查没有最终应用链接、打包、窗口呈现或设备实测。Apple 离屏路径的扩展启用已编译，仍需在原生设备验证。
