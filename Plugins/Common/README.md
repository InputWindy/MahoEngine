# Common 应用基础插件

按需选用，零插件应用仍可直接进入 `MahoMain`。四个插件移植自 [Maho2 的固定版本](https://github.com/InputWindy/Maho2/tree/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Common)，保留 [MIT 许可](../../LICENSE.Maho2.txt)。接入时遵守 [Maho 的装卸与借用协议](../../Docs/Modules.md)。

| 逻辑模块 | 公共接口目标 | 默认实现 | 必需模块 | 可选服务 |
|---|---|---|---|---|
| Log | `Maho::Log` | `MahoLog` | 无 | Runtime 提供日志专用线程 |
| Paths | `Maho::Paths` | `MahoPaths` | 无 | 无 |
| Config | `Maho::Config` | `MahoConfig` | Paths | VFS 提供虚拟路径读取 |
| VFS | `Maho::VFS` | `MahoVFS` | 无 | Log 提供诊断 |

## 宿主接入

宿主只需链接自己使用的公共接口。每个宿主调用一次 `maho_link_plugins`，明确列出所选模块及其必需依赖。仅用日志时可直接采用以下写法。

```cmake
maho_add_application(NAME MyApp SOURCES Main.cpp)
target_link_libraries(MyApp PRIVATE Maho::Log)
maho_link_plugins(MyApp Log)
```

若同时使用四个插件，将后两行换成下面的配置。

```cmake
target_link_libraries(MyApp PRIVATE Maho::Log Maho::Paths Maho::Config Maho::VFS)
maho_link_plugins(MyApp Log Paths Config VFS)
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

## Windows 回归

```powershell
cmake --preset windows-development
cmake --build --preset windows-development
ctest --preset windows-development --output-on-failure
cmake --preset windows-shipping
cmake --build --preset windows-shipping
ctest --preset windows-shipping --output-on-failure
```

仅运行四项插件测试时，在对应的 CTest 命令后追加 `-R '^Common\.'`。
