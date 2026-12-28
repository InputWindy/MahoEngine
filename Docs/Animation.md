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
- `Step` 采用前一个关键帧。`Linear` 对位移和缩放分别插值，旋转使用 `FQuat::Slerp` 走短弧。`CopyPose` 按骨架顺序复制局部姿态，可按需输出父矩阵乘局部矩阵得到的模型空间矩阵。非空输出空间不足时整次失败且保持原值。应用负责逆绑定矩阵、实体世界变换与最终蒙皮。
- `Seek` 立即采样并结束过渡。循环时间环绕在 `[0, duration)`，单次播放钳制在两端。负速率支持倒放，单次倒放通常从片尾开始。零速率保持片段时钟。`SetPaused` 同时暂停片段与过渡时间。
- `Play` 会恢复播放。零过渡时间直接切换。正过渡时间让源、目标按各自速率推进，以经过时间占过渡时长的比例混合局部姿态。精灵帧在目标权重达到一半时切换。兼容条件是骨架 GUID、骨名、父子关系及是否包含精灵帧均一致。正时长过渡尚未结束时再次请求过渡会失败，可以直接切换。过渡期间 `SetPlayRate` 只修改目标速率。`bFinished` 表示目标单次片段按当前速率已到达端点。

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

[共用契约测试](../Tests/Integration/AnimationTests.cpp) 覆盖序列化后的关键帧、父子层级、三种维度、帧边界、反向播放、暂停、插值、无效输入、跨世界句柄、256 个并行创建与销毁的世界、32,768 次实例槽复用、启动注册冲突回滚和持借用停机。另有 Gameplay 驱动的实际接入测试。性能输出用于观察，不作为时间门槛。

```powershell
cmake --build --preset windows-development --target MahoAnimationTests MahoAnimationReplacementTests MahoAnimationGameplayTests --parallel 4
ctest --preset windows-development -R '^Gameplay[.]Animation' --repeat until-fail:10 --output-on-failure
```

Shipping 使用 `windows-shipping` 预设。Windows x64 两种配置均通过默认实现、替代实现和 Gameplay 接入三项测试，每项连续 10 次。下表记录各次 24 帧平均耗时的中位数，负载为 1,024 个实例，每个实例 32 条位置轨道，每条 33 个关键帧。只计 `Evaluate`，不包含矩阵输出、蒙皮或渲染。机器同时运行其他构建任务，数据仅供复查负载。

| Windows x64 | 默认二分查找 | 替代顺序查找 |
| --- | ---: | ---: |
| Development | 0.576 ms/帧 | 0.610 ms/帧 |
| Shipping | 0.903 ms/帧 | 0.948 ms/帧 |

另在独立 CMake 构建目录用实际插件目标、公开头和已有 Core 导出头交叉编译默认 Shipping 静态库。Linux x86_64 使用 Zig C++ 目标 GNU 2.31，Android arm64-v8a 使用 NDK 27.2.12479018 与 API 26。已核对目标文件架构，未在这两端重新链接完整应用或运行测试。macOS 和 iOS 尚待具备 Apple 工具链后验证。
