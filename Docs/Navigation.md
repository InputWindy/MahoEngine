# Navigation 导航插件

项目提供已烘焙的可行走三角面。插件负责建立连通关系、计算路径、更新障碍和响应原点平移。项目决定角色半径、坡度、碰撞、移动方式和跨层动作。默认实现没有体素烘焙、脏瓦片增量重建、动态避让和飞行体积寻路。`FNavAgentHandle` 与 `MaxAgents` 保留给代理模拟，当前查询无需创建代理。

## 接入与所有权

应用链接公共接口 `Maho::Navigation`，在现有的 `maho_link_plugins` 清单中加入逻辑模块 `Navigation`。插件无其他必需服务，默认实现为 `MahoNavigation`。项目可通过 `OVERRIDES Navigation=MyNavigation` 选择实现。各实现遵守 [INavigation.h](../Plugins/Gameplay/Features/NavigationFeature/Public/Backend/Navigation/INavigation.h) 的同一契约。

游戏项目链接 `Maho::NavigationFeature`，在插件清单中列出 `ECS Navigation`。通过 `Game.AddFeature<FNavigationFeature>()` 显式挂载，检查返回值和世界初始化结果。Feature 按世界管理服务借用、原点迁移、更新和销毁。通过 `GetWorld()` 发布局部可行走面。组件请求、绝对坐标路线和缓存失效规则见 [NavigationFeature](../Plugins/Gameplay/Features/NavigationFeature/README.md)。

独立工具可直接调用服务。下面两面拼成单位正方形，区域编号 0 对应掩码的最低位。

```cpp
#include <Navigation/INavigation.h>

bool Route(Maho::FNavPathResult& Out)
{
    using namespace Maho;
    auto Service = GetNavigationService();
    if (!Service) return false;
    FNavWorldDesc Desc;
    Desc.Dimension = ESpaceDimType::Space2D;
    auto* World = Service->CreateWorld(Desc);
    if (!World) return false;
    const std::array Faces{
        FNavAreaTriangle{{0,0,0}, {1,0,0}, {0,1,0}},
        FNavAreaTriangle{{1,0,0}, {1,1,0}, {0,1,0}}
    };
    const bool Found = World->ReplaceSurface(Faces) == ENavResult::Success &&
                       World->FindPath({.2,.2,0}, {.8,.8,0}, 1, Out);
    const bool Destroyed = Service->DestroyWorld(World);
    return Found && Destroyed;
}
```

服务拥有世界。保留服务借用直至所有访问和异步任务结束，再调用 `DestroyWorld`。禁止在销毁世界时并行查询该世界。停止阶段关闭新建世界，旧借用仍可操作和销毁已有世界。调用方可用 `Runtime/Async` 并发发起查询，每次使用独立输出。只读查询共享锁，修改操作独占发布。项目按顺序提交依赖前一版本坐标的写操作。成功发布即生效，`Update` 无需推进查询。每次成功替换表面、障碍或平移原点都会递增 `GetRevision()` 返回的版本，路径的 `Revision` 记录查询时所见版本。

## 几何与连通

- `Space2D` 使用 XY，顶点与端点的 Z 必须为零。平移忽略 Z。`Space2_5D` 允许多层 XY 平面，每个面的三个 Z 必须相同。`Space3D` 使用完整三维坐标，可表达斜面和垂直分层。
- 可行走面应在项目侧预处理好净空与拓扑。只有两个端点的三个坐标均相同的完整共边才会自动连通。顶点接触、投影重合、裂缝和 T 形接缝不产生通道。重复面、三面共边、叉积长度不超过 `1e-10` 的面被拒绝。插件不修补交叉或重叠几何。
- 端点按所在面的法向距离匹配，默认容差 `1e-5`，可设为 0 到 0.01。距离相同优先选可通行面，再选原始序号最小的面。坐标及累计平移量各轴绝对值上限为 `1e12`，输入必须有限。原点偏移后，同一物体的新坐标为旧坐标减去偏移。重新发布表面时使用当下的局部坐标。
- `FNavOffMeshLinkDesc` 以本次输入中的两个面序号及各自面内端点建立链接。链接 ID 唯一且非零。单向链接仅允许从 Start 到 End。结果的 `Links` 标注 ID 和两个路点下标，项目据此触发跨层动作。
- `ReplaceSurface` 成功后同步清除旧障碍，空输入清空世界。`ReplaceObstacles` 整批替换保守阻挡集合，三维包围盒与障碍相交或接触就封闭整面。跨区链接只检查两端所在的面和链接区域，项目应按需关闭横穿障碍的链接。空障碍集合恢复通行。任一更新失败，原数据和版本均保留。

## 按实际阻挡变化同步

项目每次提交**完整**的局部坐标障碍集合。批量数据中所有盒子的作用取并集。两种入口共用相同的坐标变换、候选预算和碰撞判据。

| 入口 | 成功后的地图修订 |
| --- | --- |
| `ReplaceObstacles(Boxes)` | 始终递增，适合要求强制重查的调用方 |
| `SyncObstacles(Boxes)` | 仅当被阻挡的三角面集合改变时递增 |

例如门在同一块地面内晃动，或同一批箱子发生换序、重复，若阻挡面未变，`SyncObstacles` 保留修订。相同数量的面从走廊换到出口仍算变化。任何面恢复通行都可能出现更短路线，因此集合改变后仍要重新检查全部活动请求。地图未变时，根位置、目标、区域掩码和请求号的变化照常触发相应重查。

在驱动线程提交后，同步 ECS 访问再调用 `GetPath(Entity)`。地图刚变化时立即取不到旧路径。原物理速度仍可能有效，项目若要停车，应在下个固定步前向 `FRigidBodyInputComponent::LinearVelocity` 明确写零。在没有固定步的 Tick 也能重新规划。跨层时用 `Path.Links` 判断入口，跨层动作由项目确认并发起。[2.5D 运动测试](../Tests/Integration/NavContinuityCases.h) 用单步和多步追赶两种帧序列检查关门、停下、开门、到达入口和显式传送。

默认实现持有独占锁，从本批输入计算完整的临时阻挡表，再逐字节和当前表比较。临时表每面一字节，填零和最坏比较时间随总面数线性增长。重复提交也要支付候选检查成本，预算不足或任一输入非法时保留原修订和原表。后端只保留面级阻挡结果。需要逐物体避让、同一面内绕过箱子或对移动目标限频时，项目须另行决定策略。接口新增虚函数，旧二进制提供方和调用者须一起重建。

## 路径、预算与失败

`FindPath` 仅在完整到达时返回 true。`FindPathFiltered` 额外支持区域价格、预算和部分路径。区域编号为 0 至 63。掩码决定通行权，零掩码禁止所有区域。每段使用三维距离乘以该面的倍率，链接两端之间使用链接的倍率。倍率限于 1 至 `1e9`，默认均为 1。

默认实现将每条有向共边中点和链接出口作为独立到达状态，采用 A* 搜索，启发值为到目标的直线距离。返回离散通道图上的最低代价路线。折线可能出现锯齿，连续空间的最短路径与转向平滑不在本契约内。替代测试实现使用相同拓扑，将启发值设为零进行均匀代价搜索。两者允许访问不同数量的节点，等价路径可有不同形状。

| 限额 | 默认值 | 超限处理 |
|---|---:|---|
| 三角面、显式链接 | 262144、16384 | 各自最多 1048576，每面最多 32 条出边。超过世界容量返回 `CapacityExceeded` |
| 障碍批量与候选对 | 最多 65536 个盒，1048576 次候选检查 | 分别返回 `CapacityExceeded` 和 `LocationBudgetExceeded` |
| `MaxLocationTests` | 524288 | 两个端点共用一份候选检查预算。超过时返回 `LocationBudgetExceeded` |
| `MaxNodes` | 65536 | 从起点起按已发现状态计费。超过时返回 `SearchBudgetExceeded`。`VisitedNodes` 统计实际展开数 |
| `MaxWaypoints` | 4096 | 路点容纳不下完整结果时返回 `WaypointBudgetExceeded`，丢弃该次输出 |

预算以工作量计数，不承诺固定毫秒数。输入或过滤器不合法时返回 `InvalidInput`，无效拓扑、无效链接分别返回 `InvalidSurface`、`InvalidLink`。空表面、端点在表面外和端点被阻挡分别有独立状态。内部资源失败返回 `ResourceFailure`，创建世界失败返回空指针。所有查询覆盖旧结果，旧路点可作为下一次查询的输入。

只有主动开启 `bAllowPartial` 时，`Unreachable` 或 `SearchBudgetExceeded` 才可能返回已展开状态中更接近目标的前缀。保留原失败状态，`bPartial` 为真，`bComplete` 为假。没有进展时保持空结果。

## 验收与来源

Windows Development 和 Shipping 分别构建 `MahoNavigationTests` 和 `MahoNavigationReplacementTests`，再用 CTest 运行 `Gameplay.Navigation` 和 `Gameplay.NavigationReplacement`。两套测试仅改变实现选择，共用一份调用方源码。覆盖楼层重叠、跨层单向链接、坡道、角点断开、区域绕行、更新回滚、预算、原点平移和并发版本一致性。性能样本使用 1152 个三角形、128 次并行查询，分别输出建面耗时、查询耗时、展开节点数和代价。跨机器不设耗时阈值。

[运动与导航联合回归](../Tests/Integration/MotionFeatureTests.cpp) 的 `Gameplay.MotionFeatures` 和 `Gameplay.MotionFeatures.Replacement` 会输出 `motion_obstacles`。在单面、静态实体、零物理步的对照场景，强制发布一个悬空箱子会使全部请求重算。在同一高度横移该箱子 128 次，按阻挡同步时导航候选行和查询数都应为零。放下和抬起时各重查一次全部实体，逐个核对阻挡和恢复。这项测试测量输入传播和重查成本，未覆盖复杂地图的避让或多角色碰撞。

Windows x64 Shipping 一次复测，单位为微秒，含提交障碍、检查缓存可读性及一次零步 Tick。强制发布列为单次耗时，等效同步列为 128 次均值。两个提供方都在等效同步时完成零次查询，阻挡和恢复时各重查全部请求。机器调度和缓存状态影响计时，以查询数和路线结果作为回归判据。

| 提供方 | 实体数 | 强制发布 | 等效同步 |
| --- | ---: | ---: | ---: |
| A* | 10,000 | 3,776.1 | 0.365 |
| A* | 100,000 | 46,033.4 | 0.224 |
| 均匀代价 | 10,000 | 3,188.0 | 0.172 |
| 均匀代价 | 100,000 | 49,086.2 | 0.232 |

对照 [Maho2 的 NavigationModule.cpp](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Navigation/Private/NavigationModule.cpp) 第 2544、2674、2714、3714 和 3831 行，分别涉及三角面瓦片、预算重建、显式链接、过滤查询及避让。本实现按 Maho 的多世界服务契约编写，未引入外部运行库。

查询预算参考 [Detour 查询与迭代限制](https://recastnav.com/classdtNavMeshQuery.html)。区域过滤和倍率下界参考 [Detour 查询过滤器](https://recastnav.com/classdtQueryFilter.html)。跨区域连接的端点和方向参考 [Detour 离网连接](https://recastnav.com/structdtOffMeshConnection.html)。
