# 每个实例能参与哪些渲染工作

一批草共用网格和材质。项目可以让其中一株保留投影却不出现在主画面，让另一株只接收阴影。切到捕获相机、CSM 或 VSM 时，项目沿用同一份场景快照。后端选择由管线的 Traits 负责。

## 项目如何使用

这里的三个实例属于同一个已配置的植被批次。组件和实例流的其余字段仍按[场景发布契约](../Plugins/Gameplay/Features/RenderFeature/README.md)填写。提交时将这些实例放入对应的只读流，修改流内容时更新版本。

```cpp
using namespace Maho::Gameplay;
using E = ERenderParticipation;
FFoliageComponent Grass{};
std::array<FMeshInstance, 3> Blades{};

Grass.Intent.Set(E::Capture, false);
Blades[0].Intent.Set(E::MainView, false);   // 画面外仍可投影
Blades[1].Intent.Set(E::CastShadow, false); // 仍接收阴影
Blades[2].Intent.Set(E::Capture, true);     // 覆盖批次设置
Blades[2].Intent.Set(E::VertexDisplacement, false);
```

[六个参与项](../Plugins/Gameplay/Features/RenderFeature/Public/Types/RenderScene/RenderIntent.h)默认全开。实例不填的项继承组件，填入的项可明确打开或关闭。可见层另算，实例的掩码只能收窄父级范围。同一实体的不同代理可以有各自意图。清空组件的可见层会撤下代理。全部参与项关闭仍可保留对象和实例索引。无效位会被拒绝。

## Relevance 与 Mobility 的边界

Relevance 表示某个视图或光源当前需要的工作。Mobility 约定哪些输入允许在运行期变化。树干的位置可以固定，树叶仍可通过顶点位移摆动。即使这棵树的投影资格始终为真，轮廓变化也会使原有投影过期。各后端按实际输入判断历史有效性，参见[渲染失效与预算](RenderInvalidationBudget.md)。本轮冻结没有引入通用 Mobility 契约，不能把参与项当作缓存永远有效的保证。

## 消费端各自决策

| 消费端 | 判断依据和效果 |
|---|---|
| Gameplay | 发布与图形 API 无关的意图。保留快照版本、对象键、实例下标和材质覆盖。没有全局逐灯逐物体配对表。 |
| [GPU Driven](../Plugins/Graphics/Features/GeometryRenderFeature/README.md#实例意图和图内数据) | 按视图用途和层预筛资源与批次，再由 GPU 结合视锥、层次、LOD 和遮挡选择。主视图、捕获、间接光捕获、投影深度分别判定。普通深度跟随相机用途。透明顺序和材质分类独立保留。 |
| [Shadow](../Plugins/Graphics/Features/GeometryRenderFeature/Private/ShadowSections.h) | CSM 和 VSM 按投射资格、投影层、分段、材质轮廓和光源选择。关闭主绘制不影响投影。移除、恢复和位移变化必须更新投影缓存。 |
| 光照与光源筛选 | 选择与当前用途及层相交的场景光。延迟光照按表面决定是否采样方向和局部阴影，保留自发光、间接光等独立贡献。 |
| [GI](../Plugins/Graphics/Features/GIRenderFeature/Public/GIRenderFeature/GIRenderFeature.h) | 间接捕获按贡献资格筛选。用 `BuildSurfaceCapture` 从场景构建卡片时，来源必须指向同一个冻结场景和有效候选。外部预烘焙或已经发布的图集没有逐实例来源，内容变动由提供方更新。 |
| [Forward](../Plugins/Graphics/Features/ForwardRenderFeature/README.md) 与 [Sprite](../Plugins/Graphics/Features/SpriteRenderFeature/README.md) | 独立绘制请求显式选择主视图或捕获，按各自路径使用与其有关的参与项。没有在 Sprite 中引入三维网格或变形依赖。 |
| 后处理、UI、输出 | 只消费已有图资源，避免再遍历场景。 |

关闭材质顶点位移只关闭对应的材质计算，仍需真实的骨骼、样条、地形变换和覆盖率。打开投射也不能让当前后端不支持的透明材质自动获得投影能力。

开启运动矢量后，几何后端按[稳定身份](RenderHistory.md)取得上一份已接纳的有效意图、可见层与姿态。重现和位移切换使用独立的历史拒绝条件，只影响发生变化的实例和相关视图。视图自身的不连续变化仍由宿主重置历史。

## 可靠性与成本

- [代理测试](../Tests/Integration/RenderSceneTests.cpp)穷举 64 组父级设置与 729 组继承、开启、关闭组合，共 46,656 组。检查未知位、整批失败、旧快照和重试。
- [快照压力测试](../Tests/Integration/RenderFeatureStress.cpp)在 32,768 个代理中连续 64 次各改一个，只替换对应页。两轮 Windows Shipping 的 2D 推进耗时中位数分别为 75.40 和 40.55 微秒，3D 为 79.30 和 38.45 微秒。最后一轮 P95 为 48.30 和 45.70 微秒。包含选区、更新和快照发布。
- [GPU 混合批次](../Tests/Integration/GPUDrivenTests.cpp)用 8,192 个实例覆盖 64 种设置。一个批次，主视图和间接捕获各核对 16,384 个像素。仅改变首个实例的主视图资格只改变两个像素。共享表首次分离上传 1,572,864 字节候选记录，预热后逐个修改投射资格每次上传 4,096 字节，顶点和索引上传均为零。4 KiB 是本例的上传粒度，未保证 CPU 装配或对比仅访问变化的记录。
- [资源接纳](../Tests/Integration/GPUDrivenAdmissionTests.cpp)构造共享与最后持有者状态，实测接管、主机写入失败、重试和销毁。未完成的图只读原有分配。槽位安全退役且独占后才可就地写入。
- [运动](../Tests/Integration/GPUDrivenMotionTests.h)与[投影](../Tests/Integration/GPUDrivenShadowAdapterTests.h)按像素检查位移开关、重新出现、同批隔离、投射撤销与恢复。交叉草叶的单层深度限制与[对照证据](ShadowSamplingAcceptance.md#交叉草叶与真实透光缝)另列。

## 浮空岛回放

Windows Shipping，GeForce RTX 5070，1800 × 1200，13 个机位、1,009 个分段，932 个分段取得投影资格。导入器直接设置 `CastShadow`，不再拿可见层区分不透明、透明和投射。真实场景覆盖多材质、捕获历史和植被遮挡，单批实例的极端组合由上述网格测试验证。

运行 `MahoSceneReplayTests` 并传入本地浮空岛数据目录和独立输出目录。两版统一使用 `--width 1800 --height 1200 --frames 96 --temporal --isle-sky --single-queue --require-timings --soft-sun --program-materials --animate-materials`。每版三轮，每轮 197 张图，96 个稳态 GPU 样本。表中数据取三轮各分位数的中位数，GPU 统计为图形队列时间戳区间之和，不代表窗口帧率。

| 阶段 | GPU P50（毫秒） | GPU P95（毫秒） | CPU Render P50（毫秒） | CPU Render P95（毫秒） |
|---|---:|---:|---:|---:|
| 实例改造前 | 9.254 | 9.903 | 0.799 | 1.053 |
| 实例改造与交叉阴影修复后 | 9.015 | 9.509 | 0.721 | 0.901 |

最终版复用圆盘采样的半径，省去根据二维偏移重新计算长度。三轮 GPU P50 分别为 9.015、9.602、8.875 毫秒，改造前为 8.996、9.254、9.428 毫秒。区间重叠，这组数据不足以证明稳定加速。两版均未发生渲染阻塞上传，稳态临时对象零创建、零销毁，设备驻留记录均为 916,860,080 字节。最终版后两轮与第一轮的 34 张回放图逐像素一致。跨版本启用了交叉遮挡修复，允许阴影区域发生有方向的变化，具体取舍见[局部对照](ShadowSamplingAcceptance.md#交叉草叶与真实透光缝)。

## 验收边界

- 最终 Windows Development 动态链接和 Shipping 静态链接各通过 138/138 项 CTest。浮空岛预览各完成 72 次窗口呈现，覆盖 Lua 移动、转向、复位、近景、全岛、947 × 513、513 × 747 和恢复到 1440 × 960。交叉阴影用例在两种配置都同时通过闭合区与真实开口的门槛。
- Android arm64-v8a API 26 两种配置交叉编译了受影响的 Gameplay 场景与 Graphics 后端、几何、可见性、前向、Sprite、投影、光照、GI、透明和材质相关目标。未在 Android 设备上验证。本次没有运行 Linux、macOS 或 iOS 验收。
- 这次变更只使用获准的 Gameplay 与 Graphics 范围。没有修改 Engine、资产插件或平台模块。[Gameplay](GameplayAcceptance.md) 和 [Graphics](GraphicsAcceptance.md) 均已重新冻结。
