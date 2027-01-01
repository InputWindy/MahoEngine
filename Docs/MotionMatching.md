# Motion Matching 运行时姿态匹配

例如行走和跑步片段都出现右脚抬起的姿态，单看位置不能判断运动方向。匹配器同时比较选定骨骼的位置、速度、旋转和项目期望的未来根轨迹。输出是片段 GUID 和采样时间。角色移动、运动目标、动作标签含义及混合时长由项目决定。

## 装配

| 场景 | 构建目标 | 运行时模块 |
|---|---|---|
| 只依赖匹配契约，注入项目的只读数据库 | `Maho::MotionMatchingInterface` | 接口本身无模块 |
| 从已有骨骼片段构建默认库并查询 | `Maho::MotionMatching` | 构建时使用 `Animation` |
| 把匹配结果接入 Gameplay 播放 | `Maho::MotionPlayback`，另选数据库实现 | `ECS Animation` |

默认库与 [IMotionDatabase](../Plugins/Gameplay/Features/AnimationFeature/Public/AnimationFeature/MotionMatching.h) 分开链接。[播放适配器](../Plugins/Gameplay/Features/AnimationFeature/Public/AnimationFeature/MotionPlayback.h) 只访问匹配契约和既有的 [Animation Feature](Animation.md)。默认实现没有新服务、常驻线程、资产插件或图形依赖。

```cmake
target_link_libraries(MyGame PRIVATE Maho::MotionMatching Maho::MotionPlayback)
maho_link_plugins(MyGame ECS Animation)
```

### 建库并注册片段

项目用同一份 `FAnimClipDesc` 建库和注册，保证相同片段 GUID 始终对应同一组数据。下面假定 Gameplay 世界已初始化、`Animation` 已挂载，两个片段的骨架第 0 项是根，第 1 项是参与检索的脚骨。片段的轨道和骨架数组须存活到建库和注册都返回。失败时由宿主按正常流程关闭此次初始化的世界。

```cpp
#include <AnimationFeature/MotionPlayback.h>

using namespace Maho;
std::unique_ptr<IMotionDatabase> Prepare(FAnimationFeature& Animation,
    IAnimationService& Service, const FAnimClipDesc& Walk, const FAnimClipDesc& Run)
{
    const FMotionClip Clips[]{{{1, 1}, Walk, 1}, {{1, 2}, Run, 2}};
    constexpr FMotionBone Bones[]{{0, 1}, {1, 2}};
    constexpr float Times[]{0.25f, 0.5f};
    if (!Animation.GetWorld()) { return {}; }
    auto DB = BuildMotionDatabase(Service,
        {Clips, Bones, Times, 1.0 / 30.0, Animation.GetWorld()->GetDimension()});
    if (!DB) { return {}; }
    for (const auto& C : Clips)
    {
        if (!Animation.RegisterClip(C.Id, C.Animation)) { return {}; }
    }
    return DB;
}
```

调用方在整个构建期间持有 `IAnimationService` 借用。构建器在该服务创建一个容量为一的临时世界，依次用公开的 `RegisterClip`、`CreateInstance`、`Seek`、`CopyPose` 取样。构建结束即释放世界，部分失败也会清理。返回的数据库自持数值与逻辑身份，可在多个角色之间共享。独立查询不再访问服务。没有离线持久化或隐含的资产装载。

### 在正在播放的角色上使用

为角色添加 `FAnimationComponent`，初始 `Clip` 选库内已注册片段，并使用对应的循环方式。每个参与匹配的角色保留一份 `FMotionPlayback`。在动画成功求值后，驱动线程同步完组件访问，再调用一次 `Update`。下例的期望为未来 0.25 秒、0.5 秒分别沿角色前方移动 0.5、1 个单位。

```cpp
const FMotionTrajectoryPoint Path[]{{{0.5f, 0, 0}}, {{1, 0, 0}}};
FMotionIntent Intent{Path};
Intent.SwitchCost = 0.1f;
Intent.JumpCost = 0.2f;
Intent.MinimumGain = 0.02f;
FMotionMatch Match;
auto Result = Player.Update(*DB, Animation, Registry, Actor, Intent, Match);
```

| 结果 | 本次行为 |
|---|---|
| `Selected` | 更新 `Clip`、`StartSeconds`、`bLoop` 并递增 `Request`。下一次 Animation Tick 执行播放，成功求值后才可重新读取姿态。跨片段沿用原有 `BlendSeconds`，同片段跳转立即切换。 |
| `Continue` | 保持当前播放进度。返回时间是用于评分的采样时间，不会据此反复 Seek。 |
| `NoMatch` | 没有通过标签过滤的可用候选。保留当前请求。 |
| `Held` | 暂停、零速率、倒放、过渡中，或仅匹配速度而尚无两次连续观测。保留当前请求。 |
| `Invalid` | 输入非法、实体或姿态尚未同步、请求计数耗尽等。保留当前请求。 |

只有前两种结果写入 `Match`，只有 `Selected` 取得可写组件。适配器核对当前世界、骨架 GUID 和骨数，提交前调用 [CanSwitchClip](Animation.md#切换已流送的动作)。目标未注册、骨架不兼容或精灵轨道有无不一致时返回 `Invalid`，原播放可继续。目标预检失败后，同一实例、同一时刻和同一姿态版本的重试沿用原来的两次观测计算速度。若时钟已推进，失败时采到的真实姿态仍是下一次差分的起点。预检不锁定资源，也不比较全部关键帧。项目须保证相同 ID 对应同一份片段，且请求提交后到实际播放期间不撤销注册。

缓存的相邻姿态按实体与播放实例的完整句柄、片段、请求、起始时间、循环方式和片段时钟判断连续性。即使分区休眠期间没有调用 `Update`，恢复时也会识别实例换代。换代、重新定位、暂停、混合或可见的时钟回绕后，首轮忽略速度项，下一轮有连续数据时恢复。跨过完整循环、替换片段数据或重新加载 ECS 时，由项目调用 `Reset()`。速度以片段秒计算，目标轨迹应按对应播放速率换算。

## 库与查询契约

- 使用同一维度、同一有效骨架 GUID、第 0 项单根、相同骨名和父子结构的片段。精灵轨道的有无须一致。遵守 Animation 的维度和关键帧约束，纯精灵不参与。骨骼选择不重复，各自的权重为有限正数。轨迹时刻是严格递增的有限正数，也可留空。
- `SampleInterval` 为最大间隔，每段按时长均分。循环片段不重复收录末帧。单次片段保留末帧供续播评分，避免从末帧新启播放。未来轨迹在单次片尾钳制，循环则按每轮根的位移和旋转组合展开。原地片段不会凭空得到移动轨迹。
- 位置取骨骼模型空间原点减根位置，速度取模型点相邻差分，均旋到当前根朝向的局部坐标。速度包含根位移，首个库样本用前向差分，其余用后向差分。旋转取骨骼局部单位四元数。轨迹点保存未来根相对当前位置的位移及单位前向，局部 +X 为前，均使用当前根坐标轴。
- 独立调用 `Find` 时，提供与 `GetBones()` 同序的姿态、与 `GetHorizons()` 同序的期望轨迹。关闭某组全部权重时可省略该组数组。每个启用组须完整且有限。各项权重与惩罚须为有限非负数，至少启用一项有效特征。要求所有 `RequiredTags` 命中且所有 `ForbiddenTags` 缺失。互相矛盾的掩码会被拒绝。
- 代价是位置、速度、旋转和轨迹位置、方向的加权平方距离之和。旋转取四元数两种符号中的较短弦长。骨骼权重乘该骨的位置、速度和旋转小计。单位尺度由项目选择。换片段增加 `SwitchCost`，同片段跳时增加 `JumpCost`。首次选择不计惩罚。
- 自然续播按当前片段时钟取最近采样点，正中间取后一个点，循环接缝允许取第一个点。只有新候选比续播严格改善超过 `MinimumGain` 才重新请求。其余平局按片段 GUID、采样时间升序。标签过滤先于优先续播，项目可用标签强制退出动作。
- 查询为精确检索。先按 GUID 二分定位续播点，利用剩余代价非负的下界跳过不可能胜出的片段或提前结束单点累加。最坏仍需比较所有合格样本。默认实现单次查询不分配，可并发只读，输出由调用方分别持有。`GetSample` 返回的视图仅在库存活期间有效。
- 默认上限为 1,048,576 个样本，样本数乘选取骨骼数与轨迹点数之和不超过 8,388,608。每个样本保存一条 `FMotionSample` 及对应的连续关节和轨迹数组。每名参与角色复用本地姿态、两帧模型矩阵及投影关节缓冲。

## 验证

[契约与播放测试](../Tests/Integration/MotionMatchingTests.cpp) 分别在无 ECS 宿主、Gameplay 默认动画和替代动画实现中运行。覆盖三个维度、身份与骨架冲突、采样失败清理、转弯循环、四元数异号、平局与相邻浮点阈值、跨世界同槽、分区切换、暂停、混合及真实姿态回读。

边界回归使用 0.500000001 秒过渡和 0.25 秒步长。第一步仍显示源精灵帧，第二步开始显示目标帧并保持过渡，第三步才能接受下一次正时长切换。续播用 0.02 秒采样间距，检查 0.59 秒、0.99 秒及各自相邻的双精度时刻，覆盖片段内部、循环接缝和单次片尾。

独立数学参照枚举两段动作的全部候选，逐项检查 2048 组选择、代价及续播结果。基准使用 128 个匀速根位移和三角形足部轨迹片段，每段 64 个样本，比较 256 组带小量轨迹偏移的手算期望。报告建库时间、冷选择和稳定续播的单次查询时间。计时排除输入生成和 ECS 读写，续播每组连续调用 32 次取平均。该样本验证检索规则和执行开销，动作过渡的视觉质量仍取决于项目片段与权重。
