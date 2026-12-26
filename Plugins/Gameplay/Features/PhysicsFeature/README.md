# PhysicsFeature

[刚体后端](../../../../Docs/Physics.md) 可以独立运行。需要 ECS 驱动时链接 `Maho::PhysicsFeature`，将 `ECS Physics` 加入应用的插件清单。仅定义数据时使用 `Maho::PhysicsComponent`。组件保存在 [PhysicsComponents.h](Components/PhysicsComponent/PhysicsComponents.h)，后端协议保存在 [IPhysics.h](Backends/Physics/Public/Physics/IPhysics.h)。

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
    const auto Ball = Game.GetRegistry().CreateEntity(Local, FRigidBodyComponent{}, FColliderComponent{});
    if (!Ball.IsValid() || Game.Tick({}) != EGameplayTickResult::Success) return false;
    return Physics->GetBody(Ball).IsValid();
}
```

## 数据与所有权

- 每个活动根实体使用同维度的 `TLocalTransformComponent<Dim>`、`FRigidBodyComponent`、`FColliderComponent`。根位姿是绝对坐标，碰撞体尺寸按物理单位指定，不随视觉缩放。带父节点的刚体会使同步失败。需要视觉子节点时，把刚体放在根节点。
- 服务拥有物理世界，Feature 持有借用并管理绑定。驱动线程可以在挂载后通过 `GetWorld()` 查询、创建独立刚体或施加冲量。局部坐标等于绝对坐标减去当前原点。世界只由 Feature 步进和平移。禁止自行销毁绑定刚体、世界或保留跨解绑的指针。
- 在每个固定步前同步活动实体。没有固定步的帧也同步配置和存续状态。修改位姿或速度保持句柄，修改碰撞体或刚体配置会替换实例，调用方要重新查询 `GetBody(Entity)`。每次同步先回收已失活、删除或缺少组件的旧绑定。分区重新激活时根据组件重建。
- 固定步后只写回变化的位姿和速度。2D 在 XY 平面运动。2.5D 使用体积后端，将位置写回平面位置和高度，旋转只写回偏航角，保留楼层标记。3D 写回位置与四元数。
- Feature 申请固定步，步长来自项目的 `TGameplayTraits<Dim>::DefaultFixedDt`。同步、步进或重基失败会使世界停止推进，通过 `GetLastTickResult()` 和 `GetFailedFeatureName()` 定位。失败的单步由后端回滚，已经成功完成的步骤仍有效。修正输入后关闭并重新装配世界。

[MotionFeatureTests.cpp](../../../../Tests/Integration/MotionFeatureTests.cpp) 共用同一组用例。CTest 的 `Gameplay.MotionFeatures` 选择默认后端，`Gameplay.MotionFeatures.Replacement` 选择同一求解器的严格浮点构建和导航的均匀代价搜索实现。用例覆盖三种维度、回滚、异步写入、原点移动和等量分区交换，输出 1024 实体的空闲与活跃耗时。活跃计时包含 ECS 编辑、固定步和导航重算。
