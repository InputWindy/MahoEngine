# 时域重建与动态分辨率

`Maho::TemporalRenderFeature` 在场景光照、透明和精灵之后，以顺序 600 在 RDG 声明一条全屏图形 Pass。输出仍是线性 HDR 场景光。曝光、Bloom、色调映射、UI、色彩编码和表面旋转各自留在后续 Feature。默认实现要求 ShaderCompiler、SPIR-V、单采样 D32 深度、两个颜色附件和 96 字节推送常量。通过 `TTemporalRenderFeature<TTraits>` 可替换输入、结果和后端。

## 视图和尺寸

| 契约 | 含义 |
| --- | --- |
| `FRenderFrameParams::TargetExtent` | 逻辑显示尺寸。留空时使用当前窗口表面或离屏尺寸。实际窗口变化仍通过 `NotifyResize` 同步。 |
| `FRenderFrameParams::RenderExtent` | 这张图的内部场景尺寸。留空匹配显示尺寸。两维都必须有效。项目可按预算每张图改变尺寸。 |
| `FRenderFrameContext::TargetExtent` | 本图场景尺寸。用于裁剪、场景颜色、深度、运动、GBuffer 和基于场景的屏幕效果。 |
| `FRenderFrameContext::GetDisplayExtent()` | 主视图重建目标、后处理、UI 和终端输出的逻辑像素尺寸。 |
| `Temporal::FHistory` | 宿主按稳定的相机标识持有。每个视图拥有两组显示尺寸的 RGBA16F 颜色和 R32F 深度，约每像素 24 字节。 |
| `FTemporalViews` | 纯值投影快照。`FRequests` 借用相机历史，声明结束时从黑板移除。捕获视图按 `FRenderViews` 的同一下标匹配，历史归相机所有，交换下标不会交换相机历史。 |
| `Temporal::FResult` | 本图显示尺寸的场景颜色和设备深度句柄。`HistoryUsed` 与 `VelocityUsed` 表示采样路径，单个像素可能被拒绝。 |

单独改变内部尺寸时，框架跳过显示尺寸变更的清空、回调与资源重建。历史保持在固定显示网格。宿主仍须为其他拥有内部尺寸资源的 Feature 提供正确的尺寸和版本，例如 HZB。若项目选择其他升采样方案，它必须在常规后处理之前发布与显示尺寸一致的 `SceneColor`。后处理和输出会拒绝尺寸不符的输入。

## 宿主接入

同一个历史对象改用另一个场景、相机或坐标系时，将 `FCamera::SourceId` 切换成对应序列的稳定标识。独占一个来源时可以保持默认值。相机正常移动、捕获列表换序和场景对象更新时保持标识不变。来源改变或切镜后，几何阶段就能看到 `HasHistory == false`。只有提交被接纳才同时发布新来源、矩阵和图像。取消或失败后重试时仍须提交本次来源和切镜状态。

在挂载前可用 `FHistory::RequiredBytes(DisplayExtent)` 预估两组 RGBA16F 和 R32F 历史页的常驻逻辑字节数，每个显示像素 24 字节。返回零表示尺寸无效或计算溢出。调整显示尺寸时须另留旧页的临时空间。每次声明按所选相机累加这项占用，不重复计算输入的颜色、深度和速度。硬预算不足时拒绝整图，历史对象根据该图的提交票据自动丢弃候选。软工作量按显示像素计，超出时仍完整写入历史，防止未更新区域参与后续重投影。

相机提供方、后端、其他 Feature 和框架均在驱动线程使用。每个相机持有一个不可复制的 `History`。在提供方的 `OnAttach` 初始化，`OnResize` 在框架排空后重建历史，失败时报告并重试。`OnDetach` 调用 `Shutdown()`。若框架转入 `OnDeviceFault`，仅调用 `DeviceFault()`。不得在 GPU 在途或服务借用已释放时析构仍拥有纹理的历史。

```cpp
#include <TemporalRenderFeature/TemporalRenderFeature.h>

using namespace Maho;
Temporal::FHistory History;
Temporal::TTemporalRenderFeature<Temporal::FTemporalTraits> Resolve;

// OnAttach
if (!History.Initialize(*Ctx.RHI, Ctx.CurrentExtent)) return false;

// OnRecord 或 OnBeforeRecordInline，在几何声明之前
auto& Projection = Frame.Blackboard->Emplace<FTemporalViews>().Main;
if (!History.Prepare(Frame, {
        .ViewProjection = StableViewProjection,
        .JitterPixels = Temporal::Jitter(SampleIndex),
        .CameraCut = Cut}, Projection))
    return Frame.RequestAbort();
View.ViewProjection = Projection.RasterViewProjection;
Frame.Blackboard->Emplace<Temporal::FRequests>().Main = &History;
Frame.Blackboard->RequireResult<Temporal::FResult>();
```

`StableViewProjection` 为列主序，设备深度范围为 [0,1]。几何覆盖及其深度反投影均使用 `RasterViewProjection`。运动计算只使用当前与上次提交的稳定矩阵。`Jitter` 使用基数 2 和 3 的 Halton 序列，单位是内部像素，向右和向下为正。宿主选择采样序号，可以传零抖动。切镜、没有旧姿态的形变或坐标原点变更、深度方向或颜色覆盖约定改变时，应显式切断旧历史。失败后重试保留切镜标记和采样序号。

只处理主视图时省略 `FRequests::Captures`。要处理捕获视图，按相同顺序提供等长的 `FTemporalViews::Captures` 与 `FRequests::Captures`。空指针跳过对应视图，包括只输出深度的视图。每个参与的相机都要调用 `Prepare`。可通过 `FCamera::RenderExtent` 为捕获视图单独指定输入尺寸，输出尺寸由该视图的历史决定。同一历史不得在本图重复使用。

相机换序时，`FHistory` 随相机一起移动。`Prepare` 把同一相机上次获接纳的 `PreviousGraphId`、`PreviousViewProjection` 和 `PreviousJitterUV` 一并交给几何，用于判断上一帧的有序覆盖。自行提供 `FTemporalProjection` 时也要按相机保存这三项，抖动以归一化 UV 表示。若缺少对应历史，设置 `HasHistory = false`。

```cpp
// Renderer 已装配场景生产者、Resolve、Post、UI、Output 等。
const auto Graph = Renderer.RenderFrame(Tasks, {.RenderExtent = InternalSize});
if (!Graph || !Renderer.WaitForSubmissions()) return false;
return History.GetCommittedGraphId() == Graph.GraphId;
```

`Prepare` 取得当前图的只读提交票据。下一次 `Prepare`、`Resize`、`GetCommittedGraphId` 或显式 `Poll` 会非阻塞地读取结果。处于 `Pending` 时不能重用该历史，其他相机可继续独立构图。仅实际声明了该相机重建的图在 `Accepted` 后切换读写页并记住稳定矩阵。即使整图提交成功，只有相机准备、未写入历史时也会丢弃该候选。录制或提交失败、构图取消及异常退出均保留上次有效页。若存在匹配历史，`FTemporalProjection::PreviousGraphId` 标明上一份可用投影的来源图，缺少匹配历史时为零。

上例用 CPU 提交检查点简化控制流。异步宿主可按框架协议定期收回提交结果。前一图已提交后，本应用帧可以再次使用同一相机。GPU 跨图读写同步由 RDG 根据外部纹理句柄和代次推导。只保存图内句柄无法延长图外资源寿命。`Accepted` 只确认提交，呈现状态需要另外检查。应用自行决定输出被跳过时是否在下一图切镜。

## 像素协议

- 场景颜色必须是单采样 RGBA16F，深度为可采样 D32。可选 `Velocity` 是场景尺寸的单采样 RGBA16F。XY 表示上一张图的稳定 UV 减当前稳定 UV，包含相机运动。Z 为上一张图预期的设备深度。W 正值接受此向量，零值使用静态深度反投影，负值强制拒绝历史。
- 首次绘制、切镜或 `HistoryWeight == 0` 时只采样当前图。启用历史后，检查坐标范围、齐次 W、有限性与逐样本深度误差。双线性四个采样点分别判断可见性，丢弃被遮挡的旧颜色，按剩余权重降低置信度。用当前 3×3 邻域钳制旧值，并按显示像素运动距离衰减混合权重。预乘颜色转换到当前覆盖率，Alpha 始终取当前图。
- 重建后 `FRenderViews::SceneColor` 指向本次写入的历史颜色。后续阶段只读采样，若要继续改变颜色应另写目标。`FRenderViews::SceneDepth`、`Velocity` 和 GBuffer 仍在场景尺寸。对应显示尺寸的设备深度在 `Temporal::FResult` 中。
- 缺少物体速度时只能补偿相机运动。透明层和不写深度的物体需要生产方显式声明速度或拒绝历史。抖动频率、内部尺寸、切镜、曝光和材料变化均由宿主选择。固定设备深度容差需要按相机投影和远近范围调校。

## 验收

[TemporalPipelineTests.cpp](../../../../Tests/Integration/TemporalPipelineTests.cpp) 在 `Graphics.TemporalPipeline` 中验证静态相机平移、物体运动、逐样本遮挡、历史钳制、预乘覆盖、抖动连续性、切镜、交换相机顺序、同帧复用、录制失败恢复、UI 像素和尺寸变化。它主动制造一次 RDG 录制失败，再检查旧历史及下一张图。预热 32 图后，输出固定为 1920×1080，内部在 960×540 和 1440×810 间切换，统计 64 图。CPU 耗时包含提交检查点，GPU 耗时只计已回收的 `Temporal.Motion` 时间戳。统计段不做画面回读，不允许额外尺寸回调或临时纹理创建、销毁。

`Graphics.TemporalPipeline.Window` 用 `--window` 独立运行真实窗口呈现。先在同一交换链上改变三次内部场景尺寸，再调整窗口，确认历史重建并继续提交两张图。检查五次呈现都成功、UI 均有绘制以及显示尺寸回调只有一次。该测试需要可用的桌面显示服务。
