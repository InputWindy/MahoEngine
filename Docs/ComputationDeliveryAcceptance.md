# 分层计算 P8–P12 交付验收

2027-01-01，Windows x64。沿用[计算架构冻结稿 v1](ComputationFreeze.md)和 [P0–P7 的职责分工](ComputationAcceptance.md)。本轮补足跨图交付、生产身份、持久化、投影、状态续算与实际设备负载。下面的字母是复查时保留的反例编号。全部使用可在公开接口下构造的通用数据。

## 新项目接入

| 需要的能力 | 从这里开始 | 项目持有的事实 |
|---|---|---|
| 跨图求值、异步确认 | [交付与时间线](../Plugins/ComputeGraph/README.md) | 谁可以提交、版本命名空间、语义、最大允许延迟 |
| 主机模拟、烘焙及接续 | [ReplayTo](../Plugins/ComputeGraph/Public/ComputeGraph/Replay.h)、[CookOutput 和 CookEvolution](../Tools/ComputeBake/README.md) | 初态、历史是否完整、每步的外部输入和可复算的内容身份 |
| 设备上的有状态场 | [设备版本和读回](../Plugins/ComputeGraph/Device/README.md) | 存储、输入修订、同步点、精度与故障恢复策略 |
| 材质及投影物 | [材质变体](../Tests/Integration/ComputeSurface/README.md)、[几何接入](../Plugins/Graphics/Features/GeometryRenderFeature/README.md) | 阶段用途、位移范围、资源绑定及投影意图 |
| 发射器 | [状态与预算](../Plugins/ComputeGraph/Particles/README.md)、[设备列直绘](../Plugins/ComputeGraph/Rendering/README.md) | 事件顺序、身份、列、容量、透明排序、超预算时的取舍 |
| 地表查询 | [三角面采样](../Plugins/ComputeGraph/Field/Public/ComputeField/SamplingGrid.h)、[持续宿主](../Samples/ComputeDunes/README.md) | 网格拓扑、单位、输入历史、存档和参与者生命周期 |

执行图负责逻辑依赖和确认，TaskSystem 执行主机工作，RDG 管理设备依赖和提交，几何与表面程序在所属领域内求值。项目可只用其中一条路径。无图形服务器不需要着色器、离线编译器或模拟的图形后端。

## 反例回归

| 编号 | 修复和可复查的断言 | 自动回归 |
|---|---|---|
| A | 捕获 Height=6 后剩余签名只要求主机 X，X=2 得 8。原程序签名单列，禁止把主机闭包当设备程序 | [Compute.Expression](../Tests/Integration/ComputeExpression/Cases.cpp) |
| B | 8 至 10 步的结果跨图保留整个区间，拒绝精确步 8 和以它为精确前态，允许第 10 步滞后 2 步的消费者 | [Compute.Graph](../Tests/Integration/ComputeGraph/Cases.cpp) |
| C | 同步确认与异步票据分离。取消后重试相同步号，迟到的确认、取消、旧世界和错误所有者无法接纳新候选 | [Compute.Graph](../Tests/Integration/ComputeGraph/Cases.cpp) |
| D | 同一演化端口能从 5 推到 6，拒绝错误前态步号。重放可从 0 和任一有效检查点开始，失败时就地输出仍是原值 | [Compute.FunctionCook](../Tests/Integration/ComputeFunction/CookCases.cpp)、[Compute.Function](../Tests/Integration/ComputeFunction/Cases.cpp) |
| E | 显式无时间的 3×2 能烘焙。精确第零步与无时间请求不可混用。主机烘焙遇到设备录制依赖时回调次数为零 | [Compute.FunctionCook](../Tests/Integration/ComputeFunction/CookCases.cpp) |
| F | 拒绝用同类型的 Density 程序覆盖 World。保留普通中间值替换，跨图检查语义和宽度 | [Compute.Expression](../Tests/Integration/ComputeExpression/Cases.cpp)、[Compute.Graph](../Tests/Integration/ComputeGraph/Cases.cpp) |
| G | 首行 239、37 行、第 5 步声明输入 7，实际全程为 8 或仅首步为 8，都在编码前失败。改正后验证热复用及第 5、8 步每一行。旧生产协议的源文件不能提供命中 | [Compute.FunctionCook](../Tests/Integration/ComputeFunction/CookCases.cpp)、[独立进程](../Tests/Integration/ComputeFunction/RoundTrip.cmake) |
| H | 显式 Raw 同时接受 MARD 和 MARC 开头的四字节数据，读写均按 Raw 处理 | [Integration.ComputeDataBakeCases](../Tests/Integration/ComputeField/ComputeDataBakeCases.cpp) |
| I | 单事件上限为 3 时拒绝产生 4 个后代的父候选。同一步允许以修正后的输入重试 | [ComputeParticleCases](../Tests/Integration/ComputeParticles/Cases.cpp)、[Compute.Emitter](../Tests/Integration/ComputeEmitter/Cases.cpp) |
| J | 同一步的重复输入须一致。改变风力必须从较早状态重演，改变未来风力允许分叉 | [Compute.Emitter](../Tests/Integration/ComputeEmitter/Cases.cpp)、[Compute.EmitterProcess](../Tests/Integration/ComputeEmitter/RoundTrip.cmake) |
| K | 网格采用 B–C 对角线。服务端在 (8.5, 8.5) 取 0.53139651 米，验证两个三角形以及实际绘制深度 | [Compute.DunesProcess](../Samples/ComputeDunes/RoundTrip.cmake)、[驻留绘制](../Samples/ComputeDunes/Rendering/Resident.md) |
| L | 原源文档与组合形变程序不匹配时拒绝保存。有效的新版表示在打包、解包后保留位移、上界、覆盖和插值，像素边界实际移动 | [Integration.MaterialXAsset](../Tests/Integration/MaterialXAssetTests.cpp)、[Graphics.MaterialX](../Tests/Integration/MaterialXRenderTests.cpp) |
| M | 中途创建的发射器不能以空状态冒充完整历史。独立消费者在第 2 步重建 9 粒扬沙，服务重启后续算与持续运行逐字节一致 | [Compute.Dunes](../Samples/ComputeDunes/Private/RuntimeCases.h)、[Compute.DunesProcess](../Samples/ComputeDunes/RoundTrip.cmake) |
| N | 底色变体拒绝发光请求，按输出集合生成独立绑定。标准编译入口能生成部分变体，验证掩码、资源误绑与缓存失效 | [Integration.MaterialXCompiler](../Tests/Integration/MaterialXCompilerTests.cpp)、[材质矩阵](../Tests/Integration/ComputeSurface/README.md) |
| O | 内部生成与外部传入的版本 1 拥有不同身份。跨图使用完整来源，重置或切换世界不能误命中 | [Compute.Graph](../Tests/Integration/ComputeGraph/Cases.cpp) |

## 运行时与离线交接

**P8**　已提交的主机结果通过 `Deliver` 和 `BindDelivery` 传递。原始 `TSample` 仅供拥有单点时间和内容身份的生产者使用。禁止用最早步号手工压缩多个时刻。单线程顺序宿主仍可使用步号确认，异步宿主须持有 `TTimeline::FTicket`。票据不提供跨线程写权限。

**P9**　[电量示例](../Samples/ComputeFunction/README.md) 的离线与实时执行复用同一个演化输出。独立进程分别从第 0、1、3、4、5 步补到第 5 步，核对执行次数、源文件及正式资产。热命中跳过绑定和编码，显式起点仍须由领域解码和核验。版本由 `Identify` 从实际输入推导。引擎无法检查项目回调会不会遗漏某个因果输入。

- [设备水波](../Tests/Integration/ComputeRDG/DeviceBake.cpp) 逆序取回第 4、7 步，核对生产版本、请求、取消重试与长度。发布旧帧时新帧仍有效。377 个单元与主机参考的实测最大误差为 0，容差为 1e-5。
- [原始包](../Tests/Integration/ComputeField/ComputeDataBakeCases.cpp) 覆盖 12 个目标根并发填充同一缓存、超长缓存、损坏回退与普通发布失败回滚。[热替换](../Tests/Integration/ComputeSparkBake/Cases.cpp) 在同一挂载和快照槽内换包 128 次，8 次故意使用过期的登记信息。失败、版本不符或票据被替换不丢失上一份可用样本。每次回收后资产服务的驻留字节回到起点。
- 本地发布以运行时资产为最后替换点。进程中断或断电时不保证源、元数据和目标跨文件原子提交。独立 DDC 目录必须可信。大块资产仍需分块并预算解码，快照解码在 Poll 的调用线程执行。

**P10**　[双相机](../Tests/Integration/GPUDrivenMotionTests.h) 改变捕获顺序后检查实际速度和覆盖历史。独立 [CSM 与 VSM](../Tests/Integration/GPUDrivenShadowAdapterTests.h) 关闭位移时只要求覆盖所读的槽，包含零贴图和稀疏槽。启用位移的实例仍需所用输入。主绘挂载保留完整材质，按用途削减实际导入和驻留。普通完整 SURF v1 保持可读，新增表示使用 v2 负载。旧试验性 v1 部分程序缺少可靠的输出掩码，必须从源重新编译。

**P11**　[独立发射器](../Tests/Integration/ComputeEmitter/README.md) 把可重建状态的有界输入记录交给资产系统。第 2 步有两个待发事件，独立进程恢复后再运行四步，比对所有列、事件和变更后的分支。示例上限为 64 步。[预算](../Plugins/ComputeGraph/Particles/Public/ComputeParticles/Population.h) 用 1,000 次发射器请求竞争 10,000 行，示例准入 138 个，峰值 9,936 行。行数预算不等同于内存或 GPU 毫秒预算。

[设备直绘](../Tests/Integration/ComputeGeometry/README.md) 以 67 个物理槽承载 64 个逻辑槽和轮换空间。48 帧含 9 次取消重试，共核对 786,432 个像素位置。满载、退场到零、换行、同槽替换和重生均不靠读回模拟列决定绘制数。覆盖主视、透明、运动、深度及同图阴影视图。固定容量路径每图写 13,312 字节，空帧也写。独立主机 CSM/VSM 无法直接消费同图 GPU 粒子列，任意透明重排和动态扩容未纳入这份契约。

## P12 反向验证和实际负载

[天气](../Tests/Integration/ComputeWeather/README.md) 用多个位置的植被同时读取水面和积雪，验证 7×5、13×9 与 25×17 不同精度的格点，在 1,122 次归一化采样和 13 帧实际绘制中核对风、接触、染色、主深度与投影的影响范围。

[动态沙地](../Samples/ComputeDunes/README.md) 的服务端和本地重放共享三角面采样及候选状态机。主机连续运行 4,096 步。独立进程在第 143 步保存，再运行 113 步，最终文件与一次运行 256 步逐字节相等。当前扬沙最多保留 4 步记录，因为发射规则没有子发射和粒子反馈。改规则前要重新计算历史上限。标准输入输出宿主没有网络传输协议。

[驻留测试](../Samples/ComputeDunes/Rendering/Resident.md) 使用同一设备和相同驻留资源。压力模式连续绘制四轮，每轮从指定初态重新开始 256 步，按 A、B、A、B 切换配方。实测如下，Windows x64 Shipping，RTX 5070，Vulkan，无窗口，每视图 144×144，17×17 沙地。

| 观测项 | 一次完整回归中的记录 |
|---|---|
| 生命周期 | 1,024 步，16 次取消重试，8 次副视图退出、8 次重新加入，3 次拒收旧配方检查点 |
| 画面 | 256 个单视帧，768 个双视帧，164 组异步采样，663,552 个位置，最大高度误差 0.2383 毫米，82 组重放逐字一致 |
| 传输 | 508 个局部变化帧合计上传 36,576 字节，整场基准 1,174,496 字节。风雨帧整场更新。设备完整顶点输出 4,775,936 字节，诊断读回 6,047,008 字节。帧循环阻塞上传和读回为 0 |
| 峰值与回收 | 缓冲 280,588 字节，别名堆 2,958,720 字节。不同统计量不相加。自有资源释放 197,700 字节，拆卸后新入队和仍待回收资源均为零 |
| CPU 提交 p50 / p95 / p99 | 单视 129.3 / 284.8 / 345.1 微秒，双视 157.1 / 202.8 / 273.3 微秒 |
| GPU 可用区间内各 Pass 耗时之和 p50 / p95 / p99 | 单视 28.1 / 33.1 / 35.7 微秒，双视 45.6 / 54.5 / 57.0 微秒。共 984 个有完整时间戳的图 |

在飞的资源可暂留至下一个安全回收点。Development 复测记录到过暂留，按两个周期比对增长并在拆卸完成后检查清零。采样环按票据关联不可变场与视图，最多四个并行槽。显示、网络、完整扬沙和独立阴影没有同时运行在这条测速路径上，不折算游戏帧率。

## 复现和迁移

[统一目标](../Tests/ComputeAcceptance.cmake) 随测试配置启用。只编译当前配置提供的目标。检查结果时应同时核对总数、失败、跳过和所选后端。下例从仓库根目录运行，依赖使用已准备好的本地缓存。

```powershell
$opts = '-DBUILD_TESTING=ON -DMAHO_BUILD_SAMPLES=OFF -DMAHO_TEST_GAME_TRANSPORT=OFF -DMAHO_BUILD_ISLAND_PREVIEW=OFF -DFETCHCONTENT_FULLY_DISCONNECTED=ON'.Split(' ')
cmake --preset windows-shipping @opts -DMAHO_TEST_EXTERNAL_PROVIDERS=ON -DMAHO_BUILD_ASSET_COMPILER=ON -DMAHO_ASSET_MATERIALX=ON "-DMAHO_MATERIALX_ARCHIVE=$env:MAHO_MATERIALX_ARCHIVE"
cmake --build --preset windows-shipping --target VerifyMahoComputation
cmake --preset windows-development @opts -DMAHO_TEST_EXTERNAL_PROVIDERS=ON -DMAHO_BUILD_ASSET_COMPILER=OFF -DMAHO_ASSET_MATERIALX=OFF
cmake --build --preset windows-development --target VerifyMahoComputation
cmake --preset windows-shipping -B Build/compute-cpu @opts -DMAHO_TEST_EXTERNAL_PROVIDERS=OFF -DMAHO_BUILD_ASSET_COMPILER=OFF -DMAHO_ASSET_MATERIALX=OFF -DCMAKE_DISABLE_FIND_PACKAGE_Vulkan=ON "-DMAHO_DEPS_CACHE_DIR=$PWD/Build/compute-cpu/Empty"
cmake --build Build/compute-cpu --config Shipping --target VerifyMahoComputation
```

| 本地配置 | 实际结果 |
|---|---|
| Shipping 静态，含工具和外部图形提供者 | 51/51 |
| Development 动态，无离线工具 | 38/38，两组驻留测试另各连续通过 5 次 |
| Shipping 最小配置，无 Vulkan、外部提供者和资产编译器 | 16/16 |
| 单独构建服务端 | 关闭测试、Vulkan、外部图形提供者与资产编译器，开启 `MAHO_BUILD_COMPUTE_DUNES`，独立启动成功 |

三组计数有交集，本轮均无跳过。还将 Shipping 生成的成品交给无编译器的 Development 电量、发射器和服务端程序读取。最小配置的沙地消费者分别读取独立服务端和 Development 生成的检查点。保留不兼容输入和损坏数据的失败分支。

涉及公共头或动态接口的消费者须一起重编。旧 `TOutputCodec` 调用须增加实际生产身份回调。旧的未验证成品若可能来自错误绑定，应从可信输入重新生成后部署。通过验收的内容限于以上公开契约。未验证跨硬件位级确定性、完整开放世界流送、设备丢失自动恢复或移动端性能。
