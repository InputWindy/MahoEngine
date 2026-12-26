# 图形审查修复与验收

以 `4cf6453` 为对照。修改覆盖应用层 UI、图形插件、部署规则和测试。未解冻 Engine、Common、Window、Input。UI、绘制特性、材质、编译器和 RDG 等公共接口发生变化，需要一起重编提供方、宿主与消费者，禁止混用旧 DLL。

## 应用侧变化

| 职责 | 入口与约束 |
|---|---|
| 交互与绘制 | [UI 接入指南](UI.md) 说明输入发布、只读快照和贴图引用。逻辑更新一次，图形阶段可重复读同一个包。图形特性不再轮询鼠标或发业务事件。 |
| 功能组合 | [RenderFramework](../Plugins/Graphics/RenderFramework/Public/RenderFramework/RenderFramework.h) 按顺序值录制，按实际挂载历史倒序清理。延迟挂载、动态追加和初始化失败走同一套寿命规则。 |
| 材质 | [材质契约与实测](MaterialReliability.md) 覆盖开关版本、共享编译、精确管线、模板注销、参数扩容及缓存隔离。框架在特性声明前冻结槽对应的缓冲与常量，槽就绪时核对版本，旧录制不能写到新分配上。 |
| 编译 | [IShaderCompiler](../Plugins/Graphics/ShaderCompiler/Public/ShaderCompiler/IShaderCompiler.h) 明确目标为 Vulkan 1.1 和 SPIR-V 1.3。拒绝未知阶段，失败清空产物，诊断由调用方取得。禁止根据源码中的字符串自动换目标。缓存身份覆盖工具链、目标和选项。 |
| 图与后端 | RDG 的 `GetTextureDesc` 返回当前图拥有的描述值，不携带外部调试名指针。绘制根据实际附件配置管线。RHI 处理设备能力、命令校验、呈现撤销和资源回收，见 [RHI 回归](RHIReliability.md)。 |

### 清理和重试

- `WaitForSubmissions` 检查 CPU 录制和提交工作。设备故障一旦确认，本次设备寿命内会一直保留错误。之后即便 CPU 检查通过，也不能重新录制、懒挂载或正常拆下特性。
- 正常退出和初始化失败回滚都要先清空黑板，再按实际激活顺序逆序通知已挂载的特性。GPU 安全条件成立时调用 `OnDetach`。若无法确认 GPU 空闲则只调用 `OnDeviceFault`，特性释放 CPU 引用，设备负责最终回收仍在用的对象。借入设备只能由所有者重建。手动拆卸失败时仍须保活外部特性。
- 失败的 `OnAttach` 自行清理部分状态。`OnResize` 抛出后框架保留旧尺寸，允许用相同新尺寸重试。回调在驱动线程串行执行，不允许重入框架。详见[故障与借用测试](../Tests/Integration/RenderFrameworkFaultTests.cpp)和[裁剪、重试与 2,048 项逆序测试](../Tests/Integration/RenderFrameworkPrunedTests.cpp)。

## Windows x64 运行验证

Development 动态与 Shipping 静态各通过 93/93。下列筛选包含 24 项，每套配置连续执行三轮，合计 144 次通过。Development 重复测试日志中未发现 Vulkan 验证编号。测试包含故意注入的失败，判定以对应状态和内容断言为准。

```powershell
$cases = '^Integration\.(UI|UIInput|UIRenderFeature|Material|ShaderCompiler|RenderFramework.*|RHIValidation|RHIFailure\..+|RHIRDG|RHIStop|RHILifetimeStress|RDGQueueStress|RDGGraphStress)$'
foreach ($preset in 'windows-development','windows-shipping') {
    cmake --preset $preset
    cmake --build --preset $preset
    ctest --preset $preset --output-on-failure
    ctest --preset $preset --output-on-failure -R $cases --repeat until-fail:3
}
```

- **内存检查。** 将同一版源码复制到独立目录，Windows Development 追加 `"-DCMAKE_CXX_FLAGS=/EHsc /fsanitize=address"`。UI、UIInput、UIRenderFeature、Material、ShaderCompiler、RenderFramework 系列、RHIValidation 和 RHIFailure 系列共 19 项各运行两轮，38/38 通过。额外的中文字体扩容也通过。MSVC 提示部分目标没有调试信息，可能影响错误栈定位。ASan 检查主机侧内存，GPU 结果另由验证层与回读检查。
- **输入和绘制。** 测试覆盖同批快速点击、触摸取消、隐藏控件后的释放、焦点切换与过期字符、预编辑取消、提交后立即关闭输入法、历史溢出和跨图复用。2,000 个按钮中能点击末项。双槽复用同包 24 次，仅各槽首次上传。75,204 个顶点、112,806 个索引、2 次绘制，核对末端图像像素和 4 倍采样解析结果。
- **字体与原生会话。** 用本机中文字体额外运行两套 UIInput，1,200 个汉字触发 1,024 × 1,024 图集，旧页内容保持不变。另用 Windows 隐藏窗口和真实 Window 服务执行 3 轮文本会话，每轮 21 次活跃更新无会话错误。事件由测试注入，未验证人工候选词选择。未分发本机字体。
- **部署。** 临时 Windows Shipping 消费者执行安装，核对 `shaderc_shared.dll` 和 `LICENSE.imgui.txt`。从独立目录运行编译器测试，仅保留系统目录在 PATH 中，编译通过。非 Windows 应用仍需在自己的包内提供所选库、许可与字体。
- **跨平台。** Linux、Android 两版 NDK、macOS 和 iOS 交叉产物与工具链见[平台表](RHIReliability.md#交叉编译覆盖)。非 Windows 未做最终应用链接与真机测试，Apple 未使用原生 SDK。

## 本机耗时

以下各行测量不同阶段，不能相加当作帧时间。部分测试与其他构建并行，数字用于检查量级和回归，不作为性能门槛。

| 场景 | 原审查 | 本轮 |
|---|---:|---:|
| 输入发布与 2,000 个按钮更新，含只读几何包，未计 GPU | 未测 | Development 0.401 ms，Shipping 0.381 ms |
| 逐个更新 16,000 个实例的标量，Shipping | 223.309 ms | 11.382 ms |
| 已取得回退，前方排有 24 个双阶段冷编译，等待精确 PSO，Shipping | 4,332.846 ms | 1.202 ms |
| 工厂受控暂停 300 ms 时发起卸载，Development | 约 321 ms | 约 0.01 ms |
| 到期缓冲 8,192 项集中回收，Development | 14.97 至 22.92 ms | 0.774 ms |
| 24 个不同计算程序，驱动线程串行，Development | 1,781.125 ms | 50.810 ms |
| 同一批程序分 4 块，Development | 93.467 ms | 6.152 ms |

UI 测试在每个进程预热 10 次后采 120 次，表中取 3 轮中位数的中位数。Shipping 三轮 P95 为 0.465、0.555、0.504 ms，字形页无变化。新增字形和首次使用仍可能触发同步上传。材质首次回退也可能同步编译。卸载耗时只计发起请求，完整退出仍要等在途工作和旧借用释放。

默认实现由模块持有同一个编译器，调用时分别创建独立选项。[编译器测试](../Tests/Integration/ShaderCompilerTests.cpp) 使用 `ParallelFor` 分块。另复跑原审查程序，3 个进程各正反顺序执行 5 档，共 720 次编译，字节码跨轮差异和重复对均为零。表中按原口径取 6 批中位数。直接串行包含每进程首次编译，首次 81.3 至 90.4 ms，末次 18.6 至 20.4 ms。4 块数据是预热后结果。
