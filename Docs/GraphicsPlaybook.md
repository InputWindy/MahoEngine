# Maho 图形性能优化手册

**从一条慢事件，找到几种原理不同、能被实机推翻的假设。** 以风之露台 T31 为起点，面向 PC 开放世界。历史数据来自独立实验工程，代码名和路线指该工程。未分发原素材、逐帧跟踪文件、私有回放宿主和抓帧图。下文 36 种方法是对公开实践的归纳。各行链接指向原团队的演讲、论文或技术文档。

**[T32–T40 实测与取舍](GraphicsTerrace.md)** 追踪了这些假设从单项验证到整帧复测的结果。材质行复用可优先开展跨场景验证。AO 轮换保留整条射线的遮挡峰值。太阳双射线节省了更多时间，但产生明显周期误差。紧凑输出即使写入相同格式的附件，也要另验舍入。

[实验范围及复核步骤](../Tests/Research/GPUDriven/README.md) · [固定路线实测摘要](../Tests/Research/GPUDriven/measurements.csv) · [实验记录模板](../Tests/Research/GPUDriven/TrialTemplate.md)

**拿到一个热点，先从三个方向各提一个候选。** 第一种保持结果不变，删掉重复工作。第二种改变计算的空间、频率或时间，把预算留给不确定区域。第三种改变表示，把在线求解换成查表、基底或学习模型。每轮先做成本最低、最有机会推翻假设的对照。

**风之露台的例子。** 对同一个阴影问题，可以让对径样本共享计算，可以让相邻帧互补，也可以只对估计不可靠的半影求精。三者分别改变单样本成本、采样分布和样本数量。先分开验证，收益不能直接相加。

## 先查问题，再选工具

按“工作有多少、每次有多贵、多久做一次、谁在等它”拆开一个热点。最后再问，玩家能否感知差异、交互是否依然可靠。下表的编号对应后文，可以直接全文搜索。

| 观察到的症状 | 先做一个可证伪的检查 | 优先尝试 | 先排除的误判 |
|---|---|---|---|
| 改分辨率，光照时间接近按像素数变化 | 对照同镜头、同覆盖率下纹理吞吐、带宽、指令和等待 | 05、07、14、19 | 像素相关不能直接推断为带宽受限 |
| 场景静止仍反复着色 | 统计同表面比例、相机静止和转身时的有效历史 | 09、10、11、15 | 画面没动，灯光、风和材质时间仍可能在变 |
| 太阳阴影贵 | 分开统计缺页、脏页、页重绘、屏幕查询和滤波 | 09、05、13、17 | 重画的页数少，仍可能要做昂贵的全屏查询 |
| 规则条纹、闪烁、拖影 | 固定样本数换序列，另测关历史和移动遮挡者 | 17、18、14 | 固定的深度偏差、漏遮挡无法靠多积几帧修好 |
| 大量细碎草叶或远景建筑 | 统计可见簇、亚像素三角、遮挡比例和每像素着色次数 | 01、02、04、22 | 主视图不可见的物体仍可能投影 |
| 多灯街区卡顿 | 数每簇候选灯的 P50、P99 与真正有贡献的数量 | 03、12、19 | 单太阳和短灯表通常不值得维护复杂的候选缓存 |
| 平均稳定，转身或传送时卡顿 | 冷热各走同一路线，标出首次编译、缺页、上传、退休等待 | 27、30、31、32 | 继续削减平均着色量可能掩盖冷启动问题 |
| CPU 等待很长 | 从迟到提交反查唤醒者，查同期 GPU 队列有无空洞 | 04、28、29、30 | 一个等待区间和另一条队列的执行常常重叠 |
| 布料、群集和植被很贵 | 固定姿态，改变速度、碰撞和风，查同输入是否对应多个结果 | 21、22、23、33 | 缺少速度和接触状态的代理不可能唯一恢复完整动力学 |
| 显存高或偶发分配失败 | 分别查进程内存、系统提交、显存预算和资源存活峰值 | 08、24、27、32 | 纹理变小、峰值分配降低和帧耗时下降是三个结果 |
| 想提高显示流畅度 | 同时记录真实渲染、显示间隔、输入延迟和 UI | 16、34、35、36 | 更多显示帧不等于更多模拟或输入采样 |

### 先约定怎么算赢

1. **先锁定关键路径。** 从迟到的一帧往回找。线程可能正在运行、等锁、已就绪但没获调度，或在等 GPU 归还资源。GPU 忙时进一步看 SM、纹理、L2、显存吞吐、寄存器和长依赖。没有硬件计数器时明确写“原因待测”。[微软 PIX 的 CPU 关键路径方法](https://learn.microsoft.com/en-us/windows/pix/timing-captures/critical-path-analysis) · [NVIDIA P3 方法](https://developer.nvidia.com/blog/the-peak-performance-analysis-method-for-optimizing-any-gpu-workload/)
2. **算净收益。** 暂按串行考虑，能省的时间约为“被跳过的原工作耗时 − 分类、验证、搬运、重建和失败补算的新增耗时”。并行时回到整帧关键路径实测。举例，某部分原为 1.00 ms，能跳过 60%，新增成本 0.45 ms，理想净收益只有 0.15 ms。若可跳过比例低于 45%，这套方案按此模型亏损。此例是预算演算。
3. **比较相同画质下的时间，也比较相同时间下的画质。** 先保留全质量参考，再比较候选。修复条纹、减少卡顿、压缩显存和提高平均吞吐分别记账。精准几何、动画碰撞和 UI 不接受“均值很好”作为放行依据。
4. **先做低成本的反证。** 同场景改变一个输入，例如只变像素数、可见实例数、活动灯数或移动物体比例。看时间斜率，做一次去掉某功能的诊断对照。编译器死代码消除和缓存变化可能放大差值，禁用功能的帧率不算优化结果。

## 36 种可组合的方法

每条都给出减少的工作、可追溯的例子、要观察的量和可能失效的情况。序号供检索，不代表收益排序。

### 一　让工作根本不发生

| 编号和方法 | 工业实践与省下的工作 | 怎样验证、什么时候停 |
|---|---|---|
| 01　先判可见，后求值 | 先写图元和实例标识，再给最终可见表面计算材质。减少被覆盖片元的昂贵求值和中间写入。[Visibility Buffer 原论文](https://jcgt.org/published/0002/02/04/) | 测覆盖深度、属性重建与材质总时间。透明、蒙版、纹理导数和细小图元可能抵消收益。 |
| 02　先预测再纠错 | Nanite 用上帧深度帮助首轮剔除，再以本帧深度复查有疑问的几何。主批先走，第二批修正误剔。[Epic，双阶段遮挡剔除](https://advances.realtimerendering.com/s2021/Karis_Nanite_SIGGRAPH_Advances_2021_final.pdf#page=75) | 测首轮拒绝率、二次补绘率、两轮深度构建总耗时。镜头瞬移后逐像素查漏绘。 |
| 03　缩小候选集合 | 把像素按三维视锥簇分组，只循环可能影响该簇的灯。可利用法线约束进一步排除无贡献灯。[Clustered Shading 原论文](https://research.chalmers.se/en/publication/161725) | 比较建表成本和减掉的灯光循环。双面材质与透射要单独验证，灯表很短时直接遍历可能更快。 |
| 04　把筛选和派发留在 GPU | GPU 生成间接绘制参数，减少 CPU 挨个决定、读回和提交。必要时压紧非空项。[Ubisoft 两条生产管线](https://advances.realtimerendering.com/s2015/index.html) · [Khronos 间接绘制示例](https://docs.vulkan.org/samples/latest/samples/performance/multi_draw_indirect/README.html) | 测 CPU 录制、队列空档、压紧和计数成本。可见比例很高时对照直接批量提交。 |

### 二　同帧内只算一次，少搬一次

| 编号和方法 | 工业实践与省下的工作 | 怎样验证、什么时候停 |
|---|---|---|
| 05　提取相同的中间结果 | 同一像素、同一线程组或同一物体若反复读取同位置同资源，复用子结果。跨线程可用子组交换。[NVIDIA 着色器指南](https://developer.nvidia.com/blog/advanced-api-performance-shaders/) | 先看编译产物是否已合并，再测采样数、寄存器、分歧与耗时。坐标、LOD、采样器、资源版本都须相同。 |
| 06　将判断结果传给下游 | AMD SSSR 分类后写出射线列表和去噪所需的块，后续阶段只处理列表。可推广到一次分类服务多个消费者。[AMD SSSR](https://gpuopen.com/manuals/fidelityfx_sdk/techniques/stochastic-screen-space-reflections/) | 测完整列表生产和消费成本。判断语义不同就只共享原始特征，避免把一张硬阈值图套给所有阶段。 |
| 07　把分析放到数据刚产生的地方 | 《战争机器 5》在色调映射时生成着色率提示，省去独立读取整幅 4K 颜色的往返。[The Coalition，VRS Texture Generation](https://devblogs.microsoft.com/directx/gears-vrs-tier2/) | 核对输入颜色空间、HUD、曝光和历史帧。融合后若寄存器暴涨、无法并行或引入读写冲突，退回独立阶段。 |
| 08　缩小表示或按需重建 | 用可证明范围内的位打包、量化或紧凑标识代替宽属性。以少量算术交换显存带宽。[NVIDIA 数据布局建议](https://developer.nvidia.com/blog/advanced-api-performance-shaders/) · [可见性缓冲](https://jcgt.org/published/0002/02/04/) | 同时看实际流量、解码和压缩率。标识位数要覆盖上限，法线、远深度和高速运动另做误差测试。 |

### 三　换一种东西复用

| 编号和方法 | 工业实践与省下的工作 | 怎样验证、什么时候停 |
|---|---|---|
| 09　增量失效与动静分离 | UE 虚拟阴影图按需维护页，跟踪投影物造成的失效，允许分别缓存静态与动态部分。[Epic 虚拟阴影图](https://dev.epicgames.com/documentation/unreal-engine/virtual-shadow-maps-in-unreal-engine?application_version=5.9) | 每层数冷页、脏页、淘汰页，列出最大失效源。旧包围体和新包围体都要覆盖，风动、光源旋转、大包围盒可能破坏局部性。 |
| 10　复用上帧的求值结果 | 用当前表面反投影到历史帧，验证匹配后少做一次昂贵求值。区域按相位轮换刷新。[Nehab 等，反向重投影缓存](https://gfx.cs.princeton.edu/gfx/pubs/Nehab_2007_ARS/NehEtAl07.pdf#page=1) | 统计有效命中、错误命中、失效补算和最长历史年龄。镜头切换、新露出、材质版本变化和不可靠运动必须重算。 |
| 11　把历史从屏幕移到表面或世界 | Lumen 用表面卡片留住材质与照明，以世界空间辐射缓存承载远处光照。镜头转开后仍能查找。[Epic 技术细节](https://dev.epicgames.com/documentation/en-us/unreal-engine/lumen-technical-details-in-unreal-engine?application_version=5.9) · [性能指南](https://dev.epicgames.com/documentation/en-us/unreal-engine/lumen-performance-guide-for-unreal-engine) | 测覆盖、更新延迟、驻留量与相机绕行后的复用率。复杂凹面、视角相关高光和快速变化的光照应单独处理。 |
| 12　复用候选样本 | ReSTIR 在时空邻域重用带权候选，重新评估当前像素的贡献。适合从大量潜在光源中抽样。[ReSTIR DI 原论文](https://research.nvidia.com/labs/rtr/publication/bitterli2020spatiotemporal/) | 测固定误差下的候选数、可见性验证和存储成本。偏差、能量损失与相关噪声需独立看。对风之露台的单太阳软阴影，优先级低。 |

### 四　把样本分给最难的位置

| 编号和方法 | 工业实践与省下的工作 | 怎样验证、什么时候停 |
|---|---|---|
| 13　廉价试探，困难区域补算 | 先查少量阴影样本，把主要开销集中在疑似半影。早期 GPU Gems 已展示这种策略。[软阴影自适应分支](https://developer.nvidia.com/gpugems/gpugems2/part-ii-shading-lighting-and-shadows/chapter-17-efficient-soft-edged-shadows-using) | 查全光、全暗误判和每个线程束实际执行的长路径。稀疏细叶可能被试探漏掉，四个值相同不能证明安全。 |
| 14　按不确定性追加样本 | AMD CACAO 先算基础 AO，按局部极差生成重要度图再追加样本。SSSR 还用历史亮度方差判断哪里加射线。[CACAO 重要度图](https://gpuopen.com/manuals/fidelityfx_sdk/techniques/combined-adaptive-compute-ambient-occlusion/) · [SSSR](https://gpuopen.com/manuals/fidelityfx_sdk/techniques/stochastic-screen-space-reflections/) | 记录单位加样成本带来的误差下降。稳定的错误也可能方差很小，保留低频抽查或独立几何依据。 |
| 15　按视觉频率选着色率 | 《使命召唤》把频率估计、像素打包和软件 VRS 串起来。《战争机器 5》用感知亮度边缘，针对不同阶段使用不同强度。[Infinity Ward，SIGGRAPH 2020](https://advances.realtimerendering.com/s2020/) · [The Coalition](https://devblogs.microsoft.com/directx/gears-vrs-tier2/) | 测被合并的实际像素、木纹、发梢、闪烁和 UI。相同三角形仍可能存在高频法线或贴图。 |
| 16　稀疏采样与重建 | Decima 在 PS4 Pro 上使用棋盘采样及专门的重建过程，减少一帧要着色的位置。[Guerrilla 技术说明](https://www.guerrilla-games.com/read/decima-engine-advances-in-lighting-and-aa) | 比较采样、重排、重建整条链。检查切镜第一帧、透明与运动细线。区分输出分辨率与实际求值密度。 |

### 五　控制误差的形态与时间行为

| 编号和方法 | 工业实践与省下的工作 | 怎样验证、什么时候停 |
|---|---|---|
| 17　重新安排采样误差 | 时空蓝噪声降低低频噪声的可见性，改善时域滤波的收敛。可先在固定样本数下修图，再试着降样本。[NVIDIA STBN](https://research.nvidia.com/publication/2022-07_spatiotemporal-blue-noise-masks) | 测局部空间谱峰、二帧和四帧闪烁、慢摇与高速运动。此步可能只改善画质，别记为省时。 |
| 18　独立积累并拒绝错误历史 | 阴影等标量信号可单独估算历史可信度和局部方差。历史样本少时加强空间滤波，新露出区域及时重置。[AMD 阴影去噪器](https://gpuopen.com/manuals/fidelityfx_sdk/techniques/denoiser/) · [Epic TSR 历史拒绝](https://dev.epicgames.com/documentation/en-us/unreal-engine/temporal-super-resolution-in-unreal-engine) | 测动态投影的残影长度与重置恢复帧数。静止地面上的阴影可以动，接收面速度无法完整表达遮挡变化。AMD 示例使用光追阴影，迁移的是信号处理方法。 |
| 19　近远场、低高频分开做 | Frostbite GIBS 在近处追踪，远处可回退到世界探针，还能借已有阴影图做部分遮挡查询。[EA，近远回退与次级阴影](https://advances.realtimerendering.com/s2024/content/EA-GIBS2/Apers_Advances-s2024_Shipping-Dynamic-GI.pdf#page=38) | 近景接触、锐利高光和远处平滑漫反射分开看。查接缝、漏光、动态延迟。这里可借分频原则，Maho 当前路径不开硬件光追。 |
| 20　把高维信号投影到低维基底 | 用少量代表矩阵和逐点权重逼近高维光传输，先按簇计算基底响应，再逐点组合。[微软 CPCA-PRT](https://www.microsoft.com/en-us/research/publication/clustered-principal-components-precomputed-radiance-transfer/) | 绘制基底数、误差、显存和重建时间的关系。几何变化会损害预计算结果，窄高光与硬阴影需更多维度。 |

### 六　替换昂贵的求解过程

| 编号和方法 | 工业实践与省下的工作 | 怎样验证、什么时候停 |
|---|---|---|
| 21　离线积分，在线查表 | Activision GTSO 以弯曲法线与可见锥概括遮蔽，预计算与 GGX 波瓣的积分，在线查四维表。[GTSO 论文，§6–7](https://www.activision.com/cdn/research/Practical_Real_Time_Strategies_for_Accurate_Indirect_Occlusion_NEW%20VERSION_COLOR.pdf#page=11) | 对照粗糙度、掠射角与方向极值。维度过多或随机纹理读取昂贵时，先同解析近似比较。这处理的是间接镜面遮蔽。 |
| 22　用少量控制量驱动大量细节 | 《孤岛危机》把整株弯曲和叶片细节交给程序化 GPU 计算。《对马岛之魂》让草、布与粒子响应一致的风向。[Crytek 植被](https://developer.nvidia.com/gpugems/gpugems3/part-iii-rendering/chapter-16-vegetation-procedural-animation-and-shading-crysis) · [Sucker Punch 风模拟](https://gdcvault.com/play/1027350/Blowing-from-the-West-Simulating) | 宏观方向、接触点和回弹先对齐，再看细节。近身交互、主视图、投影和运动向量要服从一致的位移。 |
| 23　学习求解器的输出或残差 | 将高质量模拟样本变成姿态到形变的函数，保留传统骨骼和碰撞，学习难表达的部分。关键姿势另存修正形态。[Epic ML Cloth](https://dev.epicgames.com/documentation/unreal-engine/machine-learning-cloth-simulation-overview?application_version=5.9) · [Detail Pose](https://dev.epicgames.com/documentation/unreal-engine/API/Plugins/DetailPoseModel/UDetailPoseModel?application_version=5.8) | 测未见动作、接触、穿插、模型与形态显存、批处理和切换开销。姿态相同而动力学状态不同时，需要显式状态或继续求解。 |
| 24　替换外观表示或压缩数据 | 神经材质可拟合深层材质图，神经纹理压缩可联合编码通道和不同 mip。前者可能省求值，后者可能主要省容量。[NVIDIA 神经材质](https://research.nvidia.com/publication/2023-05_real-time-neural-appearance-models) · [NTC 表 4](https://research.nvidia.com/labs/rtr/neural_texture_compression/assets/ntc_medium_size.pdf#page=10) | 计算解码、采样过滤、训练、显存和着色总账。另测简单材质与复杂多层材质，路径追踪论文数据无法直接外推到光栅管线。 |

### 七　让硬件做得更顺

| 编号和方法 | 工业实践与省下的工作 | 怎样验证、什么时候停 |
|---|---|---|
| 25　重排访问与工作顺序 | 对宽邻域全屏计算，改变线程组映射，让相邻组更容易重用 L2 数据。也可按材质或复杂度分桶减少执行分歧。[NVIDIA 线程组重排](https://developer.nvidia.com/blog/optimizing-compute-shaders-for-l2-locality-using-thread-group-id-swizzling) | 对照 L2 实际流量、命中、长依赖、排序成本和整帧时间。按材质排序可能破坏屏幕局部性，须双向比较。 |
| 26　把稳定条件提前到编译期 | Vulkan 专门化常量可让驱动提前去掉不用的分支、展开固定循环。[Khronos 专门化常量](https://docs.vulkan.org/samples/latest/samples/performance/specialization_constants/README.html) | 看机器指令、寄存器和首次编译卡顿。只为高覆盖且常用的组合生成变体，保留通用回退。 |
| 27　复用不同时存活的内存 | RDG 借资源依赖推导存活期，互不重叠的瞬时资源可以复用内存。Vulkan 可在支持时查询进程堆预算。[Epic RDG](https://dev.epicgames.com/documentation/unreal-engine/render-dependency-graph-in-unreal-engine?lang=en-US) · [VK_EXT_memory_budget](https://docs.vulkan.org/refpages/latest/refpages/source/VK_EXT_memory_budget.html) | 看峰值活跃字节、真实驻留和分配尖峰。跨帧历史、外部持有与异步队列会延长存活，别依赖旧内容。 |
| 28　缩窄屏障，重叠互补工作 | 根据最后写入和首次读取位置定义同步。在资源和硬件均有空余时把独立工作放到异步队列。[Khronos 屏障](https://docs.vulkan.org/samples/latest/samples/performance/pipeline_barriers/README.html) · [AMD 并发示例](https://gpuopen.com/learn/concurrent-execution-asynchronous-queues/) | 对比同步与异步的最终完成时间和显存。若同争带宽，重叠反而可能变慢。保留必需的数据可见性、所有权转移和跨帧依赖。 |

### 八　让大世界的工作按时到达

| 编号和方法 | 工业实践与省下的工作 | 怎样验证、什么时候停 |
|---|---|---|
| 29　改批次和并行粒度 | 让工作线程独立录制适量命令，分帧槽和线程管理池，减少串行提交前的等待。[Khronos 多线程录制](https://docs.vulkan.org/samples/latest/samples/performance/command_buffer_usage/README.html) | 扫描任务数和批量，观察最慢工人、提交空档和 P99。小命令缓冲太多会增加开销，GPU 满载时另看 CPU 余量。 |
| 30　提早准备首次使用的状态 | UE 在组件载入时收集可能需要的 PSO，提前异步编译。把不可预测的首用停顿变成可调度任务。[Epic PSO 预缓存](https://dev.epicgames.com/documentation/unreal-engine/optimizing-rendering-with-pso-caches-in-unreal-engine) | 统计未覆盖、准备过晚、启动时间与峰值内存。只复跑热缓存会隐藏首次卡顿。 |
| 31　按未来需求流送，远处换代理 | World Partition 可提前激活传送目标的加载源。HLOD 用合并、简化或实例化代理覆盖远处。[Epic 大世界分区](https://dev.epicgames.com/documentation/en-us/unreal-engine/world-partition-in-unreal-engine) · [HLOD](https://dev.epicgames.com/documentation/en-us/unreal-engine/world-partition-hierarchical-level-of-detail-in-unreal-engine) | 测高速穿行、突然掉头、传送时的到期率、上传峰值与代理切换。保留任务、物理、碰撞和远距投影所需数据。 |
| 32　把常驻单位从资产缩小到页 | 虚拟纹理通过屏幕反馈请求实际访问的页，减少无用纹理常驻。和预测式预取组合。[Epic 流送虚拟纹理](https://dev.epicgames.com/documentation/en-us/unreal-engine/streaming-virtual-texturing-in-unreal-engine) | 统计缺页等待、页表读取、反馈延迟和反复淘汰率。快速转身时保留粗级回退，检查模糊停留与纹理跳变。 |

### 九　决定多久更新、如何交付

| 编号和方法 | 工业实践与省下的工作 | 怎样验证、什么时候停 |
|---|---|---|
| 33　按重要性和预算调频 | UE Animation Budget Allocator 在游戏线程预算内选择骨骼更新频率与插值。适合可降频的非关键角色。[Epic 动画预算器](https://dev.epicgames.com/documentation/en-us/unreal-engine/animation-budget-allocator-in-unreal-engine) | 测节省的更新和新增插值耗时，限制最长停更和调档抖动。脚步、根运动、命中和交互事件须保真。 |
| 34　分帧维护并优先修复过期项 | Frostbite GIBS 分层轮转，以探针位置变化与环境情况决定更新优先级。Lumen 的直射与间接光缓存也能不同频刷新。[EA 探针调度](https://advances.realtimerendering.com/s2024/content/EA-GIBS2/Apers_Advances-s2024_Shipping-Dynamic-GI.pdf#page=18) · [Epic 更新频率](https://dev.epicgames.com/documentation/en-us/unreal-engine/lumen-performance-guide-for-unreal-engine) | 看队列积压、年龄分布、更新延迟和最坏收敛帧数。大变化立即重置，负载相同的对象错峰更新，避免每四帧集中爆发。 |
| 35　降低输入分辨率，重建高分辨率输出 | 用深度、运动和抖动历史重建输出，减少受内部像素数支配的工作。[Epic TSR](https://dev.epicgames.com/documentation/en-us/unreal-engine/temporal-super-resolution-in-unreal-engine) | 标明内部与输出分辨率，测重建自身成本。CPU 或几何瓶颈收益有限。另列画质档，原生 4K 目标单独保留。 |
| 36　生成中间显示帧 | 引擎提供深度、运动向量、去界面颜色等数据，结合呈现和节奏控制生成额外画面。[NVIDIA Streamline](https://github.com/NVIDIA-RTX/Streamline/blob/main/docs/ProgrammingGuideDLSS_G.md) · [AMD 帧生成](https://gpuopen.com/manuals/fsr_sdk/techniques/frame-interpolation/) | 测真实渲染、显示间隔、输入延迟和 UI 破损。当前无头无交换链测试不能验收显示 FPS，生成帧不用来推进物理或累积主视图历史。 |

## UE 布料给出的启发

一个区域看起来只有一件事，实际能替换的可能只有其中一层。以衣服为例，先分开角色姿态引起的变形、惯性和碰撞引起的摆动、表面的细小褶皱。

| 层次 | 它做什么 | 用在 Maho 前先问什么 |
|---|---|---|
| 物理求解 | Chaos Cloth 处理约束和碰撞，可为离线样本或运行时关键动态提供依据。[Epic Chaos Cloth](https://dev.epicgames.com/documentation/unreal-engine/panel-cloth-editor-overview) | 哪些结果影响玩法、穿插和轮廓，哪些只是表现细节？ |
| 学习代理 | ML Cloth 示例用姿态预测准静态形状，适合贴身衣物。文档明确指出无法复现披风摆动等动态。[Epic ML Cloth，限制](https://dev.epicgames.com/documentation/unreal-engine/machine-learning-cloth-simulation-overview?application_version=5.9) | 同一姿态下，急停和起跑的衣服是否应该不同？若应该，姿态输入就缺了状态。 |
| 残差修正 | Detail Pose 在 Neural Morph 预测上，为特定姿势额外保存与高质量目标的差值。Epic 的 5.9 插件索引已将旧 Nearest Neighbor 标为弃用。[插件状态](https://dev.epicgames.com/documentation/unreal-engine/API/PluginIndex/NearestNeighborModel) · [Detail Pose 机制](https://dev.epicgames.com/documentation/unreal-engine/API/Plugins/DetailPoseModel/UDetailPoseModel?application_version=5.8) | 能不能用小型解析模型解决大部分情形，只给误差最大的部分补细节？姿势数增加会带来多少存储？ |
| 执行方式 | NNE 提供模型推理接口。CPU 适合避免设备间搬运，普通 GPU 接口以 CPU 输入输出并产生同步，RDG 接口可在渲染图中使用 GPU 缓冲。[Epic NNE](https://dev.epicgames.com/documentation/unreal-engine/neural-network-engine-overview-in-unreal-engine?application_version=5.9) | 数据在哪里产生和消费，网络推理、变形、同步和带宽总和能省多少？ |

**先跑一个便宜的非神经基线。** 对同一批留出动作，依次比较低分辨率物理加插值、少量形态基底或查表、学习系数、学习系数加残差。以完整动作和不同碰撞情形划分训练与验证，避免把连续帧随机拆开造成虚高成绩。记录最大穿插、轮廓、迟滞、时间连续性和成本。对没有可靠输入的情况保留原解算。

**对应到渲染。** 可以先保留精确的主遮挡和接触项，用便宜模型估算平滑项，只为预测不可靠的像素追加真实采样。先用分段函数、极差图或小表做对照。如果可靠性判断已经够快，就没有引入网络的必要。若引入网络，应同时对比相同画质下的解析近似、PCA、查表与全计算。

### 三个反直觉案例

- **更高的 GPU 占用也能更慢。** NVIDIA 实验移除提前退出，活跃周期的平均驻留 warp 数由 37 增至 62，同一工作负载从 0.70 ms 增至 5.05 ms。占用只是诊断线索。[NVIDIA P3 表 1](https://developer.nvidia.com/blog/the-peak-performance-analysis-method-for-optimizing-any-gpu-workload/)
- **压得更小也能更慢。** 原始 NTC 论文在 RTX 4090 上绘制 3840×2160 全屏石材，神经压缩加随机过滤为 1.15–1.92 ms，三线性 BC7 为 0.49 ms。过滤方法不同，结论只适用于该测试，不能当作 5070 或新实现的预测。[NTC §6.5.2 和表 4](https://research.nvidia.com/labs/rtr/neural_texture_compression/assets/ntc_medium_size.pdf#page=10)
- **看起来减少了很多样本，整帧只能省一部分。** 《战争机器》团队给出的 RX 6900 XT 4K Ultra 测试中，VRS 质量档从 13.3 降到 12.3 ms。还要处理分类读写、屏幕空间效果的噪声与 UI。[The Coalition，Performance Results](https://devblogs.microsoft.com/directx/gears-vrs-tier2/)

## 风之露台怎样使用这套方法

### 先选统一的基线

见[固定路线汇总](../Tests/Research/GPUDriven/measurements.csv)。取历史引导材质与互补四射线的同一组 sun2、sun2b。RTX 5070，原生 3840×2160 可见性与输出，局部软件变速着色，Vulkan，单队列，无头，无硬件光追和插帧。两轮共 1,120 个提交间隔，1,116 张完整 GPU 图。此处没有新跑基准。

| 数据项 | 两轮合并 | 应该如何读 |
|---|---:|---|
| 平均间隔和吞吐 | 12.966 ms / 77.13 FPS | 固定步进，P99 23.412 ms。第二轮出现 CPU 录制和提交尖峰。 |
| GPU 各项合计 | 12.573 ms | 当前分项统计口径。不可再加 CPU 等待。 |
| 光照 | 2.676 ms | 含 AO、探针、直接光和半影滤波，子项尚无独立定论。 |
| 材质全流程 | 2.630 ms | 其中解析 2.083 ms，其他约 0.547 ms。分类、重置、计数、预留、散射、校验都已计入。 |
| 太阳可见性 | 2.392 ms | 屏幕上的阴影查询，和页重绘是不同工作。 |
| 可见性写入 | 1.447 ms | 已存在层级深度和第二轮剔除，先量它们实际节省了多少。 |
| 阴影页绘制 | 0.540 ms | 仅 PhysicalPageRaster 与 RigidPageRaster 的和，未计标页、分桶等。 |
| CPU 等待资源槽 | 8.675 ms | 先追溯 GPU 完成和资源退休，不能假设加槽就能省 8.675 ms。 |
| 草场更新 | 0.007 ms | 只包含 GrassField。草叶带来的材质、绘制、投影和运动成本落在其他阶段。 |

独立的 42 秒实时结果为 83.59 FPS，P99 17.82 ms。它按墙钟推进，没有分段 GPU 计时。此前常说的 2.633 ms 光照来自另一套 Stable 对照。不要把三组数拼成同一帧。

**300 FPS 意味着每个真实渲染帧约 3.333 ms。** 按上述 GPU 分项静态相减，即使把光照、材质全流程和太阳可见性三个耗时全部扣掉，其余仍约 4.875 ms。这是工作量量级的说明，不能当作停用功能后的实测。继续按最高耗时迭代，同时寻找一次能减少多个阶段读写或工作量的办法。

### 按路线重排，热点会换位

下表是本次对 T31 已有原始 CSV 的重算。沿用 T31 分段 的图编号，取每轮第 561–1118 张 GPU 图，同图同名事件相加。可用同格式的两轮导出数据复核。[分段复算脚本](../Tests/Research/GPUDriven/terrace_trace.py)

| 路段 | 完整图数 | 光照 ms | 材质全流程 ms | 太阳可见性 ms | 可见性写入 ms |
|---|---:|---:|---:|---:|---:|
| 开场 | 44 | 2.738 | **2.907** | 2.231 | 2.013 |
| 步行 | 80 | 2.660 | **2.899** | 2.143 | 1.965 |
| 奔跑 | 280 | 2.665 | **2.766** | 2.273 | 1.619 |
| 交互 | 276 | **2.697** | 2.476 | 2.496 | 1.302 |
| 自由相机 | 148 | **2.632** | 2.445 | 2.573 | 1.056 |
| 起身 | 136 | **2.681** | 2.490 | 2.427 | 1.282 |
| 返程 | 152 | 2.686 | **2.744** | 2.390 | 1.483 |

**材质在四段排第一，光照在三段排第一。** 可见性写入从自由相机的 1.056 ms 到开场的 2.013 ms，接近两倍差距。优先把开场和自由相机选成一对反差镜头，核对细小三角、覆盖率、完全同键的 2×2 块和额外纹理访问。仅凭分段均值无法判断原因。

**CPU 慢帧集中在奔跑段，两轮的主要等待不同。** sun2 有 2 个间隔超过 20 ms，最慢的 tick 726 为 23.09 ms，其中 20.25 ms 在等资源槽。sun2b 有 18 个，均落在 tick 648–728。最慢的 tick 700 为 54.57 ms，投影准备 28.83 ms、录制相关区间 22.59 ms、等资源槽仅 0.01 ms。第一轮同一 tick 投影准备 0.42 ms、录制相关区间 1.10 ms。区间是墙钟时间，线程调度、内存压力与真实处理量尚未拆开。不能直接把 28.83 ms 当成可消除的投影算法成本。

### T31 提出的对照计划

以下保留实验前提出的假设。A 的成本分解、B 的分类复用、C 的对径采样和 E 的长尾定位已有[后续结果](GraphicsTerrace.md)。D 的跨场景验证仍待开展。

**A　把光照拆成能归因的成本。** 工具 05、14、19。检查 LightingResolve.cpp 和 场景绑定。

1. 留下完整版本。分别替换 AO 和弯曲法线求值、半影滤波、探针漫反射与探针反射、局部灯循环。尽量保留下游依赖，核查编译器是否连带删掉别的代码。若多个子项处于同一着色器，时间戳不能直接夹在函数之间。用单因素变体、编译产物、硬件计数器交叉归因，各差值不能直接相加。
2. 优先试相同查询复用。在启用探针反射且没有环境立方体覆盖的路径上，正向漫反射与反射用相同的世界位置和偏移法线，区别是方向。对每个坐标轴检查方向选中的探针面，匹配时共享 GDFace 的两次纹理读取。保留两套权重、各自的天空方向和边界混合。背透法线相反，独立处理。
3. 体积内部、两项都执行时，源码层面两项合计原有 12 次 textureLod，理论上可变成 6–12 次。先测适用像素、同面比例、实际采样指令、寄存器和整帧毫秒。若编译器已消除或分歧吞掉收益，结束该分支。
4. 若 AO 确实主导，另开一轮基础采样加重要度补样。对照仅减少方向、内联补算和压紧后独立补算三种路径。保留薄叶、台阶接触和运动遮挡的完整路径。

**B　让材质分类真正只读一次。** 工具 05、06、07、15。检查 [历史引导、计数和散射](../Tests/Research/GPUDriven/Worklist.comp)。

- 先在已有 2×2 分类中比较完整几何键。不同绘制或图元直接走原细路径，同键时再读历史颜色和深度。将同键标记、材质行和着色率许可传到计数与散射，独立覆盖校验保留。不同键的像素即便共用材质也不能偷换成同一表面。
- T30 的 20 帧覆盖统计中，完整的 2×2 块覆盖约 99.99% 的可见像素，同三角块仅覆盖 49.40%。这提示大约半数块可能无需查询历史。它来自上一轮采样画面，需在 T31 的各个路段重新计数。跳过一半查询也不等于把分类耗时减半。
- 分别记录同键覆盖、跳过的历史读取、分类和消费端总耗时。验证计数、越界、奇数边界、资源失效和关闭功能路径。现有 T31 只用历史颜色指导本帧着色率，尚未缓存上帧完整材质。
- 另做 The Coalition 式融合对照。仅在已有遍历能得到正确的无 HUD 输入时，顺带输出下一帧细节提示。校准曝光，避免把色调映射后的梯度直接当线性空间阈值。读写、重投影和失配都算入成本。

**C　把太阳查询和纹路作为两个问题。** 工具 05、13、17、18。检查 [实验太阳采样](../Tests/Research/GPUDriven/Sun/Sun.glsl) 与同帧参考。

- 性能线保留四个样本。本次按着色器里的置换常量 `0x34712560` 枚举了 8 个扇区与 2 种奇偶选择。全部 16 种组合中，第 0 与 2 槽、第 1 与 3 槽得到的索引均只差方向位，因此各对的分层索引相同。可尝试共享圆盘半径、相位和分层距离，分别维护正反方向的页地址、斜率、覆盖层和命中状态。此检查只确认索引关系。还需查编译产物和寄存器，验证缺页回退、斜坡、自遮挡和采样顺序。
- 画质线固定 TAA 和射线数，比较当前互补分组、时空蓝噪声置换、独立阴影历史。每次只改一项。若图案锁在世界或页边界，先排查偏移、页精度和滤波。若跟随采样相位，再处理序列。增加关历史对照，分辨 TAA 和采样器的贡献。
- T30 Guard 已出现内联补算比 F15 贵约 1.21 ms 的例子。先统计补算像素与触发补算的线程束比例。只有困难区域足够集中才值得再做列表。T31 的四帧周期下降而两帧周期上升，不能只验静帧。

**D　找出工作量为何随场景放大。** 工具 01、02、09、22、31、32。检查 可见性路径 与 风与踩踏。

- 在同镜头诊断草的覆盖、蒙版开销、投影页失效和运动成本，分开看静草、仅风、风加踩踏。开关仅用于归因。按远近记录每像素覆盖和每层脏页，测远景簇代理、动静页分离的收益。若已有同类优化，先核对命中率和失效原因。
- 让近身交互、阴影和速度使用同一位移来源，避免脚下草动了但影子不动。游戏判定和近景触碰保持原精度。先过密林、街区、多角色与突然转身，再讨论推广。

**E　单独追 P99。** 工具 27、28、29、30、32。检查 原始阴影测试记录 和 单队列入口。

- 复现慢帧时关联帧号、线程就绪与运行、提交、栅栏、资源槽、分配与退役、系统提交余量和显存预算。判断是 CPU 到得晚、GPU 工作过长、两边同步还是外部压力。此前一次设备缓冲创建失败不足以锁定根因。
- GPU 若已连续忙碌，优先减少关键工作，别靠增加在途帧美化 CPU 等待。若 GPU 有气泡，再分别试命令粒度、提前创建和缩窄屏障。只有确实存在独立工作窗口时再评估异步队列，另看延迟和显存。

### 让一个场景的实验成为可复用能力

每轮留下四样东西。**输入契约**记录可用的几何身份、资源代际、时间、视图和运动。**失效规则**覆盖新露出、切镜、形变、光源变化、分辨率和提交失败。**诊断图**显示覆盖、置信度、历史年龄、回退原因和成本。**基准对照**保留原路径和每项开关，覆盖森林、密集街区、快速穿行、群集与动态破坏。

可以让材质、AO 和阴影共享深度、法线、运动和局部变化统计，各自决定是否复用。木板上的文字影响材质细节，路过的人影影响直射可见性，远处天空照明可能两者都不受影响。单一的“历史有效”布尔值无法表达这些区别。下一轮最有价值的工程产物是让每种拒绝理由和实际节省的工作量都能在 trace 中被看见。
