# PhysicsFeature

[刚体后端](../../../../Docs/Physics.md) 可以独立运行。需要 ECS 驱动时链接 `Maho::PhysicsFeature`，将 `ECS Physics` 加入应用的插件清单。仅定义数据时使用 `Maho::PhysicsComponent`。组件保存在 [PhysicsComponents.h](Public/Components/PhysicsComponent/PhysicsComponents.h)，后端协议保存在 [IPhysics.h](Public/Backend/Physics/IPhysics.h)。

下面的例子直接创建局部变换，应用还需显式链接 `Maho::SceneComponent`，无需挂载场景 Feature。

```cpp
#include <GameplayFramework/GameplayFramework.h>
#include <PhysicsFeature/PhysicsFeature.h>
#include <SceneComponent/SceneComponents.h>

bool Simulate()
{
    using namespace Maho;
    TGameplayFramework<ESpaceDimType::Space3D> Game;
    auto* Physics = Game.AddFeature<FPhysicsFeature>();
    if (!Physics || !Game.Initialize({"Sandbox"})) return false;
    FLocalTransform3DComponent Local{};
    Local.Value.Position.Y = 2;
    FRigidBodyInputComponent Input{};
    Input.LinearVelocity = FVec3{1, 0, 0};
    auto& Registry = Game.GetRegistry();
    const auto Ball = Registry.CreateEntity(Local, FRigidBodyComponent{}, FColliderComponent{}, Input);
    if (!Ball.IsValid() || Game.Tick({}) != EGameplayTickResult::Success) return false;
    auto* Next = Registry.GetComponent<FRigidBodyInputComponent>(Ball);
    if (!Next || Next->IsPending()) return false;
    Next->Teleport = FRigidBodyPose{{10, 2, 0}};
    Next->LinearVelocity = FVec3{};
    if (Game.Tick({.DeltaTime = 0}) != EGameplayTickResult::Success) return false;
    const auto* Body = Registry.GetComponentConst<FRigidBodyComponent>(Ball);
    return Body && Body->GetLinearVelocity() == FVec3{};
}
```

## 数据与所有权

- 每个活动根实体使用同维度的 `TLocalTransformComponent<Dim>`、`FRigidBodyComponent`、`FColliderComponent`。根位姿是绝对坐标，碰撞体尺寸按物理单位指定，不随视觉缩放。带父节点的刚体会使同步失败。需要视觉子节点时，把刚体放在根节点。
- 服务拥有物理世界，Feature 持有借用并管理绑定。驱动线程可以在挂载后通过 `GetWorld()` 查询、创建独立刚体或施加冲量。局部坐标等于绝对坐标减去当前原点。世界只由 Feature 步进和平移。禁止自行对绑定刚体调用 `SetBodyState`、销毁绑定刚体或世界、保留跨解绑的指针。
- 项目填写 `FRigidBodyComponent::Config`、碰撞体和初始根位姿。绑定后 Physics 独占根位置、旋转和速度的发布权。读取 `GetLinearVelocity()` 与 `GetAngularVelocity()` 得到最近同步写入或固定步结束时发布的结果。直接改写受管根位姿会在下次物理同步时报错，视觉缩放、楼层仍可由项目修改。
- 需要控制刚体时再添加 `FRigidBodyInputComponent`。三个字段分别取同步前的最后一次赋值，缺省保留当前后端值。`FVec3{}` 表示明确归零，`.reset()` 撤回该字段的待处理请求。传送同时指定绝对位置和旋转，不隐含刹停。2D 的目标 Z 必须为零，2D 与 2.5D 只允许绕 Z 旋转。切换到静态会清除速度，锁定旋转会清除角速度，显式请求与约束冲突会失败。
- 每次 `ApplyImpulse` 或 `ApplyImpulseAtPoint` 都立即作用于当前后端刚体。显式覆盖在随后物理同步时生效，包括与上次发布结果相同的值。没有覆盖的分量仍保留已施加的冲量。需要立即观察冲量时，通过 `GetBodyState` 读取后端实时值。需要在覆盖后施加冲量时，先等该次同步完成。
- 每个固定步前同步活动实体，没有固定步时在 Physics 的 `OnTick` 同步一次。成功写入后端后消费该实体的输入，即使后续步进或其他 Feature 失败也不重播。拒绝的请求保留在输入列。分区失活、缺少组件或实体删除时回收后端绑定，分区重新激活时从最近发布状态重建，按实体保留的待处理输入随后生效。项目移除输入组件即可取消该实体全部待处理请求。速度与传送保持句柄，修改碰撞体或刚体配置会替换实例，调用方要重新查询 `GetBody(Entity)`。
- 固定步后只写回变化的位姿和速度。2D 在 XY 平面运动。2.5D 使用体积后端，将位置写回平面位置和高度，旋转只写回偏航角，保留楼层标记。3D 写回位置与四元数。
- Feature 申请固定步，步长来自项目的 `TGameplayTraits<Dim>::DefaultFixedDt`。同步、步进或重基失败会使世界停止推进，通过 `GetLastTickResult()` 和 `GetFailedFeatureName()` 定位。失败的单步由后端回滚，已经成功完成的步骤仍有效。修正输入后关闭并重新装配世界。

## 非阻挡区域

用 `FPhysicsVolume` 生成静态传感器的 `Body` 和 `Collider`，与根变换一起创建实体。通过 `GetWorld()->ReadOverlapEvents` 分页读取所有成功步进和销毁产生的事件。用 `GetOverlapEntity` 取事件发生时的实体，用 `GetBody` 核对当前绑定。完整用例、游标溢出恢复和采样限制见[物理重叠契约](../../../../Docs/Physics.md#非阻挡区域与重叠事件)。

## 变化传播

驱动线程先回收已移除的绑定，再按变更列所在块的并集核对姿态、输入、配置、碰撞体和层级。稀疏修改只遍历候选块内的实体。初次绑定、原点变更、分区可见性变更或删除环溢出时全量核对。原点变化按双精度绝对位置重新定位，2D 与 2.5D 在写回前核对投影角，避免四元数变号或仅有俯仰变化时反复写同一偏航。

每次固定步仍推进整个物理后端，包含工具直接创建的刚体。仅对绑定的非静态刚体执行步后读回。每个此类成员额外保留一个指针，每个绑定保存移动集合索引。`GetLastCandidateCount()` 和 `GetLastReadbackCount()` 分别统计本轮各步核对的候选实体和步后读取的成员，不计 ECS 块版本扫描、退役检查、碰撞检测和求解开销。

压力测试在一万和十万静态实体上分别记录零步空闲、128 次单实体传送与导航请求、全量编辑的耗时，核对每个后端位置和路径结果。该项只测输入传播与导航计算。另有固定步用例验证动态与静态互换、删除、替换、休眠、投影写入和独立刚体推进。

[MotionFeatureTests.cpp](../../../../Tests/Integration/MotionFeatureTests.cpp) 共用同一组用例。CTest 的 `Gameplay.MotionFeatures` 选择默认后端，`Gameplay.MotionFeatures.Replacement` 选择同一求解器的严格浮点构建和导航的均匀代价搜索实现。用例覆盖三种维度、同值刹停、冲量保留、传送、回滚、异步写入、原点移动和等量分区交换，输出 1024 实体的空闲、单次同值覆盖和活跃耗时。活跃计时包含 ECS 编辑、固定步和导航重算。
