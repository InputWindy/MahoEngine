# NavigationFeature

[导航后端](../../../../Docs/Navigation.md) 可供工具独立查询。需要 ECS 驱动时链接 `Maho::NavigationFeature`，将 `ECS Navigation` 加入应用的插件清单。仅定义数据时使用 `Maho::NavigationComponent`。组件见 [NavigationComponents.h](Public/Components/NavigationComponent/NavigationComponents.h)，后端协议见 [INavigation.h](Public/Backend/Navigation/INavigation.h)。

下面的例子直接创建局部变换，应用还需显式链接 `Maho::SceneComponent`，无需挂载场景 Feature。

```cpp
#include <GameplayFramework/GameplayFramework.h>
#include <NavigationFeature/NavigationFeature.h>
#include <SceneComponent/SceneComponents.h>

bool PlanRoute()
{
    using namespace Maho;
    TGameplayWorld<ESpaceDimType::Space2D> Game;
    auto* Nav = Game.AddFeature<FNavigationFeature>();
    if (!Nav || !Game.Initialize({"Route"})) return false;
    const FNavAreaTriangle Floor[] = {{{0, 0, 0}, {8, 0, 0}, {0, 8, 0}}};
    if (Nav->GetWorld()->ReplaceSurface(Floor) != ENavResult::Success) return false;
    FLocalTransform2DComponent Local{};
    Local.Value.Position = {1, 1};
    FNavAgentComponent Agent{};
    Agent.Goal = {3, 2, 0};
    const auto Actor = Game.GetRegistry().CreateEntity(Local, Agent);
    if (!Actor.IsValid() || Game.Tick({}) != EGameplayTickResult::Success) return false;
    const auto* Path = Nav->GetPath(Actor);
    return Path && Path->bComplete;
}
```

## 请求与结果

- 活动根实体同时持有 `FNavAgentComponent` 和同维度的 `TLocalTransformComponent<Dim>`。带父节点的请求会使同步失败。根位置和 `Goal` 均为绝对坐标。2D 使用 XY 且目标 Z 为零，2.5D 以高度确定楼层，3D 使用完整坐标。
- 驱动线程通过 `GetWorld()` 在当前原点的局部坐标中发布表面和障碍。Feature 管理世界的借用、时钟和原点迁移。解绑前必须结束外部访问。每次成功发布或平移都会改变 `GetRevision()`，已有路线随之失效。连续提交动态障碍全量集合时，可用 [`SyncObstacles`](../../../../Docs/Navigation.md#按实际阻挡变化同步) 仅在阻挡面集合改变时发布。`ReplaceObstacles` 仍强制发布。
- `OnTick` 在物理固定步后读取起点。起点、目标、`AreaMask`、`RequestId` 或后端版本变化时重新查询。递增 `RequestId` 可重试相同路线。`GetLastQueryCount()` 返回最近一次更新实际发起的查询次数。
- 组件记载最近一次求值的 `Status`、`Cost` 与 `WaypointCount`。驱动线程同步 ECS 访问后，`GetPath(Entity)` 仅短借和当前起点、目标、区域与请求号完全匹配的结果。未求值时返回空指针。已求值但起点被阻挡等情况仍返回对应失败状态。明确允许沿用上一次请求时，通过 `GetLastPath(Entity)` 读取当时的请求和路线，起点、目标及路点均为绝对坐标。
- 两种读取均要求同一活跃根实体、地图修订匹配且最近一次 Feature 更新成功。借用截至下一次输入、结构、地图或原点变化、更新或解绑。失活、销毁或移除组件后，下一次同步释放缓存，重新激活会重查。同 Tick 删加相同请求复用缓存，递增 `RequestId` 后立即禁止按当前请求读取旧结果。
- 阻挡、越界、不可达等状态交给项目处理。后端报告 `ResourceFailure` 会使整个世界停止推进。移动、转向和跨层动作由项目决定。需要自定义预算、价格或部分路径时直接使用 `INavWorld::FindPathFiltered`。

## 变化传播

Navigation 可独立挂载。若世界同时有 Physics，挂载检查要求其在 Navigation 之前推进，保证零固定步时的传送也能改变此次寻路起点。普通更新只对局部变换、请求或层级任意一列发生写入的活动块核对成员和输入，合并重叠块，保持 ECS 遍历顺序。实体销毁和必要组件移除走生命周期记录。可见性变化、记录溢出或初次绑定时重新核对成员。

地图修订变化时重新求值全部有效请求。即使障碍变动没有碰到旧路线，原本绕远的路线也可能出现更短的选择。`GetLastCandidateCount()` 表示检查请求的候选行数，`GetLastQueryCount()` 表示实际寻路次数，两者都不计 ECS 扫描块版本的成本。稀疏编辑测试对照直接重新寻路的状态、路点和成本。

[MotionFeatureTests.cpp](../../../../Tests/Integration/MotionFeatureTests.cpp) 通过 `Gameplay.MotionFeatures` 和 `Gameplay.MotionFeatures.Replacement` 检查同一接口，分别采用默认 A* 与均匀代价搜索。用例检查失效后重查、失败更新保留原路线、分区交换、跨世界隔离和空闲帧零查询。
