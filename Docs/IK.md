# IK 关节目标与蒙皮交付

角色暂停时，手要跟随移动的门把手。动画时钟没变，手的位置和网格上的抓握点仍要同时改变。IK 因此独立读取目标和动画采样，输出一份包含局部姿态、模型矩阵和可选蒙皮矩阵的不可变快照。基础动画保持原样，同一帧内玩法和渲染可以使用同一份修正结果。

## 独立求解

工具只链接 `Maho::IK`，无需装载插件、创建世界或启动设备。[求解接口](../Plugins/Gameplay/Features/AnimationFeature/Public/Backend/IK/IK.h) 按骨架顺序接收父索引和当前局部姿态。两段长度均为 1 的手臂原本指向 +X，下面的目标让肘部落在 (0, 1, 0)，手落在 (1, 1, 0)。

```cpp
#include <IK/IK.h>

bool Reach()
{
    using namespace Maho;
    auto Solver = CreateIKSolver();
    const std::int32_t Parents[] = {-1, 0, 1};
    FAnimBonePose Local[3]{};
    Local[1].Position.X = Local[2].Position.X = 1;
    FMat4 Model[3]{};
    FIKResult Result;
    FIKGoal Goal{0, 2, {1, 1, 0}, {0, 1, 0}};
    return Solver->Solve({Parents, Local, Goal}, Local, Model, Result)
        && Result.Error < 1.e-4f;
}
```

- [FIKGoal](../Plugins/Gameplay/Features/AnimationFeature/Public/Types/IK/IKTypes.h) 的 `Root` 是链首关节索引，`Tip` 是末端关节。目标和极向点均在骨架模型空间，项目负责把世界空间目标换算到这个空间。根位置固定。两骨模式要求恰好两段，链式模式允许一段或多段。索引按父子关系寻链，骨骼可以在数组中不连续。
- 两骨模式由目标和极向点确定弯曲侧。极向与目标共线时首先沿用已有弯曲，再选确定的垂直方向。链式模式优先保留原方向，直链弯曲时使用极向提示。链式目标已经命中时保持姿态，两骨模式在目标不动时仍能响应极向变化。
- `Weight` 在 [0, 1] 内，对每个关节的局部旋转做球面插值。所有局部位移、缩放及链外旋转保持原值，按完整父子层级重新计算模型矩阵。权重为 0 时输出原采样，结果为 `Skipped`。中间权重为 `Weighted`。权重为 1 时区分 `Reached` 与 `Clamped`。实际末端距离见 `Result.Error`，包含浮点误差和混合后偏差。
- 每个关节的父索引必须为 -1 或先于自身。数据须有限，四元数长度须大于 `KMathEpsilon`。链段在模型空间长度须大于该阈值，局部偏移也须能归一化。旋转关节和它们的祖先要求正等比缩放。2D 与 2.5D 只检查 XY 等比，要求链段处于同一水平面、目标与链首同高，旋转只绕 Z。2D 另要求全部局部位移 Z 为 0 且缩放 Z 为 1。3D 可向任意方向求解。
- 求解器按实例复用临时空间。调用方串行使用同一个实例，独立实例可并行。工厂分配可以抛出异常。`Solve` 遇到退化、非法输入、容量不足或分配失败返回 false，保留两个输出数组和结果。局部输出可原地覆盖输入，两个输出都需容纳全部骨骼。

### 可达性

默认实现从链尾往前求每段之后能达到的距离范围。给定剩余长度总和 S 和最长段 L，这个范围是 `[max(0, 2L - S), S]`。先把离根过近或过远的目标夹到最近的可达半径。逐节处理时，若当前点到目标距离为 D，当前段长为 A，则下一关节到目标的距离还须落在 `[|D - A|, D + A]`。两个区间取交集，用余弦定理和弯曲方向定位下一关节。两骨情形下剩余距离就是第二段的长度。该方法不拉伸骨段，无需设置迭代次数。求解一条链和传播全部后代均为线性成本。

## 接入玩法世界

无渲染宿主链接 `Maho::IKFeature` 和 `Maho::IK`，插件清单为 `maho_link_plugins(MyApp ECS Animation)`。Feature 只私有引用渲染组件的值类型。若需要选择其他求解实现，链接提供 `CreateIKSolver()` 的替代目标与 `Maho::IKInterface`，或在构造 Feature 时显式传入 `std::unique_ptr<IIKSolver>`。替代实现仍应满足同一失败、权重、方向、后代传播与重放契约。

```cpp
#include <AnimationFeature/IKFeature.h>

bool AddActor(Maho::TGameplayFramework<Maho::ESpaceDimType::Space3D>& Game,
              Maho::FAssetGuid ClipId, const Maho::FAnimClipDesc& Clip)
{
    using namespace Maho;
    auto* Animation = Game.AddFeature<FAnimationFeature>();
    if (!Animation) return false;
    auto* IK = Game.AddFeature<FIKFeature>(Game, *Animation);
    if (!IK || !Game.Initialize() || !IK->RegisterClip(ClipId, Clip)) return false;
    FIKTargetComponent Goal{Clip.SkeletonGuid, {0, 2, {1, 1, 0}, {0, 1, 0}}};
    const auto Actor = Game.GetRegistry().CreateEntity(FAnimationComponent{ClipId}, Goal);
    if (!Actor.IsValid() || Game.Tick({}) != EGameplayTickResult::Success) return false;
    const auto Pose = IK->GetPose(Actor);
    return Pose && Pose->Result.Status == EIKStatus::Reached;
}
```

上例假设根、肘、手分别为索引 0、1、2。每个 IK 实体包含一个 [FIKTargetComponent](../Plugins/Gameplay/Features/AnimationFeature/Public/Components/IKComponent/IKComponent.h) 和一个 `FAnimationComponent`。目标在驱动线程写入，或由已声明 ECS 写入的任务提供。先执行 Animation，再执行 IK，最后由 Render 提取只读场景。外置实例必须在对应 Feature 挂接期间存活。框架拒绝挂接另一个世界的动画实例。

参与 IK 的所有片段通过 `IK->RegisterClip` 各注册一次。它把原始片段交给同一个 `FAnimationFeature`，每个骨架 GUID 保留一份层级、骨名和逆绑定。片段必须带有非空骨架和有效 GUID，共用骨架时上述三项须一致。逆绑定要求有限且为线性部分可逆的仿射矩阵。释放时用 `IK->UnregisterClip`，播放或过渡仍占用片段时拒绝释放。不要绕过 IK 直接重新注册其片段 ID。片段选择者仍通过原来的 `FAnimationComponent` 修改目标片段、起始时间、过渡和请求号，播放实例只有一份。

### 时序与失败

IK 在每次玩法 Tick 同步相关列。候选来自目标、动画、网格的变更块，或分区变化与生命周期环溢出后的全量检查。即使动画暂停，改变目标仍触发重算。只有目标、片段或采样姿态变化才重新求解，纯时间变化且采样相同会复用原快照。新结果使用当前世界采样时的组件写版本，允许跳号，同一世界重新挂接 IK 仍能区分旧结果。键内含完整实体代次，只在该世界内使用，不持久化。

驱动线程在相关任务同步后用 `GetPose(Entity)` 取得 `FIKSnapshot`。未求值、输入已改动、实体过期或分区不活跃时拒绝取新结果。保留的旧快照在下一帧及世界销毁后仍有效。移除动画或目标、销毁实体、停用分区会回收其绑定。重新激活从当前动画输入求解。外置 IK 需要先清空绑定和注册的片段才能单独解绑，关闭整个世界时由框架逆序释放。

全部候选通过验证后才提交网格姿态键。求解、骨架校验或网格所有权冲突失败会使 Tick 失败，不会发布半批网格键。旧快照可继续使用，已经完成的动画推进不撤销。项目须按 Gameplay 失败协议关闭该世界，修正输入后重新装配。

## 交付给渲染

选用 `Maho::IKGraphics` 并添加 `RenderScene` 插件。挂接同一世界的 `TRenderFeature<Dim>`，为实体补齐世界变换、覆盖形变范围的包围盒和 `FSkeletalMeshComponent`。将目标组件的 `Mesh` 设为该网格 GUID，并核对网格元数据的 `SkeletonGuid` 与目标骨架一致。保留网格的手工姿态输入给 IK，初始 `Pose` 和 `PoseRevision` 留空，同一网格只选一个姿态来源。未设置目标网格时保留纯玩法结果。

每根骨骼的蒙皮矩阵为 `Model[i] * InverseBind[i]`，列主序。模型矩阵和局部旋转来自同一份求解结果。存在网格时，IK 仅在键发生变化时写入网格姿态。目标消失时只清理仍属于该绑定的键。网格暂时移除可继续求解，重新加入时恢复交付。手工姿态 ID 的高 64 位 `0x494b504f53450001` 为 IK 保留。

```cpp
#include <AnimationFeature/IKGraphics.h>

// Game 完成一个成功的 Tick 后，在驱动线程执行。
const auto Frame = Maho::Gameplay::FIKRenderSnapshot::Capture(Game, *IK, *Render);
if (!Frame) return false;
Input.Snapshot = Frame->Snapshot();
Input.Poses = Frame->PoseSources();
const auto Geometry = Backend->Build(Input, Error);
```

上例由宿主预先提供网格、材质等其他输入。`Capture` 核对同一世界、当前实体、网格、姿态键与版本，并持有场景和对应 IK 快照。它遍历该场景并分配视图数组，分配异常可向调用方传播。保留 `Frame` 至同步 `Build` 完成。同一场景存在其他来源的姿态时，宿主须合并各自的视图并保留各自的所有者。单独取出视图不会延长矩阵寿命。

## 验收范围

[IKTests.cpp](../Tests/Integration/IKTests.cpp) 包括独立求解器、实际 ECS 世界和严格浮点替代实现。512 组可达目标由独立正向运动学产生，核对距离、局部位移、骨长和祖先旋转。另测极向翻转、部分权重、过近与过远、反向、退化、旁支和下游骨骼、停播改目标、片段过渡、写任务同步、实体复用、分区重建与整批失败。图形用例保留旧快照到关闭世界后交给 GPUDriven 的 CPU 构建器，检查带权顶点与玩法手部落点一致。

当前支持每个实体一个位置目标。多目标协同、旋转目标、关节角限制、碰撞和自动足底探测不在该接口内。本次未运行 GPU 像素验收。

### Windows x64 测量

Development 与 Shipping 各通过 6 项，包含 IK 三项、动画框架、RenderFeature 和 GPUDrivenBackend。IK 三项在两套配置下各连续通过 10 次。下面的数值为 10 次测量中每次 24 帧平均耗时的中位数，单位为毫秒。负载为 1,024 个实例，各有 32 个关节，整链求解。计时包含 Gameplay Tick、动画采样和 IK 快照，不含网格交付或绘制。机器同时在构建其他专项，测量只用于复查负载。

| 配置 | 全部播放 | 暂停后只改一个目标 | 全部暂停 |
| --- | ---: | ---: | ---: |
| Development 默认 | 6.214 | 0.01402 | 0.00011 |
| Development 严格浮点 | 7.798 | 0.01559 | 0.00012 |
| Shipping 默认 | 8.364 | 0.01636 | 0.00024 |
| Shipping 严格浮点 | 10.283 | 0.01845 | 0.00022 |

逐帧检查求解数分别为 1,024、1、0。单个目标变化时核对所在块，全停且无变更时跳过全部候选。每个活跃绑定保留一份上次输入局部姿态与一份结果。每份结果按骨骼数存放局部姿态、模型矩阵和可选蒙皮矩阵。保留多帧快照会增加对应的存储成本。

```powershell
foreach ($Preset in @('windows-development','windows-shipping')) {
    cmake --build --preset $Preset --parallel 4 --target MahoIKTests MahoIKReplacementTests MahoIKSolverTests MahoAnimationGameplayTests MahoRenderFeatureTests MahoGPUDrivenBackendTests
    ctest --preset $Preset -R '^(Gameplay[.]IK|Gameplay[.]Animation[.]Framework$|Gameplay[.]RenderFeature$|Graphics[.]GPUDrivenBackend$)' --output-on-failure
    ctest --preset $Preset -R '^Gameplay[.]IK' --repeat until-fail:10 -V
}
```
