# 从场景特例推导计算模型

[返回 README](../README.md) · [查看总图](Images/SceneComputation/Overview.svg) · [代码实现规划](SceneComputationPlan.md) · [当前架构基线](ArchitectureBaseline.md)

一名角色挥剑掠过水面。玩法要知道剑尖在哪里，粒子要从剑尖发射，水面要记住落点形成的波纹。主相机和阴影都要看到这一刻的角色。**多加一台相机，哪些工作应该多做一次？**

这个问题把世界推进、结果求值和绘制分开了。以下用 [ComputeGraph](../Plugins/ComputeGraph/README.md) 描述它们之间的依赖。分图保留设计评审时的用语，当前能力及边界见[运行时与离线验收](SceneComputationAcceptance.md)。

## 从结果反推依赖

| 场景 | 需要保留的事实 | 按需产生的结果 | 增加视图时 |
|---|---|---|---|
| 静态网格 | 网格资产版本、世界变换 | 视图内的可见实例 | 重新判断可见性，继续使用原网格 |
| 骨骼动画 | 动画状态、采样时刻、骨架 | 姿态、剑尖挂点、蒙皮矩阵 | 采样条件相同时复用姿态 |
| 粒子 | 存活粒子、发射事件、随机序列 | 面向相机的四边形、排序结果 | 重新计算朝向与排序，发射事件只消费一次 |
| 水体 | 上一步的高度与速度、当步的冲击 | 采样高度、法线、表面位移 | 复用同一步的波场，按视图选择绘制细节 |

时钟也是需求来源。它请求下一步状态，视图和工具请求某一步的结果。用两个关系就能表达差异，其中 `k` 是模拟步，`v` 是视图或查询上下文。

- **推进状态**时，`S[k+1] = Step(S[k], Events[k], Context[k])`。状态所有者决定步长和提交时机。同一世界的同一条时间线上，每步只提交一次。
- **求取结果**时，`R[k,v] = Eval(S[k], Assets, Context[v])`。求值不推进世界。只读资产的计算可以省去状态项。只有算法、输入版本和实际读取的上下文一致时，才可复用结果。

例如主相机和阴影都读取同一份姿态。若剑尖碰撞也需要这份姿态，即使角色离开画面，玩法需求仍然成立。反过来，无人读取的粒子排序可以省去，粒子是否继续演化则由它的时钟策略决定。

粒子用的 DataSet 是一种资源组织方式。同一批粒子可以用初速度和年龄直接求出位置，也可以由碰撞算法逐步更新位置与速度。选择哪种算法，决定了下一步需要读哪些历史。水体可以直接使用网格上的场，骨骼可以使用按关节索引的姿态数组。

## 把算法与执行分开

| 职责 | 边界 |
|---|---|
| 项目与 Gameplay | 项目定义数据布局、算法、精度和预算。Gameplay 保留世界状态的写权，向其他消费者发布只读快照。 |
| ComputeGraph | 从 Demand 沿资源版本回溯 Kernel 的读写依赖，识别可共用的结果，生成执行计划。资源版本表示逻辑内容，CPU 副本和 GPU 缓冲可以承载同一版本。 |
| [TaskSystem](Async.md) | 调度 CPU 任务和并行分块。也为 RDG 提供命令录制、提交所需的 CPU 任务。 |
| [RDG](../Plugins/Graphics/RDG/README.md) 与 [RHI](../Plugins/Graphics/RHI/README.md) | RDG 管理计算、复制和绘制 Pass 的资源寿命与同步。RHI 负责设备和队列操作。 |
| [RenderFramework](../Plugins/Graphics/RenderFramework/README.md) | 项目按 Traits 组合渲染功能。适配层把结果交给所选管线的几何与材质接口。仅在绘制时需要的纯计算可在支持它的 VertexFactory 或材质中内联。 |

跨设备的依赖要写清**版本和可用时机**。CPU 算出剑尖位置后，发布该步的只读快照供 GPU 上传。粒子和水面若都在 GPU 上，冲击数据可以留在设备端。工具允许滞后时，异步读回最近完成的版本并标明模拟步。若玩法必须在当步判定命中，就要安排当步可完成的计算，不能把已提交的 GPU 工作当成已完成的结果。

## 烘焙与实时求值

**烘焙是一种要求持久保存结果的 Demand。** 在计算图上选定一个输出，固定输入版本、采样条件和精度要求。上游 Kernel 负责求值，结果完成后，Codec 在这份快照与 Maho 资产之间编解码。运行时从资产恢复相同语义的资源，下游就可以沿用原来的消费方式。

![离线求出第 k 步水面高度并编码成资产。运行时可选择实时求值或解码资产，两条路径向下游提供相同的高度场接口。](Images/SceneComputation/Baking.svg)

快照需要保存多少信息，取决于接下来要做什么。对只做竖直位移的水面，保存第 k 步的高度场就能重现这一刻的形状。要从第 k 步继续演化，还要保存求解器依赖的速度、历史和时间基准。设备句柄和 RDG 临时资源只在各自的生命周期内有效，不能作为跨进程的资产引用。

Maho 已有局部先例。[NanoMesh 用例](../Tests/Integration/GPUDrivenVirtualGeometryTests.h)先用 `BuildClusterHierarchy` 计算簇层次，再由 [`FNanoMeshCodec`](../Plugins/Asset/NanoMesh/Public/NanoMesh/NanoMeshCodec.h) 编解码结果。[场景资产编译](SceneAssetFormat.md)展示了身份、依赖、缓存与打包如何分工。[ComputeBake](../Tools/ComputeBake/README.md) 将领域 Codec 和现有数据资产编译串起来。当前支持原始 DataBlob，已验证水面高度、粒子世界快照和导航边代价三种内容。

能否复用取决于生成结果的输入、算法版本、采样条件和误差要求。命中有效资产时，只有为这份结果服务的上游计算可以省去。若玩法仍需要实时速度场，这部分计算必须保留。

可以用两个实验验证这条边界。固定输入后，用解码结果替换实时输出，下游在约定误差内应得到相同结果。随后改变上游冲击事件，旧快照应失效。若只移动与波场无关的相机，快照应继续可用。

## 用装配变化检验边界

下列三种情况各去掉一个条件。去掉的部分如果仍是必经步骤，就需要重新检查依赖方向。

| 去掉什么 | 应保留的能力 |
|---|---|
| [无头专服去掉图形设备](Images/SceneComputation/Server.svg) | CPU 求出挂点，玩法判定命中，世界发布复制快照。 |
| [GPU 模拟去掉场景绘制](Images/SceneComputation/ComputeOnly.svg) | 计算 Pass 生成下一版波场，供后续模拟或工具采样。仍需要图形设备和提交能力。 |
| [静态场景去掉模拟](Images/SceneComputation/StaticScene.svg) | 直接把视图、网格和材质交给渲染框架，无需创建逻辑计算图。 |

再保持场景需求不变，检查[现有管线](../Plugins/Graphics/Features/README.md)如何消费数据。展开分图可查看各自的装配方式，虚线框均表示可选的计算层。

<details>
<summary>2D 画布 · 用精灵合批表达粒子</summary>

![2D 画布在 CPU 上剔除矩形，按 Quad VF 合批并使用 Unlit 材质子集。](Images/SceneComputation/Canvas2D.svg)

</details>

<details>
<summary>Mobile 3D · CPU 剔除与前向绘制</summary>

![Mobile 3D 在 CPU 上剔除实例，直接绘制网格并使用简单灯光。](Images/SceneComputation/Mobile3D.svg)

</details>

<details>
<summary>PC Forward+ · GPU 剔除与分簇照明</summary>

![PC Forward+ 由 GPU 压紧可见实例，按 Section 间接绘制，使用分簇照明。](Images/SceneComputation/ForwardPlus.svg)

</details>

<details>
<summary>PC GPU Driven · 几何准备、可见性与材质求值</summary>

![PC GPU Driven 可在剔除前执行几何操作，再按几何和材质条件选择 VisBuffer 或直接绘制。](Images/SceneComputation/GPUDriven.svg)

当前[几何操作与材质协议](GPUDrivenGeometryOperations.md)适用于这条路径。符合布局要求的不透明刚体和生成几何可走 VisBuffer。蒙皮、地形和 Masked 使用直接绘制，透明表面单独合成。

</details>

## 用未参与归纳的功能做预测

假设下一个功能是动态积雪。项目提供积雪与踩踏算法，保留雪深和压实度。玩法采样压实度，几何读取雪深修正表面，材质据此改变外观。三者可以读取同一版积雪数据。

先做两个对照。增加阴影视图后，脚印深度应保持不变。关闭绘制后，只要玩法还在查询地表，积雪仍应按时推进。若前者使脚印加深，说明某个视图重复提交了模拟。若后者让地表停止更新，说明玩法错误地依赖了绘制。若接入还要求通用调度器识别“积雪”类型，就要找出缺失的输入、版本或执行约束，再判断是否需要扩展公共契约。
