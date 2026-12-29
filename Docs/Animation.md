# Animation 使用与验收

[公共接口](../Plugins/Gameplay/Features/AnimationFeature/Public/Backend/Animation/IAnimation.h)提供按世界隔离的片段、播放实例、精灵帧和骨骼姿态。应用通过 `maho_link_plugins(MyApp Animation)` 选用逻辑模块，消费者只链接 `Maho::Animation`。插件运行时无其他插件依赖。`Maho::Asset` 提供 [AssetFormat 值类型](../Plugins/Asset/Public/Asset/AssetFormat.h)，项目自行决定如何读取资源。默认实现完全使用 Maho 和标准 C++，没有平台分支、图形设备或常驻工作线程。

## 从一个精灵开始

下面的函数在已选用 Animation 的应用中执行一次采样。连续播放时应把服务借用、世界和实例保留到最后一次使用结束。在 Gameplay 中直接使用框架持有的世界。

```cpp
#include <Animation/IAnimation.h>

bool SampleSprite(std::uint32_t& Frame)
{
    using namespace Maho;
    auto Service = GetAnimationService();
    if (!Service) { return false; }
    auto* World = Service->CreateWorld({ESpaceDimType::Space2D, 64, "Sprites"});
    if (!World) { return false; }
    constexpr FAnimSpriteKey Keys[] = {{0, 7}, {0.25f, 8}, {0.5f, 9}};
    const auto Clip = World->RegisterClip({1, {}, {}, Keys});
    const auto Instance = World->CreateInstance(Clip);
    FSimulationClock Clock{};
    Clock.DeltaTime = 0.25;
    World->Evaluate(Clock);
    FAnimPlaybackState State{};
    const bool Ok = World->GetPlayback(Instance, State) && State.bHasSprite;
    if (Ok) { Frame = State.SpriteFrame; } // 8
    return Service->DestroyWorld(World) && Ok;
}
```

接入玩法世界时，链接 `Maho::AnimationFeature`，通过 `maho_link_plugins(MyApp ECS Animation)` 选用两个模块。用 `Game.AddFeature<FAnimationFeature>()` 挂载，初始化世界后注册片段并设置 `FAnimationComponent`。Feature 负责每次 Tick 的求值，通过 `GetWorld()` 可访问所属世界。帧号到纹理区域的对应关系由项目或渲染插件处理。用例见[组件与决策联合测试](../Tests/Integration/DecisionFeatureTests.cpp)。

## 资源与姿态

通过 `FAnimationFeature::CopyPose` 取姿态时，驱动方先同步组件访问。取样会核对实体身份、分区和最近一次成功求值的输入。修改片段、重启请求、起始位置、速率、循环或暂停后，须等待同步成功再读取。拒绝时不写输出。单独修改下次切换才使用的 `BlendSeconds` 不影响当前姿态。同 Tick 删加相同输入保留播放进度，显式重启需递增 `Request`。

| 维度 | 允许的局部姿态 |
| --- | --- |
| 2D | XY 位移、绕 Z 轴旋转、XY 缩放，Z 位移为零且 Z 缩放为一 |
| 2.5D | XY 平面运动、独立 Z 高度、绕 Z 轴旋转、XYZ 缩放 |
| 3D | XYZ 位移、任意有效四元数、XYZ 缩放 |

`FAnimClipDesc` 接受 `FSkeletonAssetData::Bones`、`FAnimationClipTrackPayload::Channels` 和可选的离散精灵帧。将 `FAnimationClipMeta::DurationSeconds`、`SkeletonGuid` 原样传入。当前 [MeshCompiler](../Tools/AssetCompiler/Private/MeshCompiler.cpp) 输出的关键帧时间已经换算为秒。调用方先核对实际骨架 GUID、元数据通道数与解码结果，再提交注册。每个世界只需注册一次片段，多个实例共享只读数据。输入数组在注册返回后即可释放。

- 片段时长必须为有限正数。每条轨道的时间严格递增，取值在零与片段时长之间，包含两个端点。首尾之外保持端点值。没有骨骼的片段必须包含精灵帧。
- 父骨索引须先于子骨，根为 `-1`。非空骨名唯一。通道用有效骨索引定位，或指定 `-1` 并按名称查找。重名、重复绑定、非法父索引、非有限值、零或近零四元数、超出当前维度的变换都会拒绝注册。缺少的分量回退到局部静止姿态。
- `Step` 采用前一个关键帧。`Linear` 对位移和缩放分别插值，旋转使用 `FQuat::Slerp` 走短弧。`CopyPose` 按骨架顺序复制局部姿态，可按需输出父矩阵乘局部矩阵得到的模型空间矩阵。非空输出空间不足时整次失败且保持原值。直接使用采样接口时由调用方应用逆绑定，玩法世界也可选用下述接线。
- `Seek` 立即采样并结束过渡。循环时间环绕在 `[0, duration)`，单次播放钳制在两端。负速率支持倒放，单次倒放通常从片尾开始。零速率保持片段时钟。`SetPaused` 同时暂停片段与过渡时间。
- `Play` 会恢复播放。零过渡时间直接切换。正过渡时间让源、目标按各自速率推进，以经过时间占过渡时长的比例混合局部姿态。精灵帧在目标权重达到一半时切换。兼容条件是骨架 GUID、骨名、父子关系及是否包含精灵帧均一致。正时长过渡尚未结束时再次请求过渡会失败，可以直接切换。过渡期间 `SetPlayRate` 只修改目标速率。`bFinished` 表示目标单次片段按当前速率已到达端点。

## 向 RenderFeature 交付蒙皮矩阵

只选用 Animation 或 Render 时，两者仍可独立构建。需要自动交付时链接 `Maho::AnimationSkin`，用 `maho_link_plugins(MyApp ECS Animation RenderScene)` 选择运行模块。通过 [MakeAnimationSkin](../Plugins/Gameplay/Features/RenderFeature/Public/AnimationSkin/RenderFeature/AnimationSkin.h) 指定同一个世界的动画提供者。该选项声明 Animation 为 Render 的必需前置，驱动线程先完成动画求值，再从同步后的组件提取渲染快照。外置 Animation 实例须覆盖 Render 的挂接期。

```cpp
#include <GameplayFramework/GameplayFramework.h>
#include <RenderFeature/AnimationSkin.h>
#include <SceneComponent/SceneComponents.h>

bool AddActor(Maho::TGameplayFramework<Maho::ESpaceDimType::Space3D>& Game,
              Maho::FAssetGuid MeshId, const Maho::FMeshAssetMeta& Mesh,
              Maho::FAssetGuid ClipId, const Maho::FAnimClipDesc& Clip)
{
    using namespace Maho;
    using namespace Maho::Gameplay;
    if (!MeshId.IsValid() || !Mesh.bIsSkinned || !Mesh.SkeletonGuid.IsValid()
        || Mesh.SkeletonGuid != Clip.SkeletonGuid || Clip.Skeleton.empty()) { return false; }
    auto* Animation = Game.AddFeature<FAnimationFeature>();
    if (!Animation) { return false; }
    auto* Render = Game.AddFeature<TRenderFeature<ESpaceDimType::Space3D>>(MakeAnimationSkin(*Animation));
    if (!Render || !Game.Initialize() || !Animation->RegisterClip(ClipId, Clip)) { return false; }
    FSkeletalMeshComponent Skin{};
    Skin.Mesh = MeshId;
    Skin.AnimationSkeleton = Mesh.SkeletonGuid;
    const auto Actor = Game.GetRegistry().CreateEntity(
        FWorldTransform3DComponent{}, Skin, FAnimationComponent{ClipId});
    return Actor.IsValid() && Game.Tick({}) == EGameplayTickResult::Success && Render->Snapshot();
}
```

上例另链接 `Maho::SceneComponent` 并直接写入世界变换。实际项目可由 Scene 提供变换，并用 `FSceneBoundsComponent` 给出覆盖全部变形范围的世界包围盒。网格与骨架资源的加载、材质和顶点流仍由项目提供。

| 同一实体上的设置 | 成功快照中的结果 |
| --- | --- |
| `AnimationSkeleton` 留空 | 原样沿用手工 `Pose` 和 `PoseRevision`，外部管理骨矩阵。二者均为空时使用绑定姿态。 |
| 填入网格的 `SkeletonGuid`，有动画组件 | 读取对应实例的模型空间姿态。每根骨骼输出列主序 `Model[i] * InverseBind[i]`，实体世界变换单独保留。 |
| 填入骨架，动画组件缺失或上帧之后被移除 | 留下网格，清空姿态 ID、版本和矩阵表。GPUDriven 按绑定姿态使用单位矩阵。 |
| 分区休眠、实体销毁、网格移除、可见掩码清零或丢失世界变换 | 撤下代理，释放本次挂接持有的该表缓存。休眠会释放动画实例，重新激活后从起始输入生成新实例。 |

指定自动交付的可见网格需要已挂接的姿态来源，手工 `Pose` 和 `PoseRevision` 必须留空。骨架不符、已修改但尚未同步的播放输入、无骨骼的片段、无效矩阵或场景提交失败时，Render 保留上一份快照与缓存。框架遇到失败帧后须关闭世界。独立驱动者可在修复被拒绝的渲染批次后重试。已经成功的动画推进仍然有效。

`FAnimationFeature::RegisterClip` 按有效骨架 GUID 为有骨骼的片段保留一份逆绑定表。共用骨架期间，骨数、逐项骨名、父索引及逆绑定矩阵必须一致。最后一个引用该骨架的片段注销后，可以按同一 GUID 注册不同的逆绑定。注册时检查逆绑定，交付时再次检查相乘后的矩阵，要求有限、仿射且线性部分可逆。GPUDriven 构建时还会对照真实网格元数据、骨索引和顶点权重检查兼容性。无渲染项目无需链接此接线或 Graphics，也不会为渲染计算模型矩阵。

`FAnimPlaybackState::PoseRevision` 和 `FAnimationComponent::PoseRevision` 是实例内的只读版本。骨架初次采样为 1，局部姿态改变或切换目标片段时递增。静止轨道、暂停或相同姿态的重复采样可复用旧表。精灵片段和计数耗尽返回 0，不能用于自动蒙皮。渲染代理的 `Pose` 编入实例索引与完整代次，高 32 位 `0x534b494e` 供此接线使用。项目应将其视为当前提供方装载期内的临时键，跨世界重建或回放后重新获取。仅凭实体编号、帧号或版本号均无法定位姿态。

驱动方的 `GetSkinSample` 同时核对所属注册表、实体、活动分区、骨架和采样输入。实例由 Animation 管理，调用方仅借用其身份，逆绑定视图只在下一次修改之前有效。跨帧消费请保留 `FRenderSceneSnapshot` 或代理中的 `shared_ptr<const FSkinPalette>`。已发布的骨矩阵可以在世界销毁后继续读取。ECS 内只保留身份、播放和版本等值数据。

### 向 GPUDriven 提交

消费端可单独链接 `Maho::AnimationSkinGPUDriven`，包含 [AnimationSkinGPUDriven.h](../Plugins/Gameplay/Features/RenderFeature/Public/SkinGraphics/RenderFeature/AnimationSkinGPUDriven.h)。`FAnimationSkinSources` 持有对应场景，按快照组装引用现有矩阵的 `FPoseSource` 视图。场景不变时可复用。以下代码假定 `Input` 已包含网格等其他输入，所有动画代理均来自上述接线。

```cpp
const Maho::Gameplay::FAnimationSkinSources Sources(Render->Snapshot());
Input.Snapshot = Sources.Snapshot();
Input.Poses = Sources.Poses();
const auto Scene = Backend->Build(Input, Error);
```

视图的寿命由 `Sources` 覆盖到同步 `Build` 返回。混用手工姿态时，调用方把外部矩阵视图和 `Sources.Poses()` 合并到同一数组，并保持各自所有者存活。每个姿态 ID 和版本组合只传入一次。

## 生命周期与成本

服务支持并发创建和销毁不同世界。每个世界由一个调用方串行驱动。需要并行处理多个世界时可使用 `Runtime/Async` 并在销毁前等待相关任务完成。每次访问都需由服务借用覆盖。世界指针和名称视图在世界销毁后失效。片段和实例句柄限本次模块装载、所属世界与有效代次内使用。

同一世界内所有存活实例的索引唯一，含直接创建及 Feature 托管的实例。复用槽位必须换代。默认与替代实现分别使用两个跨世界的 64 位原子计数器签发片段标识和实例代次。最大值可以签发一次，耗尽后拒绝对应创建，旧句柄不会再次生效。模块重载后必须重新取得句柄。编译期检查 32 位边界和 64 位耗尽，[契约测试](../Tests/Integration/AnimationTests.cpp) 检查低 32 位相同的错误代次、跨世界重建和 16,384 次销毁再创建。

停止请求通过原子开关关闭工作入口。已持借用可以读取、销毁实例、注销片段和销毁世界，不能创建或继续推进。片段仍在使用时注销失败。服务未注册成功时由 RAII 回收实例。管理器确认借用全部归还后才执行同步收尾并回收剩余世界。

默认实现在注册时验证并复制轨道。单条轨道通过二分搜索定位前后关键帧，过渡期采样两份局部姿态。只有请求模型矩阵才执行层级矩阵乘法。可使用 `OVERRIDES Animation=TestAnimationLinear` 验证短轨道顺序查找的替代构建，调用方与逻辑名保持一致。

世界把需要推进的实例放在活跃句柄表前段。播放、暂停、定位和调速时按需交换位置。未暂停且处于过渡中的实例即使目标零速也要推进混合。零速或已结束且无过渡的实例保留槽位，不参与逐帧遍历。`Evaluate` 无逐帧分配，返回本次所有推进的句柄，包括刚结束的最后一次采样。每个句柄出现一次，顺序不保证。视图仅可借用到下一次世界修改或销毁。

Feature 合并变更块中的实体和实际推进的托管实例，按完整代次核对、去重后回读。只写有变化的输出。独立实例照常推进，不会误写 ECS。`FAnimationFeature::GetLastSyncStats()` 统计口径与 [AI](AI.md#变化传播与成本) 相同，`Evaluated` 表示本次推进数量。每个托管实例增加反查记录，临时候选数组复用历史容量。16,384 个实例的稀疏回归覆盖仅一条运动轨迹和大量暂停、已结束的对象。

## 来源和边界

对照 [Maho2 固定版本 AnimationModule.cpp](https://github.com/InputWindy/Maho2/blob/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/Animation/Private/AnimationModule.cpp) 的骨架、序列、姿态采样与混合入口。当前接口以世界和实例管理状态。蒙太奇、IK、姿态检索、动画图、根运动提取与事件通知不在本次实现范围内。

轨道和层级计算参考 Khronos 的 [动画采样](https://github.khronos.org/glTF-Tutorials/gltfTutorial/gltfTutorial_007_Animations.html) 与 [节点变换](https://github.khronos.org/glTF-Tutorials/gltfTutorial/gltfTutorial_004_ScenesNodes.html)。按时间权重过渡的取舍参考 [ozz-animation 官方混合示例](https://guillaumeblanc.github.io/ozz-animation/samples/blend/)。未引入这些项目的运行库。

## 验收

### 蒙皮接线

[AnimationSkinTests](../Tests/Integration/AnimationSkinTests.cpp) 通过真实 ECS 世界验证层级采样与非交换的逆绑定乘法、双实例、片段过渡、静止轨道、版本更新、失效与重试、分区切换、同 ID 重新绑定、世界重建和旧快照。默认构建还使用 GPUDriven 的 CPU 构建器核对批次矩阵，验证移除动画后回到单位矩阵，以及错配骨架和骨数不足被拒绝。替代构建用顺序查找采样器且不引入 Graphics。这里未运行图形设备或核对最终像素。

```powershell
cmake --build --preset windows-development --parallel 4 --target MahoAnimationSkinTests MahoAnimationSkinReplacementTests
ctest --preset windows-development -R '^Gameplay[.]Animation[.]Skin' --repeat until-fail:10 -V
```

Windows x64 Development 与 Shipping 均通过 Animation、DecisionFeatures、RenderFeature、RenderScene 和 GPUDrivenBackend 相关回归共 13 项。每套配置的两个新用例各连续通过 10 次。下表以毫秒为单位，记录 10 次测量中每次连续 24 帧平均耗时的中位数。负载为 1,024 个实例，每个实例 32 根串联骨骼，每根骨骼两个位移键。计时从玩法 Tick 开始，包含求值、组件回写、矩阵计算和场景快照提交，不含 GPUDriven 构建。环境有其他并行构建任务，耗时仅供观察。

| 配置与采样器 | 全部活动 | 单个活动 | 全部暂停 |
| --- | ---: | ---: | ---: |
| Development 默认 | 3.404 | 0.0079 | 0.0002 |
| Development 替代 | 3.449 | 0.0090 | 0.0002 |
| Shipping 默认 | 4.750 | 0.0096 | 0.0003 |
| Shipping 替代 | 3.817 | 0.0091 | 0.0002 |

测试逐帧断言上述三种场景下的求值数、回读数、组件写入数和 `LastNewPalettes` 分别等于 1,024、1、0。全停稳定后不访问渲染候选实体，快照保持同一对象。单个活动时仍可能检查所在 ECS 块内的其他实体。

### 独立动画采样

[共用契约测试](../Tests/Integration/AnimationTests.cpp) 覆盖序列化后的关键帧、父子层级、三种维度、帧边界、反向播放、暂停、插值、无效输入、跨世界句柄、256 个并行创建与销毁的世界、32,768 次实例槽复用、启动注册冲突回滚和持借用停机。另有 Gameplay 驱动的实际接入测试。性能输出用于观察，不作为时间门槛。

```powershell
cmake --build --preset windows-development --target MahoAnimationTests MahoAnimationReplacementTests MahoAnimationGameplayTests --parallel 4
ctest --preset windows-development -R '^Gameplay[.]Animation([.](Alternative|Framework))?$' --repeat until-fail:10 --output-on-failure
```

Shipping 使用 `windows-shipping` 预设。Windows x64 两种配置均通过默认实现、替代实现和 Gameplay 接入三项测试，每项连续 10 次。下表记录各次 24 帧平均耗时的中位数，负载为 1,024 个实例，每个实例 32 条位置轨道，每条 33 个关键帧。只计 `Evaluate`，不包含矩阵输出、蒙皮或渲染。机器同时运行其他构建任务，数据仅供复查负载。

| Windows x64 | 默认二分查找 | 替代顺序查找 |
| --- | ---: | ---: |
| Development | 0.576 ms/帧 | 0.610 ms/帧 |
| Shipping | 0.903 ms/帧 | 0.948 ms/帧 |

另在独立 CMake 构建目录用实际插件目标、公开头和已有 Core 导出头交叉编译默认 Shipping 静态库。Linux x86_64 使用 Zig C++ 目标 GNU 2.31，Android arm64-v8a 使用 NDK 27.2.12479018 与 API 26。已核对目标文件架构，未在这两端重新链接完整应用或运行测试。macOS 和 iOS 尚待具备 Apple 工具链后验证。
