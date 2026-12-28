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
| `FStaticMeshComponent` | 网格和实例级材质槽覆盖 |
| `FSkeletalMeshComponent` | 网格、实例级材质槽覆盖、姿态标识和版本。空姿态、版本 0 表示绑定姿态。动态骨骼矩阵由项目同时冻结并提供 |
| `FLightComponent` | 方向光、点光或聚光，颜色、强度、范围和锥角 |
| `FCameraComponent` | 正交或透视，裁剪面、正交高度、纵向视角和视图掩码 |
| `FDecalComponent` | 必填材质，另有投射范围与不透明度 |
| `FLandscapeComponent` | 一块地形，`Proxy` 保存高度图、材质、可选权重图、横纵网格数和 LOD 约束 |
| `FInstancedStaticMeshComponent` | 同一静态网格的一个实例区间，包含流标识、起点、数量、版本、批次材质覆盖和 LOD 约束 |
| `FFoliageComponent` | 植被批次，与实例化静态网格共用实例数据契约，拥有独立的代理键和材质覆盖 |
| `FDynamicMeshComponent` | 运行时网格标识、非零几何版本、材质覆盖和 LOD 约束 |
| `FSplineMeshComponent` | 一个沿局部曲线段变形的静态网格、材质覆盖和 LOD 约束 |
| `FHLODComponent` | 已合并的静态网格、源簇标识、层级、材质覆盖和网格自身的 LOD 约束 |

- 需要同维度的世界变换。未使用 SceneFeature 时由自己的系统在提取之前写入。没有包围盒时输出位于世界相对位置的点。重定位后配套读取快照的双精度 `Origin` 和代理的相对位置。
- `FRenderSortComponent` 从 SceneComponent 移入 RenderComponent。场景查询项保留 `FloorLayer`，绘制排序读取代理的 `SortingLayer` 和 `OrderInLayer`。没有显式排序时，2.5D 取楼层，其余维度取零。
- 将单个组件的 `VisibilityMask` 置零、移除它、移除世界变换、使分区失活或销毁实体，都会在下一次成功同步时撤下对应代理。重新激活、实体索引复用和删除事件环溢出都按本次更新末的实际状态处理。
- `GetOrder() == 100`。同步之前等待冲突的 ECS 任务。每个写入阶段重新取得可写指针或列，禁止跨提取点沿用旧指针写入。ECS 在取得写权限时记录版本，按块筛选候选项。只读查询使用 const 访问。统计中的提交数包含脏块内值未变化的候选代理。
- 首次成功同步前和解绑后取不到快照。批内有重复键、删除未知键、缺失必要资产或数值非法时整批失败，上次快照与同步游标保持不变。框架报告 `FeatureFailed` 后按框架契约关闭并重新初始化世界。

### 代理与实例的渲染意图

每个渲染组件的 [`FRenderIntent`](Public/Types/RenderScene/RenderIntent.h) 随代理按值发布。同一实体上的多个代理可以分别设置。默认允许全部六项。每项只表示允许参与，具体工作由消费它的图形 Feature 根据视图、光源、材质和管线决定。

| 参与项 | 允许的行为 |
|---|---|
| `MainView` | 在主视图绘制 |
| `Capture` | 在采集视图绘制 |
| `CastShadow` | 参与投影，主视图不可见的物体仍可能投影到画面内 |
| `ReceiveShadow` | 在着色时接收阴影 |
| `ContributeGI` | 为间接光提供场景内容 |
| `VertexDisplacement` | 执行材质声明的顶点位移 |

`VisibilityMask` 仍表示可见层。组件掩码为零会撤下代理。清空 `Intent.Flags` 会保留代理和对象标识，使同批次中的实例仍能单独开启参与项。未知位会使在用代理的整批提交失败，历史快照保持不变。

实例化静态网格和植被使用 `FMeshInstance::Intent` 逐项覆盖批次意图。未指定的位继承批次值，显式允许和显式禁止均优先于批次。一个实例的有效层为 `Proxy.VisibilityMask & Item.VisibilityMask`，交集为空时保留流内索引。实例掩码不能添加批次没有的层。

```cpp
using namespace Maho::Gameplay;
using E = ERenderParticipation;
FFoliageComponent Trees{};
Trees.Intent.Set(E::CastShadow, false);
Trees.VisibilityMask = 0b011;

FMeshInstance Items[3]{};
Items[1].Intent.Set(E::CastShadow, true);
Items[2].Intent.Set(E::MainView, false);
Items[2].VisibilityMask = 0b110;
```

这三株树可共用网格和材质。第二株恢复投影，第三株只在层 `0b010` 参与采集。消费实例流时先检查 `Item.IsValid()`，再用 `Item.Intent.Resolve(Proxy.Intent)` 取得最终意图。覆盖值的 `Mask` 只允许已定义的位，`Flags` 只能包含 `Mask` 选中的位。只改批次意图时沿用原实例流，修改任一实例的意图或可见层时更新流版本。

### 网格和材质槽

一个网格组件对应一个代理。网格资产的 `MaterialSlots` 记录槽名和默认材质，各 LOD 的 Section 通过 `MaterialSlot` 引用同一张表。多个 Section 可以共用一个槽。Gameplay 只指定网格和覆盖，不选 LOD，也不拆分 Section。

在驱动线程上等待冲突的 ECS 任务结束后，通过已挂载的 RenderFeature 修改实例。以下两行分别给同一实体上的两种组件设置材质。

```cpp
if (!Render->SetMaterial<FStaticMeshComponent>(Entity, 0, Paint)) { return false; }
if (!Render->SetMaterial<FSkeletalMeshComponent>(Entity, 1, Cloth)) { return false; }
```

- `ClearMaterial<T>(Entity, Slot)` 恢复单槽默认值，`SetMaterials<T>(Entity, {})` 清空全部覆盖。`GetMaterials<T>` 只返回显式覆盖。复制组件数据不会复制实例覆盖，需用 `SetMaterials<T>(Target, Render->GetMaterials<T>(Source))` 显式赋值。
- ECS 组件保留可平凡复制的绑定键，覆盖按世界、实体代次和组件类型隔离。隐藏、分区休眠保留绑定。同步时网格已替换或组件已重置会清理旧绑定。快照持有不可变的稀疏表，后续编辑不影响已发布的代理。独立后端调用方可直接设置代理的 `OverrideMaterials`，创建共享表的代码须常驻至最后一份引用释放。
- 槽号从 0 开始，写入时检查 4096 个槽的上限和材质 GUID。管线选定 LOD 后，将代理和对应资产的元数据交给 `FRenderSceneGraphics::ResolveSections`。它检查实际槽数并逐段优先选用实例覆盖，其次使用资产默认值。实际越界、段范围非法或所需材质缺失时返回失败并清空输出。
- Mesh 格式升级至版本 2，旧网格需要重新烘焙。`.meta` 的 `defaultMaterials` 按导入槽序填写 GUID 或 `null`，末尾未指定的槽可省略。编译缓存校验外部依赖内容，包括 OBJ 引用的 MTL。当前骨骼网格编译器只生成 LOD 0。

### 实例流、动态网格与样条

若需要跨发布的运动历史，在每个实例上填写 `Items[i].Identity = {StableIndex, Generation}`。在同一场景、代理和逻辑流内保持稳定，换占用者时更新非零代数。不要让旧身份重新指向另一个对象。移动、换序和压紧只改变数据行及内容版本。全零表示匿名，仍可独立绘制，跨包时无法匹配旧实例。重复的已知身份会被默认几何后端拒绝。详见[对象身份与历史连续性](../../../../Docs/RenderHistory.md)。

实例化静态网格和植被通过 [FMeshInstanceRange](Public/Types/RenderScene/MeshInstances.h) 引用同一格式的冻结实例流。组件和代理只携带区间。单个实例的变换相对批次，项目须提供覆盖完整批次的世界包围盒。实例流内容变化时更新版本，并保留旧版本直到所有使用者结束。区间必须非空，最后一个绝对索引须能用 32 位无符号整数表示。

若同一批中只有局部变换变化，生产方可以随新快照冻结 [FMeshInstanceTransformChange](Public/DrawTypes/RenderScene/RenderSceneTypes.h) 数组。每条记录包含代理键、带代数的实例身份和替换后的完整局部变换。它们仅描述本次相对于直接前态的变更。仍需更新代理的流版本与覆盖范围。多个代理引用同一段流时，对每个受影响的代理分别提交。未列出的实例及其他字段全部沿用，生产方负责保证清单完整。更新身份、顺序、实例数、变换以外的属性或资产时提供新全流。消费方错过发布、无法确认前态或不支持该操作时也要能取得完整输入。

```cpp
FInstancedStaticMeshComponent Lamps{};
Lamps.Mesh = LampMesh;
Lamps.Instances = {StreetStream, 16, 32, Revision};
if (!Registry.AddComponent(Entity, Lamps)) { return false; }
if (!Render->SetMaterial<FInstancedStaticMeshComponent>(Entity, 0, Brass)) { return false; }
if (!Items[17].OverrideMaterials.SetMaterial(0, Steel)) { return false; }
```

示例中 `Items` 是冻结前的完整实例数组，长度至少为 48。交接时一并冻结数组和版本。渲染侧调用 `ResolveSections` 可取批次材质，调用 `ResolveInstanceSections` 则传入 `FMeshInstanceStreamView{StreetStream, Revision, Items}` 和批内下标。批内下标 1 对应数组下标 17，槽 0 使用 Steel，其余实例默认使用 Brass。每个槽按单实例覆盖、批次覆盖、资产默认值的顺序解析。视图只在同步调用期间借用，GPU 管线可直接消费匹配的冻结流。

动态网格由生产方以 `Mesh` 和 `GeometryRevision` 标识同一版元数据、顶点和索引。任意一项改变时发布新版本。同一逻辑网格更新版本会保留覆盖，若改变槽语义须显式重设覆盖或换用新的逻辑标识。通过 `ResolveSections(Proxy, FDynamicMeshView{Id, Revision, Meta}, Level, Sections)` 检查标识和版本，错误版本会清空输出并失败。

样条组件的 `Segment` 以局部坐标保存三次 Hermite 曲线的端点、对归一化参数的切线、两端滚转弧度与源网格前向轴。默认沿 X 轴。组件值随快照复制。项目提供覆盖变形结果的场景包围盒，曲线求值和顶点变形由管线完成。

### 按视图选取 LOD

七种网格组件直接设置 `Lod`。地形使用 `Proxy.Lod`。0 代表最精细一级。`Min` 和 `Max` 指定闭区间，设为同一值即可锁定级别。`Bias` 为正时降低细节，为负时提高细节。快照中只保存这些约束，同一份快照可供主相机和反射探针分别选级。

管线可以自行选级，或用图形适配器的屏幕覆盖率规则。该规则要求资产各级 `ScreenSizeHint` 为正且严格递减，从第 1 级起，覆盖率小于或等于阈值时进入该级。随后应用偏移，再限制到实例区间和资产可用级别的交集。无交集或输入非法时返回空。管线独立检查资源驻留，`ResolveSections` 拒绝区间外的级别。

```cpp
const auto Level = FRenderSceneGraphics::SelectMeshLod(Proxy.Lod, Mesh, ScreenSize);
if (!Level || !FRenderSceneGraphics::ResolveSections(Proxy, Mesh, *Level, Sections))
{
    return false;
}
```

- 地形网格数按四边形计，两个方向均须大于零。管线根据地形数据决定分块细节和边缘衔接。项目为地形和植被提供覆盖完整范围的场景包围盒。
- 实例化静态网格与植被每批一个代理，同一批内可以按实例分别选级。
- HLOD 的 `Cluster` 是项目分配的非零源簇标识。`Layer` 表示聚合层级。项目按 WorldPartition 的激活结果管理源分区和代理分区，RenderFeature 只提取活跃实体。渲染管线仍可为已激活的合并网格选级。

## 独立后端和图形交接

独立工具通过服务表 `Acquire<Maho::Gameplay::IRenderSceneService>()`，判空后调用 `CreateScene(Dim)`。用 `Apply({Origin, Upserts, Removals})` 同步一个批次，成功后取 `Snapshot()`。创建、更新、取快照和 `DestroyScene` 都在模块启动线程串行执行。服务借用必须覆盖销毁，停止期间只允许读取已有快照和释放实例。替代实现使用相同接口和逻辑名，由项目指定 `maho_link_plugins(MyApp ECS RenderScene OVERRIDES RenderScene=MyRenderScene)`。

默认实现只复制发生变化的页，每页最多 128 个代理。全量更新顺序与现有键一致时按页比较并替换。未发生变化时沿用原快照。项目可以在其他线程并发读取已交接的快照。所有实现都要通过调用方传入的分配函数创建快照和共享页，不能保留分配函数。调用 `Apply` 的代码必须常驻至最后一个强弱引用释放。不得让快照引用后端代码、可变 ECS、动画实例、GPU 句柄或未归还的服务借用。

### 读取相邻快照的变化

消费端保留自己上次接纳的快照 `Base`，用 `Current->ChangesSince(Base)` 获取只读变更。返回的 `span` 借用当前快照的存储。调用方须保留两份快照，按各自索引读取所依赖的输入。多次查询不会消费变化。

- 同一份快照返回空范围。直接前态与当前快照间，每个新增、删除、改值或迁址的键只出现一次。记录没有顺序保证。新增行的 `IsAddition()` 为真，只能读取 `(*Current)[Row.After]`。删除行的 `IsRemoval()` 为真，只能读取 `(*Base)[Row.Before]`。缺席端的下标为 `FRenderProxyChange::Missing`。
- 两端都存在时，使用 `Row.Key` 核对身份。索引变化可以仅是压缩迁址。按需比较前后变换、包围盒、载荷、可见层和意图。即使记录为空也要单独比较 `Origin`。资产、实例流和材质的外部内容需要消费端另行跟踪。
- 缺少前态、跨场景、跳版本或无法确认关系时返回 `std::nullopt`，需重新检查完整输入。更新失败保持原有快照和变更信息，绘制失败由消费端保留自己的有效基准。不得只按相同修订号复用结果。
- 后端发布前用 `FRenderScenePacket::SetChanges` 记录端点和变更。两个端点使用弱引用，快照不会保留祖先链。默认后端在既有写入和删除压缩时记录索引，稀疏编辑不额外遍历全部代理。按键排序的工具实现通过合并新旧有序序列得出相同语义。

图形宿主显式传入选定快照。在本图声明阶段用 `FRenderSceneGraphics::Publish` 发布一次，按项目需要用资产 GUID 和槽位绑定本图纹理、缓冲。后续绘制 Feature 用 `FindScene`、`FindTexture` 和 `FindBuffer` 读取。缺失、重复或跨图绑定由调用方检查处理。图内句柄只在所属图中使用，录制闭包按值捕获快照或提取值并声明 RDG 资源访问。完整例子见[独立图形消费和双框架交接测试](../../../../Tests/Integration/RenderSceneGraphicsTests.cpp)。

## 多材质槽改造前的验收与性能基线

Windows x64 的 Development 动态链接和 Shipping 静态链接各通过 121/121。下列 7 项另在每种配置各重复 10 次，在独立的 MSVC 19.38 Development AddressSanitizer 构建各重复 4 次，均通过。未启用泄漏检测，本轮未运行其他平台。

- `Gameplay.RenderScene`、`Gameplay.RenderSceneReplacement` 使用同一套独立工具测试。默认后端与按键排序的替代实现各进行 1,000 批确定性随机变更，逐项比对参考模型和历史快照。检查 64 种批次意图与 729 种实例覆盖组合、未知位和非法批次回滚、停止拒绝写入、带借用卸载、卸载后读和释放强弱引用、再次装载。
- `Gameplay.RenderFeature`、`Gameplay.RenderFeatureReplacement` 复用相同调用方，覆盖三种维度、六种代理、层级、排序覆盖和回退、混合脏块、重定位、分区、实体换代、任务生产者、世界隔离、挂载失败、重新绑定和更新失败。
- `Graphics.RenderScene` 只接入图形消费者。`Graphics.RenderSceneE2E` 由两个不同维度的 Gameplay 世界生成快照，世界销毁后继续绘制交接验证。每次测试交替使用两份快照，按逻辑资产和精灵帧号选择上传源，通过 RDG 向离屏纹理传输并逐字节验证 8 次 GPU 回读，另测缺失资源时中止及下一张图恢复。该用例验证资源交接和传输，未做网格、光照或材质的画面验收。
- `Gameplay.RenderFeatureStress` 每个维度 32,768 个代理。空闲保持快照身份，单点修改变换或参与意图仅复制 256 页中的 1 页。单项意图修改单独以 `one_intent` 计时。批量替换让删除事件环溢出，逐项核对完整集合和旧快照。使用 `ctest --preset windows-shipping -V -R Gameplay.RenderFeatureStress` 可复测。

下表记录引入渲染意图前的历史基线。本机 Shipping 预热 1 轮、串行运行 11 轮后取各轮中位数的中位数。每次计时覆盖预先写好世界变换后的 `Game.Tick`，只挂载 RenderFeature，无异步任务。计时包含 ECS 查询、代理同步和快照发布，排除生产者写入、实体创建与销毁、模型验证和 GPU 绘制。

| 每轮工况 | 次数 | 2D 精灵 | 3D 静态网格 |
|---|---:|---:|---:|
| 无变化 | 128 | 8.80 µs | 8.90 µs |
| 移动一个对象 | 64 | 33.80 µs | 31.85 µs |
| 全部移动 | 20 | 4.39 ms | 4.39 ms |
| 替换一半实体 | 4 | 12.62 ms | 12.29 ms |

上述历史布局单点写入会筛出同块的 120 个候选代理，后端复用其余页。一次替换 16,384 个实体时，完整对账会处理 32,768 个当前对象及 16,384 个待删除对象。大批流送仍应单独评估驱动线程的时间预算。
