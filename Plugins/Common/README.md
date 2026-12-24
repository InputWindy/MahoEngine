# Common 应用基础插件

**2026-12-24 功能冻结。** 下表列出已冻结的八个逻辑模块。冻结期间允许验收、测试、缺陷修复和文档维护。新增能力须先明确解冻相应范围，详见[项目准则](../../AGENTS.md)和[验收记录](../../Docs/CommonAcceptance.md)。另有纯头文件数学契约插件 [Math](Math/CMakeLists.txt)（`Maho::Math`，零依赖、未纳入该次八模块冻结清单）一并归入本目录。

按需选用，零插件应用仍可直接进入 `MahoMain`。八个插件移植自 [Maho2 的固定版本](https://github.com/InputWindy/Maho2/tree/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Common)，保留 [MIT 许可](../../LICENSE.Maho2.txt)。接入时遵守 [Maho 的装卸与借用协议](../../Docs/Modules.md)。

| 逻辑模块 | 公共接口目标 | 默认实现 | 必需模块 | 可选服务 |
|---|---|---|---|---|
| Log | `Maho::Log` | `MahoLog` | 无 | Runtime 提供日志专用线程 |
| Paths | `Maho::Paths` | `MahoPaths` | 无 | 无 |
| Config | `Maho::Config` | `MahoConfig` | Paths | VFS 提供虚拟路径读取 |
| VFS | `Maho::VFS` | `MahoVFS` | 无 | Log 提供诊断 |
| Name | `Maho::Name` | `MahoName` | 无 | 无 |
| Reflect | `Maho::Reflect` | `MahoReflect` | Log | 无 |
| Archive | `Maho::Archive` | `MahoArchive` | Reflect、Log | 无 |
| Transaction | `Maho::Transaction` | `MahoTransaction` | Log | 反射快照需要 Archive 和 Reflect |

单目录文件变化监听可直接使用 [Core HAL 的 FDirectoryWatcher](../../Docs/HAL.md#文件变化监听)。由一个线程调用 `Poll`，范围为目录的直接子项，重命名按删除和新增报告。出现 `Rescan` 时，调用方需要重新枚举目录。

## 宿主接入

宿主只需链接自己使用的公共接口。每个宿主调用一次 `maho_link_plugins`，明确列出所选模块及其必需依赖。仅用日志时可直接采用以下写法。

```cmake
maho_add_application(NAME MyApp SOURCES Main.cpp)
target_link_libraries(MyApp PRIVATE Maho::Log)
maho_link_plugins(MyApp Log)
```

若同时使用路径、配置、日志和虚拟文件系统，将后两行换成下面的配置。

```cmake
target_link_libraries(MyApp PRIVATE Maho::Log Maho::Paths Maho::Config Maho::VFS)
maho_link_plugins(MyApp Log Paths Config VFS)
```

若编辑器需要驻留名称、保存反射对象、撤销和重做，使用以下清单。只记录普通命令时可缩减到 `maho_link_plugins(MyApp Transaction Log)`。Transaction 的公共头引用 Archive 与 Reflect 的接口，链接这些接口不会自动装载相应模块。

```cmake
target_link_libraries(MyApp PRIVATE Maho::Name Maho::Reflect Maho::Archive Maho::Transaction)
maho_link_plugins(MyApp Name Reflect Archive Transaction Log)
```

`FEngineBase` 在项目启动前安装构建清单，退出时按依赖逆序卸载。项目可用 `OVERRIDES Log=ProjectLog` 等选项在构建时替换实现。[四插件联调测试](../../Tests/Integration/IntegrationTests.cpp) 使用独立的 Core 宿主，直接验证装卸和服务借用。

查询函数返回可移动的借用凭证，默认查询全局注册表。模块应传入自己的 `Context.Services`，例如 `if (auto log = Maho::GetLog(Context.Services))`。每次使用前判空，卸载前归还相关凭证。

## 插件约定

### [Log](Log/Public/Log/ILog.h)

- 支持 Trace、Debug、Info、Warn、Error、Critical 六级日志，默认 Info。按序号查询最近 2048 条记录。时间戳使用 UTC。
- Development 的 Log 持有 `FThreadedServer Writer{"Log"}`。调用 `Initialize()` 时由 `FEngineBase` 的线程池分配专用线程，`Invoke` 打开日志文件，后续记录按投递顺序输出。仅使用 Core、未提供 `IAsyncRuntime` 的独立宿主同步写入。可选 stdout、stderr 或不镜像。启动前设置非空且非 `0` 的 `MAHO_LOG_STDERR` 可让首条日志就走 stderr。控制台输出 UTF-8 字节，不直接修改 Windows 代码页或控制台模式。
- 桌面使用启动时工作目录下的 `Saved/Logs/Maho.log`，移动端使用 HAL 返回的 `Data` 应用目录下的 `Logs/Maho.log`。Log 独立于 Paths，修改路径别名不改变已选定的文件。按 5 MiB 轮转，最多保留三份备份。无法打开文件时仍可使用近期记录和控制台。
- `Flush()` 等待此前接收的日志完成输出。停止时不接收新记录，排空队列后才确认就绪。旧凭证仍可读取已有记录。需要转发 Core 诊断时，使用默认注册表的常驻宿主可显式调用 `Maho::SetErrorSink(&Maho::ForwardCoreErrorToLog)`。宿主负责撤销，不将可卸载插件函数注册为常驻回调。
- 与 Maho2 一样，Shipping 关闭格式化日志和控制台、文件输出。日志宏不求值，显式 `LogRaw` 仍可写入近期记录。支持 `std::format` 的工具链可使用格式字符串和参数，其他工具链可使用纯文本或 `LogRaw`。

### [Paths](Paths/Public/Paths/IPaths.h)

内置 `Bin`、`Project`、`Saved`、`Config` 四个根。桌面的 Saved 和 Config 默认位于可执行文件目录下，Project 为初始化时的工作目录。移动端的 Saved 和 Config 使用应用沙箱。项目可用 `SetRoot` 覆盖。解析支持 `Alias/path` 与 `Alias:path`，只进行词法规范化，不创建目录，也不做访问隔离。

### [Config](Config/Public/Config/IConfig.h)

通过 Paths 先查找 `Config/DefaultEngine.ini`，缺失时查找 `Project/Config/DefaultEngine.ini`。支持文本和物理文件合并、类型化读取、控制台变量及 `[ConsoleVariables]` 覆盖。具体变量由消费者注册。Shipping 只接收带 `ECVarFlags::Shipping` 的注册。变量指针和元数据视图仅在注册表借用期内有效。

有 VFS 时，显式 `LoadFile` 对以 `/` 开头的名字优先使用虚拟路径，读取失败直接返回失败。启动时的默认配置始终走物理路径。

### [VFS](VFS/Public/VFS/IVFS.h)

支持物理目录、内存、文件或内存中的 `.mpak` v1 以及外部后端。优先级高者优先，同级后挂载者优先。支持按范围读取、合并枚举和建包。完整读取时校验条目，范围读取不校验整个条目。物理挂载只使用可信根目录。五端原生安装包内的资源读取仍缺少统一公共接口。

卸载外部后端所属的模块前，须撤销挂载并等待在途操作、快照和删除器全部结束。停止 VFS 后已有凭证仍可读取或撤销挂载，不能新挂载、写入、删除或建包。

### [Name](Name/Public/Name/IName.h)

`MakeName("Player")` 按字节驻留字符串，空串得到 `KNameNone`。并发调用同一名称得到相同的 `FName`，可直接比较或作为哈希表键。编号仅在同一名称池实例内有效，存档应保存字符串。持有 `GetNamePool()` 凭证时可用 `Resolve` 读取稳定视图。要在归还凭证后保留文本，使用返回独立字符串的 `NameToString`。

### [Reflect](Reflect/Public/Reflect/IReflect.h)

通过 `TReflectTypeBuilder<T>` 描述类型名、版本、成员和字段元数据，使用 `Register(*registry)` 登记。跨模块类型标识复用 Runtime 的 `TypeToken<T>()`，类型名和字段名用于存档。相同标识或名称的重复登记会失败。查询返回描述符副本。停止后已有借用可查询或撤销登记。

数组访问函数位于生成描述符的模块。查询、编解码、释放副本期间，调用方须用模块依赖或额外的提供方借用保护该模块。登记方要在卸载前等所有使用结束并撤销登记，启动失败也要覆盖。参见 [登记方](../../Tests/Integration/SchemaProvider.cpp) 与 [宿主](../../Tests/Integration/SchemaTests.cpp)。

### [Archive](Archive/Public/Archive/IArchive.h)

`GetArchiveService()` 提供 MARC v1 二进制和 UTF-8 JSON 两种格式。二进制类型名和 JSON 中显式提供的 `$type` 必须匹配。类型名保持稳定时可按字段名跨版本读取，未知字段跳过，缺失字段保持目标原值，`bTransient` 字段不参与读写。JSON 的 `$` 前缀留给元数据。

调用方持有服务凭证，确保所有相关类型及数组访问函数在操作期间有效。在不同的对象和缓冲区上可并发调用。检查返回的 `FArchiveResult::bSucceeded`。反序列化直接更新目标，失败时先前字段可能已经写入。需要整体成功才生效时，先解码到临时对象。

### [Transaction](Transaction/Public/Transaction/ITransaction.h)

单个写入线程负责编辑和撤销重做。可并发查询历史摘要。普通 `RecordAction` 同时提供执行和撤销函数，默认编辑已执行，传入 `true` 时立即执行。嵌套 `FScopedTransaction` 提交时合入外层，未提交就离开作用域会取消该层。默认保留 128 条撤销历史，`SetMaxHistory(0)` 取消限制。

反射编辑先用 `CaptureReflectedBefore` 取快照，修改后用 `RecordReflectedChange` 记录。服务按需借用 Archive 和 Reflect。历史条目引用原对象，调用方须保持其地址、类型登记和回调所属模块有效。退出前先结束作用域，等待回放结束，调用 `ClearHistory`，再释放对象和撤销登记。停止时拒绝新编辑，待在途操作完成后销毁历史和捕获，不执行用户的撤销函数。回调不得重入写操作，捕获的移动和析构不得抛异常或阻塞。

## Windows 回归

```powershell
cmake --preset windows-development
cmake --build --preset windows-development
ctest --preset windows-development --output-on-failure
cmake --preset windows-shipping
cmake --build --preset windows-shipping
ctest --preset windows-shipping --output-on-failure
```

仅运行插件测试时，在对应的 CTest 命令后追加 `-R '^Common\.'`。`Common.Schema` 通过真实应用入口验证跨模块数组访问、并发名称驻留与反射查询、JSON 读写和二进制快照撤销重做。
