# Phase 1 模块与服务

应用在需要模块时创建 `Maho::FModuleManager`。只使用 `MahoMain` 的应用不必创建管理器，Runtime 也不会自动加载插件。完整例子在 [Tests/Integration](../Tests/Integration/) 中。这里的两个插件仅供测试使用。

## 接入模块

1. 用 `maho_add_plugin(NAME MyPlugin SOURCES MyPlugin.cpp)` 声明目标。名称使用 C++ 标识符，依赖的公共接口头文件可以通过 `PRIVATE_DEPS` 传入。构建会生成 `MyPluginExport.h` 和 `MYPLUGIN_API`。
2. 模块实现继承 `Maho::IModule`，实现 `Startup`、`Shutdown`。在一个源文件的全局作用域调用 `MAHO_IMPLEMENT_MODULE(FMyPlugin, "MyPlugin", nullptr)`。最后一个参数也可以是具有静态存储期、以空指针结束的必需模块名称数组。数组引用的是描述符中的模块名。
3. 在宿主目标建好后调用一次 `maho_link_plugins(MyApp MyPlugin OtherPlugin)`，列出宿主需要的全部模块。生成的 `<MahoPlugins.h>` 仅由该宿主包含。桌面动态模式会将所选模块装入应用包，Windows 和 Linux 放在可执行文件旁，macOS 放在 `Contents/Frameworks`。
4. 宿主调用 `Manager.InstallBatch(Maho::Plugins, PluginDirectory)` 并检查返回值。动态模式传入指向已部署插件的绝对目录，静态模式忽略该参数。只加载应用信任的模块。同一个调用也可使用宿主另外提供的描述符列表。

| 构建方式 | 模块入口 | 宿主如何拿到入口 |
|---|---|---|
| `MAHO_MODULAR=ON` | 每个库导出 `MahoGetModuleDescriptor` | 构建依赖确保先生成库，由 Core 在指定目录加载并查找 |
| `MAHO_MODULAR=OFF` | 每个目标生成唯一符号 | 生成的清单直接引用工厂函数，链接时保留入口 |

模块和宿主应当使用同一份兼容的 C++ 工具链与运行库配置。描述符中的 ABI 版本用于拒绝已知不兼容的接口。服务的类型标识取自编译器的类型拼写，只在同一构建内使用。服务接口应来自共同的具名头文件，避免使用局部类或匿名命名空间中的类型。

## 生命周期和所有权

- 安装前检查版本、重复名称、缺失依赖及循环依赖。启动时先依赖后消费者，退出按相反顺序。一个批次中途失败，仅回滚本批已启动的模块。
- 宿主可以传入独立的 `FServiceRegistry`，并保证其寿命长于管理器。未传入时使用默认注册表。模块通过 `Context.Services.Register<接口>(对象指针)` 注册，用 `Find<接口>()` 查询。每个模块只可撤销自己的注册，查询返回借用指针。
- 注册表不接管服务对象。即使 `Startup` 返回失败，也会撤销该上下文的服务并由提供方销毁已创建的模块对象。只有成功启动过的模块会收到 `Shutdown`。模块内部应以 RAII 管理部分初始化的资源。
- 由宿主在一个线程中串行管理模块。生命周期回调中可以查询依赖，不应递归装卸。卸载前先停止提交新工作，等待异步访问结束。必要时使用 `SetQuiescenceFence` 注册宿主提供的等待回调，回调不得抛异常，且必须在最后一次卸载前保持有效。服务注册表的锁只保护索引，不会延长对象寿命。

## 验证

桌面构建启用 `BUILD_TESTING` 后，用 CTest 运行 `Integration.Modules`。两种链接方式使用相同的测试源码，检查逆序声明、依赖顺序、启动失败后服务撤销、可重试性、错误版本、重复模块、依赖缺失、依赖环及退出顺序。错误场景会刻意触发诊断输出，测试结论以返回码为准。

模块接口、依赖排序和服务查找沿用 Maho2 的设计，来源与许可见 [LICENSE.Maho2.txt](../LICENSE.Maho2.txt)。
