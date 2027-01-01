# Physics 刚体世界

`Physics` 是可独立选择的逻辑模块，公共协议位于 [IPhysics.h](../Plugins/Gameplay/Features/PhysicsFeature/Public/Backend/Physics/IPhysics.h)。默认实现只依赖 Core 和 Math 的公共接口，维度类型取自 [SpaceTraits.h](../Plugins/Common/Math/Public/Math/SpaceTraits.h)，使用标准 C++。无需窗口、渲染、ECS 或场景插件。

## 使用与替换

宿主链接 `Maho::Physics` 接口，在唯一一次 `maho_link_plugins` 调用中列出 `Physics`。默认实现为 `MahoPhysics`，在项目中可以用 `OVERRIDES Physics=MyPhysics` 选择另一实现。实现方使用同一逻辑名、`IPhysicsService` 和世界协议。

游戏项目链接 `Maho::PhysicsFeature`，在应用的插件清单中列出 `ECS Physics`。通过 `Game.AddFeature<FPhysicsFeature>()` 显式挂载，检查返回值和世界初始化结果。Feature 申请固定步，按世界创建后端实例、应用原点偏移、同步 ECS、推进模拟并处理退出。世界与刚体访问、写回和分区规则见 [PhysicsFeature](../Plugins/Gameplay/Features/PhysicsFeature/README.md)。

`GetPhysicsService()` 获取服务借用。`CreateWorld` 复制名称和参数，世界由服务持有，使用期间保留服务借用。先停止使用相关任务，再通过同一服务 `DestroyWorld`，最后归还借用。创建失败返回空指针。服务接口可并发调用，一个世界的访问、查询、步进和销毁须由调用方串行安排。独立世界可交给不同的 Runtime/Async 任务。模块停止后拒绝创建新世界，旧借用可完成调用和清理。借用归还后由框架统一销毁剩余对象。

```cpp
auto Physics = Maho::GetPhysicsService();
if (!Physics) return false;
Maho::FPhysicsWorldDesc Desc{};
Desc.Dimension = Maho::ESpaceDimType::Space2D;
auto* World = Physics->CreateWorld(Desc);
if (!World) return false;

Maho::FPhysicsBodyDesc Ball{};
Ball.State.Position.Y = 2.0f;
const auto Id = World->CreateBody(Ball);
Maho::FPhysicsBodyState State{};
const bool Advanced = Id.IsValid() && World->Step(Desc.FixedDeltaTime)
    && World->GetBodyState(Id, State);
const bool Destroyed = Physics->DestroyWorld(World);
return Advanced && Destroyed;
```

## 模拟契约

- 单位为米、千克、秒、弧度。`Space2D` 在 XY 平面运动，绕 Z 轴旋转，球和盒分别表示圆与有向矩形。`Space3D` 和 `Space2_5D` 使用三维体积。后者的楼层筛选由项目通过图层控制。
- 世界使用独立标识和带代次的刚体槽。销毁后旧句柄失效，跨世界使用返回失败。`IsValid()` 只检查句柄形状，具体访问受世界、槽与代次校验。标识仅在本次服务实例中有效。
- 静态体不移动，运动学体按给定速度运动，动态体响应重力、冲量和接触。刚体可锁定旋转。`ApplyImpulseAtPoint` 接收世界坐标作用点，偏心冲量按形状惯性矩改变角速度。材料使用两体恢复系数的较大值和摩擦系数的几何平均值。
- 双向 `Layer` 与 `CollidesWith` 都相交才产生接触。普通接触至少有一个动态体。传感器记录重叠，不施加冲量。`GetContacts()` 返回最后一个子步分离修正前的接触及本子步累计法向冲量，视图有效至下一次成功修改或世界销毁。需要保存历史时在借用期内复制。
- `Raycast` 接受非零有限方向，方向长度不决定射程。`TMin` 和 `TMax` 均为非负米数，包含两个端点。射线仅检测 `Layer & LayerMask` 匹配的刚体，包含传感器。返回最近命中，同距优先较小的槽。`TMin` 处位于形状内部时距离为 `TMin`，法线与射线相反。查询失败保留输出。
- `ShiftOrigin` 从每个局部位置减去双精度偏移，平面世界忽略 Z。坐标超出可表示范围时整次失败。世界使用浮点局部坐标，远距离模拟应及时迁移原点。
- 外部驱动每次传入一个固定步长，默认 1/60 秒。`Step` 接受大于零、最多一秒的单次步长，`SubSteps` 范围 1 到 32，`SolverIterations` 范围 1 到 64。步进失败回滚所有刚体状态，保留原接触快照。非法参数、失效句柄、内存分配失败通过返回值报告，异常不穿过插件接口。

## 非阻挡区域与重叠事件

项目用 `FPhysicsVolume` 生成一组普通刚体与碰撞体组件，再与根变换一起加入实体。默认是静态传感器，移动区域可将运动类型设为 `Kinematic`，用现有刚体输入控制。球和有向盒、层过滤、原点与分区规则均遵循刚体契约。传感器不施加冲量或分离修正，射线可命中它。无需 ECS 时直接将 `FPhysicsBodyDesc::bSensor` 设为 `true`。

```cpp
FPhysicsVolume Doorway({.Shape = EPhysicsShape::Box, .HalfExtent = {1, 2, .4f},
                        .Layer = 4, .CollidesWith = 2});
const auto Zone = Game.GetRegistry().CreateEntity(
    FLocalTransform3DComponent{}, Doorway.Body, Doorway.Collider);
if (!Zone.IsValid()) return false;
// 访客的掩码也要允许该区域，例如 Layer = 2、CollidesWith = 4。
```

### 时间与身份

- `GetContacts()` 仍只给出最后子步的全部接触。每个子步在积分后、分离修正前取一次传感器对集合。当前集合新出现的对发 `Begin`，消失的对发 `End`。上个固定步末尾已存在且本步第一个子步仍在的对发一次 `Stay`。同一步可以先进入再离开，也可以先持续、离开再进入。整个穿越都发生在采样点之间时仍可能漏过。
- 一对传感器也只交付一份。端点按刚体槽号由小到大排列，每个子步按两个槽号的字典序发布，不受扫描轴和访问方向影响。判定身份用完整 `Handle`，含世界、槽号和代次。端点同时按值保留 `bSensor`、`UserData` 和 `UserTag`。序号 `Sequence` 从 1 连续递增，`Step` 是累计成功固定步数，`SubStep` 从 1 开始。一个玩法 Tick 的多个固定步共享同一条世界历史。
- 刚体销毁立即按对序结束其仍存活的关系。此时 `Step` 沿用上次成功的步号，`SubStep` 为 0。Feature 同步时的组件移除、替换、实体删除和分区失活都遵守这一规则，即使没有固定步。两次同步之间删加相同组件且最终状态不变，沿用原绑定。传送和重新激活产生的空间变化等到下一次采样才判定。销毁整个世界时释放历史，消费者应一同清理本世界的成员及游标。
- `Physics->GetOverlapEntity(Endpoint)` 给出该次事件的历史实体，包含旧代次。直接创建的刚体须保留 `UserTag = 0`，此时即便用户数据与实体编码相同也返回无效实体。访问当前实体前检查实体有效且同步后的 `Physics->GetBody(Entity) == Endpoint.Handle`。退场清理应按原句柄匹配，切勿把复用槽上的新对象从区域中移除。持久化仍使用项目的逻辑身份。

### 独立消费与恢复

在驱动线程持有有效世界时使用。为每个读者、每个世界保留自己的 `FPhysicsOverlapCursor`。从 `{}` 开始读完整历史，或用当前 `GetOverlaps()` 建立区域成员，再取 `GetOverlapCursor()` 只接收后续变化。快照按对序列出最近一次采样中仍未销毁的关系，借用有效期至下一次成功修改或世界销毁。对事件和快照中的每一对调用 `Pair.Other(ZoneBody)`，返回另一端的地址，未匹配时返回空指针。

```cpp
// Cursor 跨帧保存。Apply 和 Restore 由项目实现，在读取期间不修改世界。
std::array<FPhysicsOverlapEvent, 128> Page{};
for (;;)
{
    auto Next = Cursor;
    const auto Read = World->ReadOverlapEvents(Next, Page);
    if (Read.Status == EPhysicsOverlapRead::InvalidCursor) return false;
    if (Read.Status == EPhysicsOverlapRead::Overflow)
    {
        if (!Restore(World->GetOverlaps())) return false;
        Cursor = World->GetOverlapCursor();
        break;
    }
    for (std::size_t I = 0; I < Read.Count; ++I)
        Apply(Page[I]);
    Cursor = Next;
    if (Read.Status == EPhysicsOverlapRead::Complete) break;
}
```

`More` 表示还有未读事件，空输出页不会消费。跨世界或超前游标返回 `InvalidCursor`，过期游标返回 `Overflow`，两者均保留输出和游标。世界只保留最近 `OverlapEventCapacity` 条，默认 4096 且必须大于零。独立世界由描述符指定，玩法可用 `Game.AddFeature<FPhysicsFeature>(16384u)` 调整。发生溢出后只能恢复当前成员，无法还原已消失的穿越和一次性副作用。要求逐条交付的项目应按最坏负载配置容量并及时读取，发现丢失时显式报告。

失败的 `Step` 保留刚体、接触、重叠集合、历史和步号。此前成功的步骤和已执行的销毁仍然生效。序号耗尽前预留全部存活关系的结束事件，空间不足时拒绝该步。旧二进制提供方需与新接口一起重新构建，替代后端须遵循相同的采样和交付语义。

## 默认实现及边界

采用半隐式欧拉积分、按中心跨度选择轴的扫描剪枝、球与有向盒精确形状检测。盒对盒在平面使用四个面法线，在三维增加棱边叉积轴。每对形状使用一个代表性接触点，迭代求解法向冲量和受摩擦锥限制的切向冲量，独立修正穿透。工作数组按需增长后复用，销毁刚体采用交换删除。射线逐体检测，空间密集且扫描区间高度重叠时，碰撞候选可能达到平方量级。

当前执行离散检测，高速物体仍可能跨越薄障碍物。项目可减小步长或增加子步。高层堆叠、复杂摩擦接触和高速运动需要按实际场景验收。尚未提供连续碰撞、网格和地形碰撞、胶囊、角色控制器、关节、休眠或跨平台逐位确定性保证。

射线查询先用原方向投影，再换算为米。投影、球的弦长、盒的相交区间和最近候选比较均使用双精度，最终结果仍按单精度返回。球体用偏移与射线方向的叉积长度平方剔除未相交候选。判断端点时没有额外扩展射程。刚体位置和形状仍由单精度后端提供，查询不能恢复输入已损失的精度。

## 依据与验收

参考 [Maho2 固定版本 PhysicsModule.cpp](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Physics/Private/PhysicsModule.cpp) 的最近命中查询、刚体槽、施力点冲量、固定子步和接触约束处理，保留当前工程的独立世界与服务借用协议。上游 `Raycast`、`AddRigidBody`、`ApplyRigidBodyImpulse`、`SolveContactConstraintsUnlocked` 和 `StepRigidBodies` 分别位于该版本第 3076、5706、5819、6206、6426 行。

固定步、句柄与世界的使用参考 [Box2D Simulation](https://box2d.org/documentation/md_simulation.html)。形状查询边界对照 [Box2D Collision](https://box2d.org/documentation/md_collision.html) 和 [PhysX Scene Queries](https://nvidia-omniverse.github.io/PhysX/physx/5.4.1/docs/SceneQueries.html)。冲量、刚体与摩擦处理参考 [PhysX Rigid Body Dynamics](https://nvidia-omniverse.github.io/PhysX/physx/5.4.1/docs/RigidBodyDynamics.html)。仅参考公开文档，无新增第三方代码或运行时依赖。

[Integration.Physics](../Tests/Integration/PhysicsTests.cpp) 通过公共接口测试独立世界、句柄复用、非法输入回滚、平面与体积碰撞、运动学与传感器、旋转盒、原点迁移、掩码和最近射线。另由 `FTaskSystem::ParallelFor` 运行 24 组独立世界。性能样本包含 1024 个落地球、固定地板、两子步、六次求解、预热四帧，报告 30 帧步进和 128 次最近射线的平均耗时。该样本用于复测趋势，不设置机器相关的通过阈值。

`CheckRayIntervals` 从原点沿 `(3,4,0)` 查询球心为 `(63,84,0)`、半径为 1 的球，入口应在 104 米。沿 `(20,21,0)` 查询中心为 `(20,22,0)`、半尺寸为 `(2,1,1)` 的盒，入口应在 29 米。旧实现先把方向归一化为单精度，实测分别算成 104.000008 和 29.0000019 米，漏掉射程端点。回归要求恰好等于入口的零长区间也能命中，缩短一个单精度刻度则落空。三种维度同时核对运动学目标走一整秒及拆成三步后的结果、方向缩放、出口和返回距离舍入相同时的最近目标。体积世界另检查相切和刚好错开的射线。

### 重叠验收与成本

[PhysicsOverlapTests](../Tests/Integration/PhysicsOverlapTests.cpp) 在三种维度覆盖分区失活、零步销毁、重新绑定、外部刚体、跨步追赶、读者溢出及恢复。另用 24 个球、48 个固定步、每步 4 个子步，逐次枚举所有球对，独立核对事件与当前成员。回滚测试让末尾子步数值溢出，检查此前暂存的 Stay、End 未交付。独立的 `Integration.Physics` 验证第 2 子步进入、第 3 子步离开，最终接触为空。

Windows x64 Development 和 Shipping 分别通过 `Integration.Physics`、`Gameplay.Replay`、`Gameplay.MotionFeatures`、`Gameplay.PhysicsOverlap` 及后两项的 `.Replacement`，各 6 项。替代构建复用同一求解器并开启严格浮点。用 `ctest --preset windows-shipping -V -R '^Gameplay[.]PhysicsOverlap'` 复测当前实现。

下表对照 `a238f21` 和本次实现的独立求解器，单位为毫秒。使用同一台 Windows x64 机器、MSVC 19.38、Release 优化及 Shipping 宏。每对两个同心静态球，相邻对间隔 4 米，固定步含两个子步。预热 5 步，测 32 步。新旧可执行文件交替运行 9 轮，分别取各轮 P50 和 P95 的中位数。计时只覆盖步进，旧版仅生成接触。

| 负载 | 旧版 P50 / P95 | 本次 P50 / P95 |
|---|---:|---:|
| 1,000 对持续重叠 | 0.080 / 0.085 | 0.101 / 0.115 |
| 10,000 对普通静态体 | 0.749 / 1.031 | 0.774 / 1.014 |
| 10,000 对层过滤的传感器 | 0.755 / 1.170 | 0.776 / 1.110 |
| 10,000 对持续重叠 | 0.994 / 1.650 | 1.197 / 1.938 |

默认后端没有传感器命中时不分配重叠数组。发生重叠后复用三个采样集合、按刚体槽索引的关联表和每对的两个链索引。已排序采样用线性归并，乱序时先排序。历史与待提交页各保留至多容量条记录，容器可保留扩容余量。销毁时只遍历该刚体的关联对，批量销毁后首次取快照或步进时集中整理。交替销毁并逐次查询快照会反复整理。测量值用于复查负载，机器调度和缓存状态都会影响结果。
