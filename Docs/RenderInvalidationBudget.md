# 渲染失效与预算

[实例参与意图](RenderParticipation.md) 描述内容希望参与的工作。各 RenderFeature 结合视图和光源推导 Relevance，按真实依赖判断自己持有的历史能否复用，再决定本次应分配的资源和工作。比如一棵树可以从主视图消失，仍在接收面上投影。取消投影时，即便新投影集合为空，也要清理旧位置的影响。

## 变化如何传递

- [RenderScene](../Plugins/Gameplay/Features/RenderFeature/Public/DrawTypes/RenderScene/RenderSceneTypes.h) 的 `Snapshot->ChangesSince(Base)` 返回借自当前包的可选跨度。相同包返回空跨度。连续发布记录新增、移除、修改与压紧搬迁后的最终索引。快照不强持有上一包。复制、跨场景、缺少记录或跳版时返回空的 optional，消费者检查全量。单独比较世界原点。
- 灯光筛选缓存灯所在的行，每个视图仍从当前包取值、检查图层与资格。仅几何变化不会强迫重建灯光目录。投影端用专属几何、遮罩和变形数据比较贡献，时间无关的材质程序不因时间本身使投影过期。采样资源内容无法证明相等时保守失效。
- [VSM 投影](../Plugins/Graphics/Features/GeometryRenderFeature/Public/GPUDriven/ShadowCasters.h) 通过每个发布流独立的 `FVirtualCasterHistory` 记录前驱。图像内容需由生产方保证 `ImageRevision` 有效，未知时填零。仅在前驱与实际缓存吻合时使用增量，否则重建。计算过变更或成功创建新投影包不代表 GPU 已经更新页面。
- [SurfaceCache](../Plugins/Graphics/SurfaceCache/README.md) 按捕获、天空、驻留资源、局部光新旧范围、太阳和阴影内容版本选卡片。未给投影内容版本时保守重算。驻留图的声明完成后，宿主调用 `Observe(Execution)`，构图取消时传 `{}`。未接纳的结果不计命中。切换资源、无贡献者和退出时遵循后端的重置与资源寿命契约。
- 每个独立视图持有自己的 HZB 和时域历史。`SourceId` 表示稳定来源和坐标空间，连续相机运动与每图抖动不改变身份。切镜、来源替换、网格不匹配都要按各自接口处理。HZB 的 `Prepare` 从最近一次被接纳的值派生候选，精确深度尺寸必须匹配，即使填充后纹理大小相同。时域由 `Observe` 和 `Poll` 推进。只有在 GPU 不再访问时才能销毁历史资源。

## 每次构图给出份额

[公开契约](../Plugins/Graphics/RenderFramework/Public/RenderFramework/RenderBudget.h) 按已启用的 Feature 实例分配。下面假设已装配实时阴影 `Shadows` 和几何 `Geometry`，并准备好本次 `Input`。`Tasks` 已在驱动线程推进。

```cpp
std::array Grants{
    FRenderAllocation{.Feature=&Shadows, .WorkItems=256, .GpuUs=1500},
    FRenderAllocation{.Feature=&Geometry, .Bytes=512ull << 20}
};
FRenderFrameParams Params{};
Params.UserFrameData = &Input;
Params.Budget = {.Allocations=Grants, .GpuUs=2000};
auto Execution = Renderer.RenderFrame(Tasks, Params);
```

1. 项目在调用期间借出可写的 `Grants`。同一实例只能分配一次。全局有限的 CPU、GPU 时间约束分别检查已分配份额之和。时间为零表示不设时间目标。可显式传同一工作负载的已完成历史样本 `Sample`，按份额与测量值之比估算工作量，取 CPU、GPU 和固定目标的较小值。当前、未来、过期和不完整的样本不参与对应估算。没有自动等待或追赶。
2. `Bytes` 为后端声明的逻辑字节硬上限。明确指定的字节份额先从全图额度保留，其他实例和声明前后两个内联钩子按顺序共享剩余额度。为派生视图临时复制上下文，副本仍使用同一份计量记录。达到上限后不能再申请额外字节。拒绝时终止本图，检查 `GetLastError()`，回滚各提供方候选。挂载期常驻资源应由项目预先核算。这里没有限制整台设备的显存、驱动开销或 RDG 实际物理别名。
3. 同一 Feature 的各视图共用一笔工作目标。`WorkItems=0` 保留必要工作。`Usage` 每次调用覆盖，记录本图的逻辑字节、工作量、目标、声明耗时及拒绝等状态。`RecordNs` 只测驱动线程执行 `OnRecord` 的耗时。取消或抛出异常时，统计保留声明阶段已申请的工作。按 `Execution` 的实际接纳和 GPU 完成状态分别判断能否发布和回收。真实 GPU 页需求从后续已完成的反馈读出，不把 CPU 记录值零当作 GPU 零开销。
4. 具体后端在声明时调用 `ReserveBytes` 和 `Charge`。调用者不能保留上下文或在并行录制回调中更新它们。未设目标时不自动降低质量。对没有独立历史或可支配开销的阶段，不增加统一的脏标记和虚函数。

## 后端实际核算范围

| 后端 | 工作单位 | 字节范围和预算不足时的处理 |
|---|---|---|
| GPU Driven 几何 | 驻留上传字节 | 设备本地几何和去重的材质纹理。多视图共享同一包，设备端复制不重复计费。必要上传照常执行。 |
| VSM | GPU 活动页，含命中页 | 页池和缓存状态。实时视图平分目标，余数按声明顺序分配。仅在允许的档位内调整，`Counters[18..19]` 给出有效目标和超额页。物理池短缺与命令不足另计。 |
| CSM | 图集 texel | 当前 D32 深度图集，保留声明的级联与分辨率。 |
| SurfaceCache 发布端 | 重照明卡片 | 当前图工作缓冲、上传、临时纹理和所需历史复制。冷启动与到期更新必须执行。默认不延迟，只有 `MaxDeferredUpdates` 显式允许时才可限期延迟，并公开数量与年龄。 |
| 局部光 | MegaLights 像素候选总数 | 采样存储及 Clustered 格网。仅在显式给出 `MinCandidates` 时调低，每个视图预留最低需求。 |
| HZB、Temporal | 分别为金字塔 texel 和显示像素 | 前者计一张当前金字塔的全部 mip，后者计两组颜色与深度历史。保持完整输出。 |
| 手机与桌面 Forward | 可见性阶段计对象行，光源阶段计光源 | 对象和材质行、间接命令与索引、灯光表和格网按具体后端计费。 |
| Sprite | 裁剪后实例 | 实例容量及常量缓冲。可见精灵不因目标不足被丢弃。 |
| UI | 上传字节 | 实际使用的图集、几何容量及自主创建的画布。外部图片和借入的显示目标由各自生产者负责。 |

[浮空岛回放](../Samples/GraphicsValidation/README.md) 可对照默认和有限页目标。静态、局部移动、移除、错误输入、提交拒绝以及预算恢复还需要独立构造场景验证，不能从固定机位回放外推所有后端的表现。

## 本轮验收

在 `gameengine` 的 `af3f493` 基线上验证。Windows Development 与 Shipping 分别通过 138/138 项。Android 的 arm64-v8a 相关目标完成两种配置交叉构建。其余平台以及 Android 真机未复验。

| 用例 | 观察到的行为 |
|---|---|
| `Gameplay.RenderScene`、替代实现与压力测试 | 2D、3D 各 32,768 个代理，连续 64 次各改一项意图，分别发布 64 条变化。移动单个代理平均复制 256 页中的 1 页。 |
| `Integration.RenderFramework` | 同一实例重复分配、禁用实例、份额越界在构图前拒绝。两个上下文副本共享一次额度。前后钩子共用剩余额度。异常保留本图计量，下一调用清零。 |
| `Graphics.GPUDriven` | 派生 VSM Traits 主视图和捕获按 2+1 或 1+0 分配。局部投影跨页移动重画 2/4 页，下一图命中 4/4 页。验证静态与动态轮廓、预算恢复、单卡片到期、反弹轮转、跨图反馈、灯光增量和候选下限。 |
| `Graphics.GPUDriven` 组合验证 | 128 × 128、60 个 Pass、预热 72 图后测 24 图。新建与销毁的 RHI 缓冲、纹理、堆均为零。单独 GI 用例预热后零纹理上传、零反弹历史复制。 |
| `Graphics.TemporalPipeline` 和 HZB 用例 | 历史身份改变、同填充不同尺寸、禁止自别名、预算少一个字节、取消与恢复。 |
| Sprite、Forward、UI 独立与组合用例 | 拒绝不足的硬上限。低于可见工作所需的软目标仍完成绘制。UI 压测覆盖 75,204 个顶点、112,806 个索引。 |

浮空岛使用 RTX 5070 单队列离屏回放。相同的本地转换资产、13 个机位、1,009 个分段，启用时域、程序材质、动态材质与软太阳。本机复测可用如下命令，`$Scene` 指向场景数据目录。

```powershell
$Replay = ".\Binaries\Windows\x64\Shipping\MahoSceneReplayTests.exe"
$Opts = @("--scene", $Scene, "--width", "1800", "--height", "1200", "--frames", "96",
    "--temporal", "--isle-sky", "--single-queue", "--require-timings",
    "--soft-sun", "--program-materials", "--animate-materials")
& $Replay @Opts --output Build/Budget/Default
& $Replay @Opts --output Build/Budget/Limit --shadow-page-target 128
```

三组交替执行，各 3 轮。每轮 197 张图，其中稳定部分 96 张，共 1,773 张图、864 张稳定图。表中取各轮统计量的中位数。CPU 是驱动线程 `RenderFrame` 调用耗时，GPU 是单队列时间戳区间之和，单位均为毫秒。首图指 1 次冷启动及 12 次硬切。页数按每轮这 13 张图合计，包含命中页。

| 设置 | 稳定 CPU P50 | 稳定 GPU P50 | 稳定 GPU P95 | 首图阴影 GPU P50 | 首图活动页 |
|---|---:|---:|---:|---:|---:|
| 改动前 | 0.658 | 9.564 | 10.613 | 1.929 | 4,549 |
| 本轮默认 | 0.686 | 9.334 | 10.459 | 1.571 | 4,549 |
| 目标 128 页 | 0.640 | 8.293 | 9.310 | 1.338 | 1,099 |

- 默认组 3 轮各 17 张输出与基线逐字节相同。各组稳定阶段无常驻上传、设备拷贝或临时资源创建和销毁。未发生阻塞上传、验证错误或警告。默认组稳定 GPU P50 在 9.156 至 10.321 毫秒之间，改动前在 9.415 至 9.577 毫秒之间。差异落在轮次波动内，不能据此断言默认配置更快。
- 128 页是显式画质取舍。物理池保持 32 × 32 页。相对本轮默认，17 张图的平均 RGB 绝对误差为 0.953/255。任一通道相差超过 8/255 的像素平均占 4.02%，`shore` 最多，达到 8.84%。此配置仅用于压力验证。
- 回放核对冷启动零额度未创建几何缓冲，预热后少一字节拒绝，恢复原额度后再次接纳。旧的几何与纹理单项上限也分别检验。回放没有启用所有可选后端，GI、局部灯光、跨页移动等另由集成用例覆盖。

Windows Development 和 Shipping 还分别完成 72 次真实窗口呈现。Lua 自动轨迹覆盖移动、转向、复位、近景和全景，窗口经历 947 × 513、513 × 747 和 1440 × 960 三种大小。未人工操作键鼠。

Shipping 独立运行 `MahoRenderFeatureStress`，预热一次后串行测五轮。每轮每维度 32,768 个代理，64 次各改一个实例意图。取各轮 `Game.Tick` P50 / P95 的中位数，单位为微秒，2D 为 75.20 / 92.40，3D 为 69.65 / 99.10。计时包括查询、同步和快照发布，不包含 GPU 绘制。
