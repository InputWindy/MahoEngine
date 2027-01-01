# ScriptFeature

新玩法入口见 [Lua 玩法开发](../../../../Docs/GameplayLua.md) 和脚本集成测试。
[FGameplayScripts](Public/ScriptFeature/GameplayScripts.h) 在世界装配时加载脚本，注册原生与动态 ECS 组件，并将每个脚本行为挂入既有框架。`Maho::GameplayScriptBindings` 和 `Maho::GameplayScriptUI` 可独立选用。

## Lua 玩法与网络复制

单机脚本无需装配 Replication。联机宿主另选 `Maho::ReplicationFeature` 和 `Replication` 模块。为每个世界依次构造 `FReplicationModel`、`FGameplayScripts` 和 Gameplay 框架，将同一个模型交给 `FReplicationFeature` 和 `Scripts.BindReplication(Model)`。在 `Load` 前注册原生组件和能力。`Load` 把 Lua 声明加入模型并封存协议。使用 `Model.Schema().Version()` 建立双方一致的作用域。加载失败时丢弃本次模型与脚本，正常退出时先关闭世界。完整宿主和双向原生互操作见[复制测试](../../../../Tests/Integration/ReplicationLuaTests.cpp)。

- `M.Replication` 选择组件的字段和接收者。可以在同一个组件内分别声明 `Relevant`、`Owner`、`NonOwnerRelevant` 域。订阅端可以写本地字段。已加入任一投影的字段由权威端发布。订阅端不能销毁副本或增删副本上的复制组件。
- `M.Execution.Authority` 的行为可用 `ctx:Spawn{[M.NativeComponent("Replication")]={Controller=21},[Actor]={}}` 创建对象。身份组件的创建权限仍需 `Structural=true` 和两个组件的 `Write`。对象号由模型分配。读取 `Object`、`Controller` 和 `AuthorityEpoch` 得到 16 位十六进制字符串。`ctx:Resolve(object)` 查询当前活动实体，找不到时返回 nil。`ctx:Get(entity, component)` 只接受本次查询、解析、命令或通知已经观察到的实体，缺少组件时返回 nil。
- `M.Execution.Client` 的行为通过 `Access.Commands={Attack}` 声明提交权。用 `ctx:IsOwner(entity)` 检查控制权，再调用 `ctx:Submit(Attack,entity,{Amount=7})`。参数在提交时复制，随当前回调的有序动作交给发件箱。实际裁决结果由确认后的 `OnDecision(ctx,decision)` 提供，包含 `Sequence` 和 `Accepted`。
- 权威行为以 `Handles={Attack}` 和 `OnCommand(ctx,cmd)` 处理命令。读取 `cmd.Entity`、`Name`、`Data`、`Sender`、`Sequence` 和 `Step`。后三项在有符号整数范围内是 Lua 整数，超出范围时使用 16 位十六进制字符串。只允许普通查询和字段补丁。不要推进增量游标、写输出、排入结构动作和外部命令，或把待裁决的业务状态写进 Lua 闭包。返回 `M.Decision.Accept` 后模型统一提交补丁。`Reject`、`Defer` 和异常都会丢弃补丁，延期的命令可以再次裁决。脚本错误可通过 `Scripts.Error()` 查看。
- 订阅行为用 `Observe={{Component=Actor, Fields={"HP"}, Source=M.ChangeSource.Replication}}` 选择字段，同时声明该组件的读或写权限。宿主在已完成的世界同步点调用 `Dispatch`，触发 `OnChanged(ctx,entity,change)` 和命令结果通知。`change.Old` 与 `change.New` 只包含选择的字段，`change.Initial` 标识首次安装。
- 订阅端脚本和复制模型访问同一个原生组件时共用同一份 `FGameplaySchema`。原生操作通过 `FGameplayCapability::TargetWrites` 列出目标实体上可能写入的可复制字段。框架在发布补丁前和执行操作前检查写权。例如 `Navigation.SetGoal` 会同时写入三个坐标和请求号，这四个字段中的任一项由服务器发布时都会拒绝整个操作。只同步区域掩码时仍可在本地设置目标。其他实体的写入由原生操作自行通过模型的 `CanWrite` 或 `Write` 检查。

## 轻量实体脚本工厂

`Maho::ScriptComponent` 定义脚本资产标识、实例初值、启用开关和结果。`Maho::ScriptFeature` 使用公共的 [IScriptRuntime 和 IScriptVM](Public/Backend/Script/IScript.h)。应用链接 Feature，并在 `maho_link_plugins` 中声明 `ECS Script`。工具可单独链接 `Maho::Script`、装配 `Script` 并使用 VM。构建时用 `OVERRIDES Script=<目标>` 选择后端。

默认后端 [MahoScriptLua54](Private/Lua54/Lua54ScriptModule.cpp) 私有链接随仓库提供的 [Lua 5.4.7](Private/ThirdParty/lua/)，保留 [MIT 许可](Private/ThirdParty/LICENSE.lua.txt)。只选择其他脚本实现时无需编译 Lua，工具仍通过相同的脚本接口创建 VM。本地改动仅在 Windows 默认搜索路径中复用 Lua 的可执行目录和目录分隔符宏，保留本项目使用的默认路径。

## 开发时重载 Lua 模块

默认 Lua 5.4 后端支持在持有 VM 的驱动线程上调用 `IScriptVM::ReloadModule(name)`。在两次脚本调用之间执行，并检查返回的 `TScriptResult`。同一个名字在不同 VM 中有独立缓存。成功后，这个 VM 后续的 `require(name)` 使用新导出。已经保存的局部引用和闭包仍指向原对象，项目需要自行决定何时重新取用。

如果查找、编译、执行或指令预算检查失败，后端恢复该名字之前的缓存值，保留原表和闭包身份。首次重载失败时会清掉候选代码提前登记的半成品。`SourceLoader` 抛出的异常也会转为脚本加载错误。失败后可继续使用旧模块，或修复来源后再次调用重载。内存已耗尽且恢复缓存本身也失败时，调用返回恢复错误，应重建 VM。

恢复范围仅限该模块的缓存条目。候选脚本对其他模块、旧表内容、全局变量、宿主或外部设备的写入不会撤销。建议在局部构造新导出，初始化完成后再返回。此能力面向直接使用 VM 的开发工具。`FGameplayScripts::Load` 仍只执行一次，已封存的组件声明、挂载的世界和失败后的恢复继续遵循[玩法脚本生命周期](../../../../Docs/GameplayLua.md)。

模块名须非空且不含 NUL。降低运行中 VM 的内存上限不会主动释放存量对象。即使模块已缓存，传入长名字也可能需要 Lua 分配内存。若名字、候选源码或路径在加载时超限，`LoadModule` 或 `ReloadModule` 返回 `MemoryLimitExceeded`。先恢复额度，再核对旧导出或重试。加载器自己的 C++ 字符串不计入 Lua 堆占用。

`Integration.Script` 用共享源码加载器和两个 VM 验证首次失败、语法错误、运行中断、加载器异常、指令超限、旧闭包计数延续、成功重试及跨 VM 隔离。另用独立 VM 检查长模块名在调用搜索器前超限。对同一条 256 KiB 的测试路径，分别留出 64 KiB 和 384 KiB 的 Lua 内存额度，以峰值区分编译块名和返回路径时的两次失败。每次恢复额度后核对旧缓存，最后换回短路径重试。

脚本执行结束后，仍需把结果交给宿主。函数和带元表的对象会占用 Lua 注册表中的引用。映射键的字符串转换也可能执行脚本。`ReloadModule` 在这一步成功前保留旧导出。转换失败时撤销本轮尚未交付的句柄，并尝试恢复旧模块。普通 `LoadModule` 沿用 Lua 的缓存规则，已加载的模块仍可留在缓存中。向大量实体分发同一行为时，建议传一次函数引用，由项目复用并最终释放。

[脚本回归](../../../../Tests/Integration/ScriptTests.cpp)预先建好 32,768 项函数与对象的混合数组，再将剩余空间限制为 64 KiB，分别从缓存和重载路径交付。失败后解除脚本引用，强制回收并确认两种弱引用都已清空。另检查键转换报错、指令超额、原有句柄可用及再次热更成功。

## 世界与实例

每个世界挂接一个 `FScriptFeature`，在驱动线程创建独立 VM。所有脚本操作和卸载均在这个线程执行。运行时服务借用覆盖 VM 的完整寿命。构造参数可指定每次调用的指令预算，零表示不限制。后端必须支持源码执行及函数引用。有指令预算时还需支持 `InstructionLimit`，否则挂接失败。

挂接成功后，在驱动线程用 `RegisterSource(Guid, Source)` 注册源码并检查结果。一个资产键在当前世界只执行一次源码以获得工厂函数。给实体添加 `FScriptComponent{Guid}` 后，首个活动 Tick 用实体索引、世代和初值调用工厂。默认 Lua 后端可用以下示例。

```lua
return function(index, generation, initial)
    local value = initial
    return function(deltaSeconds, stopping)
        if stopping then return end
        value = value + deltaSeconds
        return value
    end
end
```

每个活动实例在普通 Tick 接收增量秒数和 `false`，即使时间增量为零也会执行。只有 ScriptFeature 写入 `Value`。初次执行或重启后以 `InitialValue` 为起点，后续沿用上一次结果。返回有限数值会替换该值，空值保留它。脚本句柄和 VM 引用始终由 Feature 保管。

## 重启、错误和退出

- 在相关 ECS 写入完成后，以 Tick 边界的实体世代和最终配置为准。修改 `Script`、`InitialValue` 或递增 `Revision` 会重启实例。两个 Tick 之间删除再装回相同配置会保留闭包。失活、移除或销毁在 Tick 被观察到后会停止实例。
- 多次修改 `Revision` 只核对最终值，最多重启一次。必须逐次处理的动作要保留有序输入，不能从修订号差值还原。结果按成功调用逐项发布。后续脚本或其他 Feature 失败时，已写入的值、闭包变化和外部副作用均不会自动撤销。失败锁定期间不重新执行 Tick，退出仍按实例调用停止逻辑。
- 停止时调用一次 `callback(0, true)`，忽略并释放返回结果。即使停止回调报错，也会释放函数引用。`UnregisterSource` 在释放工厂前停止相关实例。再次 Tick 前应撤销对应组件或注册新的源码。
- 注册失败返回 `false`。运行时缺少工厂、脚本执行失败或结果类型错误会让当前世界 Tick 失败。用 `GetLastError()` 检查脚本错误码。世界退出或启动回滚时依次停止实例、释放工厂、销毁 VM、归还运行时借用。

`Gameplay.MediaFeatures` 使用多世界、失败回滚、指令预算、非法返回值、停止异常和异步 ECS 写入验证契约。测试同时输出 256 个音频和脚本实体在活动与分区失活状态下的平均 Tick 微秒数，统计不包含设备回调和实际混音。
