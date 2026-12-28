# 按目标裁剪玩法代码

[GameplayRoles.cmake](../../../Plugins/Gameplay/Features/ScriptFeature/GameplayRoles.cmake) 为应用目标选择 C++ 源文件和 Lua 模块。下列用例与[测试接线](../ReplicationRoleTests.cmake)使用同一组输入。项目将声明、权限和报文契约放在共享文件中，分别把服务端裁决与客户端表现放在两组私有文件中。

```cmake
foreach(role IN ITEMS GameServer GameClient GameHost)
    maho_add_application(NAME ${role} SOURCES RoleApp.cpp)
    target_link_libraries(${role} PRIVATE Maho::ReplicationFeature)
    maho_gameplay_role(${role} ROLE ${role}
        SHARED_SOURCES Shared.cpp
        SERVER_SOURCES Server.cpp
        CLIENT_SOURCES Client.cpp
        SHARED_LUA Game.Shared=Shared.lua
        SERVER_LUA Game.Server=Server.lua
        CLIENT_LUA Game.Client=Client.lua)
    maho_link_plugins(${role} ECS Replication Script Log VFS Reflect)
endforeach()
```

| ROLE | MAHO_GAME_SERVER | MAHO_GAME_CLIENT | 选入的文件 |
|---|---|---|---|
| GameServer | 1 | 0 | 共享、服务端 |
| GameClient | 0 | 1 | 共享、客户端 |
| GameHost | 1 | 1 | 共享、服务端、客户端 |

每个目标只调用一次。文件名相对于调用处，可以使用绝对路径。未选端的文件可以不在工作副本中。每份文件只列入一个分组。C++ 入口使用表中的两个宏引用该目标具备的函数，私有源文件只交给 `maho_gameplay_role`。纯 C++ 用法可以省略全部 Lua 清单和 Script 相关插件，无需生成脚本入口。

Lua 条目采用 `模块名=路径.lua`。逻辑名用标识符或点分隔的标识符，必须唯一。选中的源码直接编入对应目标，保留原始字节。修改 Lua 文件会触发 CMake 重新配置。对每个世界，使用模型的 `Role()` 从目标私有的 `MahoGameplayScripts.h` 取得入口和加载器。示例中 `Model` 的寿命覆盖脚本和世界。

```cpp
auto Program = Maho::Gameplay::GameplayProgram(Model.Role());
if (!Program) return false;
Maho::FGameplayScripts Scripts({.SourceLoader=std::move(Program->SourceLoader)});
// 在此注册该端需要的原生组件和能力。
if (!Scripts.BindReplication(Model) ||
    !Scripts.Load(Maho::GetServiceRegistry(), Program->Entry)) return false;
```

入口依次 `require` 共享模块和本端模块。每个世界的加载器只接受本端清单，未知模块明确报错，避免回退到 VFS。双端宿主可以选择任意一端，或像 [RoleApp.cpp](RoleApp.cpp) 一样同时保留两个独立世界。示例先核对双方协议版本，随后从服务端发送生命值 77，由客户端发出伤害为 9 的命令，并验证裁决后复制结果为 68。

裁剪边界是项目交给清单的文件。共享模块的顶层代码会在两端运行。`M.Execution` 控制回调执行。项目应避免在共享源码内嵌私有实现、在其他构建步骤再次链接私有目标，或把私有脚本目录作为全量资产打包。双端宿主含有两端代码，只分发给可以持有两端实现的用户。

## 验证

默认测试构建启用 `MAHO_TEST_EXTERNAL_PROVIDERS` 时运行三个应用。每个角色分别检查目标源清单、链接器符号表、二进制中实际的 C++ 和 Lua 字节标记，以及运行时的加载范围。独立配置测试还覆盖重复分组、错误角色、重复模块、遗漏选中文件和仅保留一端源码的场景。

```powershell
cmake --build --preset windows-development --target MahoRoleGameServer MahoRoleGameClient MahoRoleGameHost
ctest --preset windows-development -R '^Gameplay\.Replication\.Roles\.' --output-on-failure
```

将预设改为 `windows-shipping` 可以复验静态链接。
