# Physics 刚体世界

`Physics` 是可独立选择的逻辑模块，公共协议位于 [IPhysics.h](../Plugins/Gameplay/Features/PhysicsFeature/Backends/Physics/Public/Physics/IPhysics.h)。默认实现只依赖 Core 和 Math 的公共接口，维度类型取自 [SpaceTraits.h](../Plugins/Common/Math/Public/Math/SpaceTraits.h)，使用标准 C++。无需窗口、渲染、ECS 或场景插件。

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
- `Raycast` 归一化方向，`TMin` 和 `TMax` 均为非负米数，包含两个端点。射线仅检测 `Layer & LayerMask` 匹配的刚体，包含传感器。返回最近命中，同距优先较小的槽。起点在形状内部时距离为 `TMin`，法线与射线相反。查询失败保留输出。
- `ShiftOrigin` 从每个局部位置减去双精度偏移，平面世界忽略 Z。坐标超出可表示范围时整次失败。世界使用浮点局部坐标，远距离模拟应及时迁移原点。
- 外部驱动每次传入一个固定步长，默认 1/60 秒。`Step` 接受大于零、最多一秒的单次步长，`SubSteps` 范围 1 到 32，`SolverIterations` 范围 1 到 64。步进失败回滚所有刚体状态，保留原接触快照。非法参数、失效句柄、内存分配失败通过返回值报告，异常不穿过插件接口。

## 默认实现及边界

采用半隐式欧拉积分、按中心跨度选择轴的扫描剪枝、球与有向盒精确形状检测。盒对盒在平面使用四个面法线，在三维增加棱边叉积轴。每对形状使用一个代表性接触点，迭代求解法向冲量和受摩擦锥限制的切向冲量，独立修正穿透。工作数组按需增长后复用，销毁刚体采用交换删除。射线逐体检测，空间密集且扫描区间高度重叠时，碰撞候选可能达到平方量级。

当前执行离散检测，高速物体仍可能跨越薄障碍物。项目可减小步长或增加子步。高层堆叠、复杂摩擦接触和高速运动需要按实际场景验收。尚未提供连续碰撞、网格和地形碰撞、胶囊、角色控制器、关节、休眠或跨平台逐位确定性保证。

## 依据与验收

参考 [Maho2 固定版本 PhysicsModule.cpp](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Physics/Private/PhysicsModule.cpp) 的最近命中查询、刚体槽、施力点冲量、固定子步和接触约束处理，保留当前工程的独立世界与服务借用协议。上游 `Raycast`、`AddRigidBody`、`ApplyRigidBodyImpulse`、`SolveContactConstraintsUnlocked` 和 `StepRigidBodies` 分别位于该版本第 3076、5706、5819、6206、6426 行。

固定步、句柄与世界的使用参考 [Box2D Simulation](https://box2d.org/documentation/md_simulation.html)。形状查询边界对照 [Box2D Collision](https://box2d.org/documentation/md_collision.html) 和 [PhysX Scene Queries](https://nvidia-omniverse.github.io/PhysX/physx/5.4.1/docs/SceneQueries.html)。冲量、刚体与摩擦处理参考 [PhysX Rigid Body Dynamics](https://nvidia-omniverse.github.io/PhysX/physx/5.4.1/docs/RigidBodyDynamics.html)。仅参考公开文档，无新增第三方代码或运行时依赖。

[Integration.Physics](../Tests/Integration/PhysicsTests.cpp) 通过公共接口测试独立世界、句柄复用、非法输入回滚、平面与体积碰撞、运动学与传感器、旋转盒、原点迁移、掩码和最近射线。另由 `FTaskSystem::ParallelFor` 运行 24 组独立世界。性能样本包含 1024 个落地球、固定地板、两子步、六次求解、预热四帧，报告 30 帧步进和 128 次最近射线的平均耗时。该样本用于复测趋势，不设置机器相关的通过阈值。
