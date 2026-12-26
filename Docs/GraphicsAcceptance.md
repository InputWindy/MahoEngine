# Graphics 冻结与验收

本文记录上一轮冻结时的接口、测试和清单摘要。后续 PC GPU Driven 验证包含增量改动，文末摘要仅用于核对当时的版本。当前同步不代表该管线已完成验收。

UI 拆分后，[UIRenderFeature](../Plugins/Graphics/Features/UIRenderFeature/Public/UIRenderFeature/UIRenderFeature.h) 挂载在渲染框架中，只消费每张图显式提供的只读快照。逻辑侧可独立运行或挂载在 Gameplay 世界中。[接入与增量验收](UI.md)记录了新的构建方式和测试。下方清单保留原冻结版本的摘要。

## 基线和适用范围

冻结范围为 `Plugins/Graphics` 下的六个模块及其构建接入。冻结后允许修复缺陷、测试、验收和维护文档。新增功能、扩展接口或改变已有契约须由开发者明确解冻相应范围。[两套 PC 渲染样例](../Samples/GraphicsPC/README.md)是项目侧消费者，可独立扩展。Engine、Common、Window 和 Input 沿用此前的冻结基线。

| 模块 | 职责与边界 |
|---|---|
| [RHI](../Plugins/Graphics/RHI/README.md) | 提供设备、资源、物理管线、命令录制、队列与同步原语、呈现和完成进度。窗口由 HAL 和 Window 持有。RHI 不选择项目渲染管线。 |
| [RDG](../Plugins/Graphics/RDG/README.md) | 按图声明资源、Pass 和输出。只在执行时接入 TaskSystem。处理剔除、分配与复用、并行录制、跨图及队列同步和提交。附件声明决定布局，着色器与固定状态不重复填写目标格式或采样数。 |
| [ShaderCompiler](ShaderParameters.md) | 处理着色器编译、参数布局和绑定校验。当前默认实现以 GLSL 为输入，生成 SPIR-V。 |
| [Material](MaterialReliability.md) | 管理材质、继承、静态变体、动态参数表、缓存和管线。默认精确请求，允许使用旧管线或回退着色器时由调用方明确选择。 |
| [RenderFramework](../Plugins/Graphics/RenderFramework/Public/RenderFramework/RenderFramework.h) | 项目以模板策略选择服务和设备要求。框架管理初始化、挂接、参数快照、录制、提交检查和逆序清理。尺寸改变部分失败时禁止继续绘制，须重新通知全部 Feature。 |
| [UIRenderFeature](UI.md) | 只消费 UI 绘制包并声明绘制。交互、输入和布局留在 UI 侧。 |

## 复核与故障覆盖

- 首轮独立审查发现部分尺寸改变后仍能录制、启动失败遗留反射登记、参数缓冲描述需要调用方推算，以及高频参数修改时的重复计算。现在快照在同一锁内取得描述、句柄、常量和版本。不能安全撤销的启动回滚会阻止卸载，单独用进程验证。
- 第二轮检查材质实例、槽位复用和异常退出。验证预乘透明叠放、两槽覆盖、在途拆卸、过期句柄、纹理和材质表真实读回。普通参数写入按受影响字段和未覆盖的子树传播。逐槽独立保留脏块，批量刷新失败可重试。
- 第三轮加入多个主材质和重新排序的参考画面。静态开关、继承关系、源代码和参数布局的更改先准备后提交。故意在第二次或第四次模板回调中抛出分配异常，检查失败后旧状态可用、作业数正确、槽位可以复用。模板注销与编译回调串行，模块停止检查仍非阻塞。
- 第四轮对照预热、异步 PSO 投递和图形管线热替换。分别在构建预热批次和推进批次期间注入失败，验证进度可以结束、可重试、没有遗留在途请求。取用 GPU 计时的测试按图编号匹配，连续吞吐测试仅在批末显式检查提交。
- 更多回归见[底层图形验收](GraphicsReliability.md)、[着色器与附件](ShaderParameters.md)、[材质生命周期](../Tests/Integration/MaterialLifecycleTests.cpp)、[材质综合测试](../Tests/Integration/MaterialTests.cpp)和[框架故障测试](../Tests/Integration/RenderFrameworkFaultTests.cpp)。

## 2026-12-26 实测

Windows x64 的两套完整构建与回归各通过 103/103。随后将测试中的 Vulkan 同步验证开关改为本机验证层建议的 `VK_LAYER_VALIDATE_SYNC=1`，重新构建两套配置。Development 相关测试通过 19/19。Shipping 对下方命令指定的 9 项各连续执行 3 次，27/27 通过。独立 Development ASan 构建对 13 项各执行两次，26/26 通过，包括两条 PC 管线的标准和压力工况。对应日志未出现 Vulkan VUID 或 ASan 报错。刻意注入的失败按预期返回。

### 逐图测量

表内单位为毫秒，每格为 P50 / P95。取 Shipping 三次独立运行中各分位数的中位数。每轮预热 8 图，2D 采样 96 图，3D 采样 48 图。每张图在测量结束后检查 CPU 提交，GPU 通过下一次复用同槽时返回的时间戳独立测量。CPU 的 `RenderFrame` 包含图构建、执行入口与可能的槽复用等待。CPU 提交等待不等于 GPU 耗时。各列不能直接相加推算帧率。

| 4096 个实例 | CPU 参数修改 | CPU RenderFrame | CPU 提交等待 | GPU 单 Pass |
|---|---:|---:|---:|---:|
| 2D，32 批，全部改 Tint | 0.239 / 0.391 | 0.150 / 0.217 | 0.094 / 0.134 | 0.028 / 0.035 |
| 3D，1 批，每图交错改 256 项 | 0.054 / 0.076 | 0.123 / 0.155 | 0.079 / 0.101 | 0.078 / 0.080 |
| 3D，1 批，每图混合改 4096 项 | 0.374 / 0.587 | 0.087 / 0.119 | 0.075 / 0.115 | 0.078 / 0.080 |
| 3D，1 批，全部改 CustomData | 0.109 / 0.238 | 0.093 / 0.117 | 0.083 / 0.107 | 0.078 / 0.082 |

3D 混合编辑轮换底色与粗糙度、法线强度和纹理索引。48 个全量采样图共有 65536 次真实换图。稀疏修改涉及分散的物理区间，其录制时间不一定随修改数量等比下降。采样区间内检查不触发着色器重编、参数表扩容、额外阻塞上传或读回。2D 还断言每图两个临时缓冲均复用。3D 在采样外重排实例并重建参考画面，比较两个槽的全部 4096 个中心像素。

### 多主材质与持续提交

- 连续 64 张图全部改写 4096 个实例，批末一次显式 CPU 提交检查。2D 平均每图 0.427 ms。3D 的 16 个主材质使用 16 次实例化绘制，每图更改 4096 份 Tint，平均每图 0.266 ms。3D 共修改 262144 次，1024 次管线查询全部命中。两项时间包含参数编辑和可能的内部等待。2D 每图还重建精灵数据，3D 复用静态物体流。
- 对同一组 16 个程序另跑 48 张稳定画面，逐图检查提交并读取 GPU 计时。GPU 单 Pass 为 0.086 / 0.090 ms。组号映射用关闭光源后的独立发光值逐格校验。这个 GPU 数值与上面的连续 CPU 计时来自两次独立采样。
- 4096 次独立标量写入的 P50，顺序写由 2.539 ms 降至 0.198 ms，按步长 4051 打乱后由 3.378 ms 降至 0.195 ms。最终批量刷新分别为 0.018 和 0.016 ms。基线和优化后使用相同的实例数与编辑次序。这里没有图构建或绘制。
- 首次挂接、编译 16 个程序到首张图提交合计约 341 ms。更改 1 个和另外 15 个主材质源码，CPU 更新入口分别用时约 0.114 和 0.630 ms。包括旧图读回、异步编译、PSO 创建和反复送图，直到新版本提交的墙钟时间约为 23.6 和 334.6 ms。三轮中后一组每轮仍提交 1947 至 2007 张图。旧版和新版分别读回验证。需要即时显示新效果的项目仍应提前编译、预热并检查就绪状态。

## 验收边界

- 本轮实际运行 Windows x64，NVIDIA GeForce RTX 5070，Vulkan 1.3，默认 GLSL 与 SPIR-V 工具链。Development 为动态链接，Shipping 为静态链接。开发配置在相关 Vulkan 测试中启用同步验证。没有改动已冻结的 Engine、Common、Window 或 Input。
- 两套样例是 1024 × 1024 离屏目标、双槽、单采样。2D 验证同序合批和双图集透明混合。3D 的 4096 个材质实例对应 4097 个立方体，额外一个检查反向深度遮挡。32 张实际纹理包括颜色卡、法线、ORM 和 24 种图案。覆盖单主材质和 16 个独立表面程序，16 个程序共享参数布局，各有独立管线。
- 本轮没有测试 4096 个不同的着色器程序、任意材质组合或长时间运行数天的稳定性。3D 档位明确要求 Bindless。未做移动端、Linux 及 Apple 原生验收，也未验证其他图形 API。窗口呈现、设备实际掉电、游戏逻辑和资源流送不计入这两条离屏管线的耗时。设备故障测试采用注入。
- 故障注入和内存检查覆盖指定路径。MSVC AddressSanitizer 独立构建使用 `/fsanitize=address /Z7`，关闭泄漏检测。不能据此证明无竞态、无泄漏或全部内存耗尽场景都可恢复。

## 复测

在仓库根目录执行，启用外部提供方测试。基准比较应串行运行，避免同时构建或使用 GPU 做其他工作。

```powershell
foreach ($cfg in 'windows-development','windows-shipping') {
    cmake --preset $cfg
    cmake --build --preset $cfg --parallel 8
    ctest --preset $cfg --output-on-failure
}
ctest --preset windows-shipping -V --repeat until-fail:3 -R '^Integration[.](Material|PCCanvas[.]Stress|PCForward[.]Stress|ShaderParameters|UIRenderFeature|RenderFramework|RDGGraphStress|RDGQueueStress|RHILifetimeStress)$'
```

## 冻结清单摘要

`Plugins/Graphics/` 下 67 个文件，包括 Material 23、RDG 11、RenderFramework 5、RHI 18、ShaderCompiler 6、UIRenderFeature 3 和顶层 CMakeLists.txt。仅计算版本库纳入的文件及本轮新增源码，排除忽略的构建产物。将每个文本规范为 UTF-8 无 BOM 和 LF，按使用 `/` 的仓库相对路径逐字符升序排列。清单每行写文件的小写 SHA-256、两个空格、路径和 LF。清单的 SHA-256 为 `8dd9472e35773e7b4e00f8fcf3af289c1bd02f473b58953e93f91cc604cc5f4a`。
