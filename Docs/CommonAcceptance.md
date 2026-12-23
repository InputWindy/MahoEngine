# Common 冻结验收 · 2026-12-24

## 范围

冻结 [Plugins/Common](../Plugins/Common/README.md) 中的八个插件，覆盖公共接口、默认实现、依赖与构建接入。Engine 继续沿用 [Phase 2.2 冻结基线](EngineAcceptance.md)。功能变更按 [AGENTS.md](../AGENTS.md) 办理。

| 模块 | 已验收行为 | 契约测试 |
|---|---|---|
| Log | 级别、近期记录、输出与退出清理 | [Log](../Tests/Integration/LogTests.cpp)、[EngineAsync](../Tests/Integration/EngineAsyncTests.cpp) |
| Paths、Config | 路径别名、配置查找与覆盖、控制台变量、借用期间卸载 | [PathsConfig](../Tests/Integration/PathsConfigTests.cpp) |
| VFS | 挂载、读写、建包、可选依赖缺失时的行为 | [VFS](../Tests/Integration/VFSTests.cpp)、[Integration](../Tests/Integration/IntegrationTests.cpp) |
| Name | 字符串驻留、视图稳定性、独立字符串、实例重建 | [Name](../Tests/Integration/NameTests.cpp) |
| Reflect | 字段布局、数组访问、重复登记、撤销与启动失败回滚 | [Reflect](../Tests/Integration/ReflectTests.cpp) |
| Archive | MARC v1 样本、JSON、版本差异、截断及异常输入 | [Archive](../Tests/Integration/ArchiveTests.cpp) |
| Transaction | 嵌套、撤销重做、反射快照、可选服务、停止与回滚时释放捕获 | [Transaction](../Tests/Integration/TransactionTests.cpp) |

[Common.Schema](../Tests/Integration/SchemaTests.cpp) 通过应用入口装载[登记类型的测试插件](../Tests/Integration/SchemaProvider.cpp)，验证并发名称驻留与反射查询、跨模块数组访问、JSON 读写和二进制快照回放。Windows Development 核对了新增四个插件、测试提供方和宿主的导入表，未发现对其他插件具体实现的直接链接。

## 适用边界

- Diag、FileWatch 未纳入本次冻结。单目录监听沿用 [Core HAL](HAL.md#文件变化监听)，只观察直接子项，重命名拆为删除与新增。
- 名称编号只在当前名称池有效。反射描述符的数组操作依赖登记模块的代码，使用方须同时保证登记模块存活。撤销登记前需结束相关访问。
- Archive 原地读入，失败时可能已更新部分字段。事务历史中的目标必须保持地址有效，清理历史后才能释放对象、类型登记和相关模块。停止时剩余捕获在宿主线程销毁。

## 验收结果

| 环境 | Development | Shipping |
|---|---|---|
| Windows x64，默认内存后端 | 动态链接，CTest 33/33 | 静态链接，CTest 33/33 |
| Windows x64，9 项 Common 测试 | 每项连续通过 20 次 | 每项连续通过 20 次 |
| Windows x64，AddressSanitizer 隔离构建，9 项 Common 测试 | 每项连续通过 5 次 | 未运行 |
| Linux x64，八个插件与九项 Common 测试目标 | 交叉编译、链接通过 | 交叉编译、链接通过 |
| Android ARM64，API 26，八个插件 | 静态库交叉构建通过 | 静态库交叉构建通过 |

Linux 和 Android 未运行产物。macOS 和 iOS 原生验收待具备 Mac 和 Xcode 后进行。Windows 全量命令见 [Common 回归](../Plugins/Common/README.md#windows-回归)。重复测试在对应的 CTest 命令后追加 `-R '^Common\.' --repeat until-fail:20`。

## 基线核对

清单覆盖 `Plugins/Common/` 下的 29 个文件，含目录说明和构建文件。文本统一为 UTF-8 无 BOM 和 LF，按使用 `/` 的仓库相对路径逐字符升序排列。每行写文件的小写 SHA-256、两个空格、路径和 LF。清单 SHA-256 为 `58124ebd033fcc32503fb27e4157fcf7c650acea41a51e7621ae60d19d6ca429`。按同样方式复核的 104 个 Engine 文件与原冻结记录一致。
