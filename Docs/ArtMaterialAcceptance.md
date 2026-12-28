# 材质表达第一阶段验收

本轮基于 `gameengine` 的 `784a7ec` 完成材质表达专项验收，Graphics 已整体恢复冻结。材质使用方式与适用范围见[材质约定](ArtMaterials.md)。场景转换、外部输入和命令行见[回放样例](../Samples/GraphicsValidation/README.md)。延续[此前的场景验收](ArtSceneAcceptance.md)，这里单独检查跨路径复用、动态轮廓和性能开销。

## 可靠性

- Windows x64、Vulkan、NVIDIA GeForce RTX 5070。Development 动态链接与 Shipping 静态链接均完成配置和全量构建，CTest 各通过 137/137，用时 85.01 和 70.31 秒。Development 启用 Vulkan 验证。两种配置下各对 GPUDriven、ShadowFeature、ForwardPipeline 追加两轮连续复跑，全部通过。
- Android ARM64、API 26，使用已有 NDK 构建配置交叉编译两种配置的 Material、Geometry、Visibility、Material Resolve、Forward、Sprite、CSM 和 VSM 相关静态库。移动档像素与计时来自 Windows。未做 Android、iOS 移动实机验收，未做 macOS 或 Linux 原生运行。
- [逐像素验证](../Tests/Integration/GPUDrivenMotionTests.h) 固定相机、静止物体，只改变材质时间。直接绘制、硬件可见性、分桶解析和 64 位原子软件光栅各跑七个时刻，每图 128×128，共 458,752 处颜色、深度捕获和 RGBA16F 运动样本。遮罩直绘与不透明几何同图。独立解析式核对位移方向、阈值相等、原始 UV 跨越负值、静止、反向、正负零、重新出现的像素和背景。错误采样槽、缺少位移边界、非有限时间和不一致的捕获会被拒绝。
- [材质通道](../Tests/Integration/GPUDrivenChannelTests.h) 覆盖单独提供 UV1 或顶点色、蒙皮、样条、地形、量化与流送。使用真实 NMC3 页面检查 LOD 边界、BVH 剔除和移入视口。流送资源先在两个飞行槽各驻留一次，之后切换材质时间不重传几何或重建常驻资源。4096 份材质、32 份程序、8192 个实例的数据更新与恢复未触发重编译。
- [投影包](../Tests/Integration/GPUDrivenShadowAdapterTests.h) 验证同一材质所驱动的主视图、CSM 和实时 VSM。四页场景中局部动画时重画一页，暂停后四页命中。8192 实例、24576 簇保留两个 CSM 区间，三视图预热 144 图后连续 96 图，动画路径未创建或销毁 RHI 缓冲、纹理与堆。独立 CSM 另测同编号换程序和错表拒绝。
- [前向测试](../Tests/Integration/ForwardAtlasCases.h) 核对 Mobile Forward 与 Forward+ 的采样、轮廓和 CSM。Shipping 桌面模拟 320×180、2048 实例、32 盏灯、96 张图，图集动态材质的 Forward 区间 P50 分别为 45.31 和 98.56 微秒。两组均无稳态资源创建或销毁。Forward 未增加独立 Velocity 输出。

```powershell
foreach ($preset in 'windows-development','windows-shipping') {
    cmake --preset $preset
    cmake --build --preset $preset --parallel 9
    ctest --preset $preset -j 1 --output-on-failure --timeout 140
    ctest --preset $preset -j 1 --output-on-failure --timeout 140 --repeat until-fail:2 -R '^Graphics\.(GPUDriven|ShadowFeature|ForwardPipeline)$'
}
```

## 浮空岛

使用外部导出 v1 的 1009 个材质分段、16,562,697 个顶点、19,750,468 个三角形、126 份材质、96 张纹理、13 个机位。真实几何、基础材质与相机来自原场景。测试层在 11 份遮罩材质和一份不透明材质上加入动态轮廓、额外采样、UV1 与顶点色。原始文件没有提供这些通道或动画逻辑。回放使用完整静态几何、实时方向光 VSM、GPU 可见性、时域重建、OIT 和离屏输出。NanoMesh 流送、骨骼与样条另用契约测试验证。

Shipping 1800×1200，单图形队列，按原始、固定新材质、连续动画三组循环换序运行三轮。每次在近景 `leaflet` 预热和回收后测量 96 张图。先在每轮内计算分位数，再取三轮中位数。每组回收的稳态计时样本分别为 285、285、288。GPU 耗时是按图形队列累计的 Pass 时间，包含表内阴影，不能据此推算呈现帧率。首图包含首次几何驻留，未计入离线转换、加载或编译。

| 输入 | 首图 GPU ms | 稳态 GPU P50 / P95 ms | 阴影 P50 ms | RenderFrame P50 ms | 几何驻留 MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| 原始 | 26.474 | 3.106 / 3.366 | 0.219 | 0.528 | 478.84 |
| 新材质，固定时间 | 29.307 | 3.467 / 3.793 | 0.213 | 0.531 | 603.06 |
| 新材质，连续动画 | 29.042 | 4.176 / 4.569 | 0.908 | 0.558 | 603.06 |

- 固定新材质相对原始输入同时启用更多通道、额外采样、轮廓程序及 Velocity。几何增加 130,253,944 字节。可选通道按绝对顶点编号分配至最后一个有数据的顶点，未提供的中间区间也占用存储。复用原图时，材质纹理仍为 193,460,684 字节。各组稳定区间均无几何上传、设备复制、临时资源创建销毁或主动回读。
- 从固定时间切换到连续动画，图形队列 P50 增加约 0.709 ms，阴影区间增加约 0.696 ms。VSM 光栅化中位数由 0.012 增至 0.353 ms。固定机位仍需刷新动态遮罩和位移涉及的投影页。其余 12 个机位逐一切镜，动画组单次切镜最大值为 8.939 ms，出现在 `bough`。这些机位为重置时间的切镜采样，未持续测量其动画稳态。
- 原始输入与既有 15 张图逐轮比较，共 45 次。其中 44 次无 RGB 差异，一次 `landscape` 有 2 个像素不同，单通道最大差值 14/255。新材质的第 2、3 轮与同配置第一轮对照。连续动画、固定材质均通过。0.75 秒形变回到零、动画结束后切镜复位均恢复初始图，RGB 差异为零。另一路主动取消提交后保留时域历史的恢复图，相比参考重复帧有 13/2,160,000 个像素不同，最大差值 41/255，满足场景回放容差。该比较不作逐字节确定性保证。
- 1800×1200 的异步计算和 Development 验证层回放各与单队列 Shipping 动画的 17 张参考图比对，均无 RGB 差异。另跑 Shipping 3240×2160 动画压力测试，256 张稳态图 GPU P50 / P95 为 7.831 / 8.245 ms，最大 8.483 ms。各回放均通过预算拒绝、恢复、回收和时域检查，设备未报告验证错误或警告。
