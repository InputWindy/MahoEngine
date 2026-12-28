# ScriptFeature

新玩法入口见 [Lua 玩法开发](../../../../Docs/GameplayLua.md) 和 [荷灯夜渡](../../../../Samples/LuaGame/README.md)。
[FGameplayScripts](Public/ScriptFeature/GameplayScripts.h) 在世界装配时加载脚本，注册原生与动态 ECS 组件，并将每个脚本行为挂入既有框架。`Maho::GameplayScriptBindings` 和 `Maho::GameplayScriptUI` 可独立选用。下文说明原有的轻量实体脚本工厂。

`Maho::ScriptComponent` 定义脚本资产标识、实例初值、启用开关和结果。`Maho::ScriptFeature` 使用公共的 [IScriptRuntime 和 IScriptVM](Public/Backend/Script/IScript.h)。应用链接 Feature，并在 `maho_link_plugins` 中声明 `ECS Script`。工具可单独链接 `Maho::Script`、装配 `Script` 并使用 VM。构建时用 `OVERRIDES Script=<目标>` 选择后端。

默认后端 [MahoScriptLua54](Private/Lua54/Lua54ScriptModule.cpp) 私有链接随仓库提供的 [Lua 5.4.7](Private/ThirdParty/lua/)，保留 [MIT 许可](Private/ThirdParty/LICENSE.lua.txt)。只选择其他脚本实现时无需编译 Lua，工具仍通过相同的脚本接口创建 VM。本地改动仅在 Windows 默认搜索路径中复用 Lua 的可执行目录和目录分隔符宏，保留本项目使用的默认路径。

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
