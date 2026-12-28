# 实体引用与子对象复制

武器可以指向一个瞄准目标，也可以挂在角色身上。目标离开视野时保留武器并清空瞄准字段。所属角色离开时，武器副本也随之撤销。两种关系都使用本地 `FEntity` 字段，通过[复制契约](ReplicationSchema.md)选择行为。

## 声明同一份投影

```cpp
#include <ReplicationFeature/ReplicationSchema.h>

using namespace Maho;
using namespace Maho::Gameplay;

struct FWeapon { FEntity Target{}, Parent{}; };
auto Weapon = FGameplaySchema::Native<FWeapon>("Weapon", {
    ReplicatedEntity("Target", &FWeapon::Target),
    ReplicatedEntity("Parent", &FWeapon::Parent)
}, true);

bool BindWeapon(FReplicationSchema& Schema)
{
    using Ref = EReplicationReference;
    return Weapon && Schema.AddDomain({11, "Relations", Weapon.get(),
        {{"Target", {}, Ref::Entity}, {"Parent", {}, Ref::Parent}}});
}
```

```lua
local M = require("maho")
local Weapon = M.Component{Name="Weapon", Fields={
    Target=M.Entity(), Parent=M.Entity()
}}
M.Replication{Component=Weapon, Domains={
    {Id=11, Name="Relations", Audience=M.Audience.Relevant,
     Authority=M.Authority.Server, Fields={
         {Name="Target", Reference=M.Reference.Entity},
         {Name="Parent", Reference=M.Reference.Parent}
     }}
}}
```

每个端点选用一种写法，在封存 Schema 前注册。示例假设角色与目标各有其他投影。项目也可把 `Parent` 放入独立挂接组件，供不同类型的子对象复用。每个参与者都需有本世界的 `FReplicationComponent` 和至少一份获授权的领域数据。脚本读取已复制的引用后，可在当前回调中用 `ctx:Get(weapon.Target, Stats)` 读取活动目标，先检查 `weapon.Target ~= 0`，并按原有访问契约声明 `Stats`。

- 可写的 Entity 字段必须显式指定引用类型、初始化为空、关闭量化并设 `Frequency=0`（默认值）。引用的有效性取决于当前观察者和目标，即使源字段没有写入也会重新求值。需要降频的其他字段可另设领域。
- `Entity` 允许自指、互指和空值。可使用 Owner 或 NonOwnerRelevant 保护该字段。声明 `Parent` 时，一个 Schema 只允许一个父字段，且所在领域必须为 Relevant。没有父组件或父字段为空时，该对象是独立根。父子关系不赋予控制权，不会删除权威世界的原始实体。
- 父链逐级检查分区、候选集、相关性和领域权限。非空父句柄失效、父对象缺少投影或祖先不可见时，撤销整条分支。发布端遇到可见候选中的父链循环会拒绝该次发布，项目修正关系后再试。普通引用不会使目标额外可见。
- 命令和事件参数不能直接使用本地 Entity。声明普通 Entity 字段而省略 Reference、给其他类型指定 Reference、或声明多个父字段都会在装配时失败。

## 线上身份与交付

单个引用占 12 字节，依次为网络字节序的 64 位 Object 和 32 位 Generation。全零表示空，只有一项为零属于无效载荷。拒绝跨代次绑定。独立编解码非空引用时，分别给 `Encode` 和 `Decode` 提供 `FIdentify` 和 `FResolve`。挂载复制模型后由模型按观察者映射。未获授权的目标在线上编码为空。引用种类参与协议版本和领域布局校验。

启用 Parent 时，保留领域 `UINT32_MAX-1`。没有父组件的根对象发送一条空载荷标志，占一个记录名额和一条操作头。携带父组件时，父字段本身给出依赖，无需额外标志。两种声明不能同时出现。父链检查采用迭代遍历，支持多层子对象。

| 接收情况 | 提交后的可观察结果 |
|---|---|
| 普通引用先于目标到达 | 先写入零。后续目标到达时，即使源领域字节未变，也按对象号和代次修复引用。 |
| 子对象先于父对象、父字段或根标志到达 | 部分映像仅在状态流保留该分支，ECS、`Resolve` 和观察通知均不可见。父链齐全后才安装。 |
| 分批更换父对象产生临时循环 | 隐藏受影响的分支。完整映像仍有循环或缺失依赖时拒绝提交。 |
| 引用域失权、目标退出或换代 | 清空仍存在的受影响字段，或移除已失权的组件。原本地句柄失效，排队通知中的失效句柄归零。 |
| 同一代次重回可见集 | 建立新的本地副本并重新解析。手工分配的低半区编号在会话内记录已见最高代次，拒绝回退。`Close` 清除记录。高半区自动编号的代次固定为 1。 |

## 提交边界与验证

同批创建的实体可能互相引用。`FEcsComponentWrite::Resolve` 允许 ECS 在准备全部目标句柄后、提交前按编辑顺序填充临时行。原始行和借用的输入不变。回调只能使用本批次的暂定句柄和临时数据，不可重入注册表或发布外部效果。原生 setter 拒绝、解码失败或通知额度不足时整批拒绝，原有实体、生命周期游标、观察队列和应用确认不变。重试同一包时按实际句柄重新求值。

[跨端集成测试](../Tests/Integration/ReplicationReferenceTests.cpp)覆盖 C++ 与 Lua 双向收发、单行预算分批、父子可见性、失权、旧代次、错误载荷、原子回滚和重试。CTest 名称为 `Gameplay.Replication.References`。
