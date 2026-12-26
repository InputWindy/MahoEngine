# Gameplay RenderFeature 与渲染场景

`Maho::Gameplay::TRenderFeature<Dim>` 是 Gameplay 的一个可选 System。它在 `TSceneFeature` 完成世界变换之后，向本世界的 [IRenderScene](Public/Backend/RenderScene/IRenderScene.h) 同步可见代理。宿主选择一次成功更新的只读快照，按需交给一个或多个图形侧 `Maho::IRenderFeature`。同一套实现支持 `Space2D`、`Space2_5D` 和 `Space3D`。渲染档位、相机选择、视锥剔除、排序策略、LOD 和 Pass 由具体管线决定。

## 按需装配

| 目标 | 用途 | 必需的运行时模块 |
|---|---|---|
| [Maho::RenderComponent](Public/Components/RenderComponent/RenderComponents.h) | 独立使用组件，依赖纯值类型 `Maho::RenderProxyTypes` | 无 |
| [Maho::RenderSceneTypes](Public/DrawTypes/RenderScene/RenderSceneTypes.h) | 直接消费不可变快照 | 无 |
| [Maho::RenderScene](Public/Backend/RenderScene/IRenderScene.h) | 工具直接维护代理 | `RenderScene` |
| [Maho::RenderFeature](Public/RenderFeature/RenderFeature.h) | 在各世界按 ECS 变更提取代理 | `ECS RenderScene` |
| [Maho::RenderSceneGraphics](Public/Graphics/RenderScene/RenderSceneGraphics.h) | 在项目现有图形管线上按图绑定逻辑资产 | 沿用宿主的 Graphics 清单 |

组件和快照都可以脱离 ECS、框架和后端单独引用。调用方直接使用场景组件时还要链接 `Maho::SceneComponent`，挂载场景行为可直接链接 `Maho::SceneFeature`。图形适配器由消费快照的宿主选用，内部使用 RenderFramework 的公共接口。默认的代理存储和独立工具不需要图形设备。

```cmake
target_link_libraries(MyApp PRIVATE Maho::SceneFeature Maho::RenderFeature)
maho_link_plugins(MyApp ECS RenderScene)
```

```cpp
#include <GameplayFramework/GameplayFramework.h>
#include <RenderFeature/RenderFeature.h>
#include <SceneFeature/SceneFeature.h>

Maho::Gameplay::FRenderSceneSnapshot Extract(Maho::FAssetGuid Texture)
{
    using namespace Maho;
    using namespace Maho::Gameplay;
    constexpr auto Dim = ESpaceDimType::Space2D;
    TGameplayFramework<Dim> Game;
    auto* Scene = Game.AddFeature<TSceneFeature<Dim>>();
    auto* Render = Game.AddFeature<TRenderFeature<Dim>>();
    if (!Scene || !Render || !Game.Initialize()) { return {}; }

    const auto Entity = Scene->SpawnNode({}, {});
    FSpriteComponent Sprite{};
    Sprite.Proxy.Texture = Texture;
    if (!Entity.IsValid() || !Game.GetRegistry().AddComponent(Entity, Sprite)
        || !Game.GetRegistry().AddComponent(Entity, FLightComponent{})
        || Game.Tick({}) != EGameplayTickResult::Success) { return {}; }
    return Render->Snapshot();
}
```

### 代理和增量更新

同一实体可挂载每种代理各一份，键为 `FEntity::Pack()` 和种类。宿主独立使用时自行提供非零的场景内对象标识。数组位置、遍历顺序和版本号都不能用来跨场景识别对象。替换资源时更新逻辑资产或版本，绘制端自行确保引用的资产内容在使用期间有效。

| 组件 | 代理内容 |
|---|---|
| `FSpriteComponent` | 必填纹理，另有 UV、颜色、帧号和可选材质 |
| `FStaticMeshComponent` | 必填网格，另有分段与可选材质 |
| `FSkeletalMeshComponent` | 网格、分段、可选材质及姿态标识和版本。空姿态、版本 0 表示绑定姿态。动态骨骼矩阵由项目同时冻结并提供 |
| `FLightComponent` | 方向光、点光或聚光，颜色、强度、范围和锥角 |
| `FCameraComponent` | 正交或透视，裁剪面、正交高度、纵向视角和视图掩码 |
| `FDecalComponent` | 必填材质，另有投射范围与不透明度 |

- 需要同维度的世界变换。未使用 SceneFeature 时由自己的系统在提取之前写入。没有包围盒时输出位于世界相对位置的点。重定位后配套读取快照的双精度 `Origin` 和代理的相对位置。
- `FRenderSortComponent` 从 SceneComponent 移入 RenderComponent。场景查询项保留 `FloorLayer`，绘制排序读取代理的 `SortingLayer` 和 `OrderInLayer`。没有显式排序时，2.5D 取楼层，其余维度取零。
- 将单个组件的 `VisibilityMask` 置零、移除它、移除世界变换、使分区失活或销毁实体，都会在下一次成功同步时撤下对应代理。重新激活、实体索引复用和删除事件环溢出都按本次更新末的实际状态处理。
- `GetOrder() == 100`。同步之前等待冲突的 ECS 任务。每个写入阶段重新取得可写指针或列，禁止跨提取点沿用旧指针写入。ECS 在取得写权限时记录版本，按块筛选候选项。只读查询使用 const 访问。统计中的提交数包含脏块内值未变化的候选代理。
- 首次成功同步前和解绑后取不到快照。批内有重复键、删除未知键、缺失必要资产或数值非法时整批失败，上次快照与同步游标保持不变。框架报告 `FeatureFailed` 后按框架契约关闭并重新初始化世界。

## 独立后端和图形交接

独立工具通过服务表 `Acquire<Maho::Gameplay::IRenderSceneService>()`，判空后调用 `CreateScene(Dim)`。用 `Apply({Origin, Upserts, Removals})` 同步一个批次，成功后取 `Snapshot()`。创建、更新、取快照和 `DestroyScene` 都在模块启动线程串行执行。服务借用必须覆盖销毁，停止期间只允许读取已有快照和释放实例。替代实现使用相同接口和逻辑名，由项目指定 `maho_link_plugins(MyApp ECS RenderScene OVERRIDES RenderScene=MyRenderScene)`。

默认实现只复制发生变化的页，每页最多 128 个代理。全量更新顺序与现有键一致时按页比较并替换。未发生变化时沿用原快照。项目可以在其他线程并发读取已交接的快照。所有实现都要通过调用方传入的分配函数创建快照和共享页，不能保留分配函数。调用 `Apply` 的代码必须常驻至最后一个强弱引用释放。不得让快照引用后端代码、可变 ECS、动画实例、GPU 句柄或未归还的服务借用。

图形宿主显式传入选定快照。在本图声明阶段用 `FRenderSceneGraphics::Publish` 发布一次，按项目需要用资产 GUID 和槽位绑定本图纹理、缓冲。后续绘制 Feature 用 `FindScene`、`FindTexture` 和 `FindBuffer` 读取。缺失、重复或跨图绑定由调用方检查处理。图内句柄只在所属图中使用，录制闭包按值捕获快照或提取值并声明 RDG 资源访问。完整例子见[独立图形消费和双框架交接测试](../../../../Tests/Integration/RenderSceneGraphicsTests.cpp)。

## 验收与性能

Windows x64 的 Development 动态链接和 Shipping 静态链接各通过 121/121。下列 7 项另在每种配置各重复 10 次，在独立的 MSVC 19.38 Development AddressSanitizer 构建各重复 4 次，均通过。未启用泄漏检测，本轮未运行其他平台。

- `Gameplay.RenderScene`、`Gameplay.RenderSceneReplacement` 使用同一套独立工具测试。默认后端与按键排序的替代实现各进行 1,000 批确定性随机变更，逐项比对参考模型和历史快照。另测非法批次回滚、停止拒绝写入、带借用卸载、卸载后读和释放强弱引用、再次装载。
- `Gameplay.RenderFeature`、`Gameplay.RenderFeatureReplacement` 复用相同调用方，覆盖三种维度、六种代理、层级、排序覆盖和回退、混合脏块、重定位、分区、实体换代、任务生产者、世界隔离、挂载失败、重新绑定和更新失败。
- `Graphics.RenderScene` 只接入图形消费者。`Graphics.RenderSceneE2E` 由两个不同维度的 Gameplay 世界生成快照，世界销毁后继续绘制交接验证。每次测试交替使用两份快照，按逻辑资产和精灵帧号选择上传源，通过 RDG 向离屏纹理传输并逐字节验证 8 次 GPU 回读，另测缺失资源时中止及下一张图恢复。该用例验证资源交接和传输，未做网格、光照或材质的画面验收。
- `Gameplay.RenderFeatureStress` 每个维度 32,768 个代理。空闲保持快照身份，单点更新仅复制 256 页中的 1 页。批量替换让删除事件环溢出，逐项核对完整集合和旧快照。使用 `ctest --preset windows-shipping -V -R Gameplay.RenderFeatureStress` 可复测。

下表为本机 Shipping 预热 1 轮、串行运行 11 轮后各轮中位数的中位数。每次计时覆盖预先写好世界变换后的 `Game.Tick`，只挂载 RenderFeature，无异步任务。计时包含 ECS 查询、代理同步和快照发布，排除生产者写入、实体创建与销毁、模型验证和 GPU 绘制。

| 每轮工况 | 次数 | 2D 精灵 | 3D 静态网格 |
|---|---:|---:|---:|
| 无变化 | 128 | 8.80 µs | 8.90 µs |
| 移动一个对象 | 64 | 33.80 µs | 31.85 µs |
| 全部移动 | 20 | 4.39 ms | 4.39 ms |
| 替换一半实体 | 4 | 12.62 ms | 12.29 ms |

本次布局单点写入会筛出同块的 120 个候选代理，后端复用其余页。一次替换 16,384 个实体时，完整对账会处理 32,768 个当前对象及 16,384 个待删除对象。大批流送仍应单独评估驱动线程的时间预算。
