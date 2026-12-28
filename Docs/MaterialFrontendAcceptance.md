# 材质公共前端与浮空岛验收

> 本页记录第一轮的基线和当时的能力边界。具名图资源、顶点插值和独立程序调度的后续验证见[材质程序验收](MaterialProgramsAcceptance.md)。

本轮以 `gameengine` 的 `89dc1fa` 为起点。功能入口见[材质编写](ArtMaterials.md)、[项目光照与 GBuffer](SurfaceLighting.md)、[交互与离屏运行](../Samples/GraphicsValidation/README.md)。上一阶段的结果保留在[原验收记录](ArtMaterialAcceptance.md)。

## 架构边界

- [公共前端](../Plugins/Graphics/Material/Public/Material/SurfaceCompiler.h) 接收有名称和类型的输入、位移、覆盖率与表面计算。它根据实际使用分配绑定、校验访问阶段，产出拥有自身数据的材质程序。GLSL 负责计算，目标编译仍负责具体类型和语法诊断。
- 新的资产生成器或源语言能生成相同程序时，可以在项目侧接入。新增材质域、资源种类、插值规则或跨阶段数据需要先补对应协议。当前不实现独立语言、不自动对任意 GLSL 表达式求导。变换纹理坐标时，作者要为 `SampleGrad` 提供匹配的梯度，位移和覆盖率使用显式 mip。
- [顶点通道](../Plugins/Graphics/Material/Public/Material/VertexFactories/Channels.h) 支持稀疏 UV、颜色和自定义数据。格式由通道描述，稀疏编号不等于实际分配数。未提供的 UV 和数据读零，颜色读白。导入器须核对源资产语义，NMC3 原有格式以外的通道需随烘焙后顶点顺序另行提供。
- 项目可以编写新的直射和间接光函数。GBuffer 按模型表的最大载荷分配。两张额外 RGBA16F 在每像素增加 16 字节，叠加速度时还要多一张。纹理表、插值器、着色器绑定和颜色附件仍受所选路径及设备上限约束。
- 此次验证覆盖现有实时表面路径。命名纹理输入限于二维采样，Sprite 保留无光照子集，Forward 没有独立速度输出。未建立覆盖 UE 所有非编辑器材质域与函数的等价性证据。外部材质也不会自动无损转换成 Maho 程序。

## 可靠性与负载

- Windows x64 完整构建及 CTest 通过，Development 动态链接 138/138，Shipping 静态链接 138/138。两种配置均使用 1440×960 真实窗口、13 个机位和 1009 个分段各完成 72 次呈现。Development 启用 Vulkan 验证层，预览日志未报告验证错误。额外验证了中文路径的 Lua 文件加载。
- 交互相机在样例的 Gameplay 世界生成，输入通过 Input、Script 和相机 ECS 组件进入渲染视图。自动呈现在采集后注入移动、转向、复位、近景和全岛切换。实际物理按键、鼠标捕获手感、最小化恢复和跨显示器 DPI 切换还需人工验证。
- [四路径像素测试](../Tests/Integration/GPUDrivenMotionTests.h) 在直接绘制、硬件可见性、分桶解析和软件光栅上核对颜色、深度与运动，共 458,752 个像素样本。用到额外纹理索引 11 与数值索引 6。另测 [Forward](../Tests/Integration/ForwardAtlasCases.h) 的稀疏 UV 65534、位移、动态覆盖和 CSM。
- [光照模型测试](../Tests/Integration/GPUDrivenShadingTests.h) 实际走五附件布局，验证模型选择、项目属性、清漆、各向异性和局部灯。材质负载测试使用 32 份程序、4096 份材质和 8192 个实例，预热 72 张图后记录 64 张，参数修改与恢复没有引发重新编译。
- [投影测试](../Tests/Integration/GPUDrivenShadowAdapterTests.h) 校验颜色路径与实时投影共享轮廓、缓存局部失效和复用。测试包含提交取消、预算不足、时域复位与后续恢复。
- Android ARM64 API 26 开发版与发布版交叉编译通过 Material、Geometry、Visibility、Material Resolve、Forward、Sprite、CSM 与 VSM 相关目标。桌面裁剪配置在关闭 Vulkan 发现和外部下载后分别通过 `BUILD_TESTING=OFF` 和 `MAHO_TEST_EXTERNAL_PROVIDERS=OFF` 的配置生成。没有移动实机或其他桌面平台的运行数据。

## 浮空岛

Windows x64，RTX 5070，Shipping，Vulkan，1800×1200，单图形队列。GPU Driven 使用 BVH、HZB、实时 VSM、加权 OIT 和时域重建。每次回放核对 13 个机位，在 `leaflet` 叶丛近景预热后连续采集 96 张稳态图。表内每个分位数分别取三轮对应分位数的中位数。GPU 指各 Pass 的图形队列累计时间，包含阴影。CPU 列为 `RenderFrame` 返回时延。二者可能重叠，不能相加估算帧率。

| 输入 | 三轮 GPU P50，ms | GPU P50 / P95，ms | 阴影 P50，ms | CPU P50，ms | 几何驻留 MiB |
| --- | --- | --- | --- | --- | --- |
| 原始输入 | 3.483 / 3.898 / 3.371 | 3.483 / 3.982 | 0.219 | 0.502 | 478.84 |
| 固定材质 | 4.232 / 4.350 / 4.505 | 4.350 / 4.911 | 0.219 | 0.551 | 557.95 |
| 动态材质 | 5.484 / 4.835 / 5.022 | 5.022 / 5.991 | 0.926 | 0.513 | 557.95 |
| 多层动态 | 6.728 / 6.708 / 6.773 | 6.728 / 7.392 | 1.031 | 0.550 | 874.39 |

四组首图的图形队列时间中位数分别为 29.603、33.027、38.049、47.667 ms，包含首次几何驻留，不包括导入与编译。临时资源的零建销统计从 6 张预热和 66 张回收图完成后开始，三个附加材质组在回收阶段各有 8 次资源销毁。

共 12 次回放、2352 张图、1146 份稳态 GPU 计时，576 项检查通过。全部稳态图的几何上传、设备复制、临时资源创建和销毁均为零。每组去重后均为 96 张纹理。多层组复用已有图像，不能据此估算引入独立高分辨率纹理后的成本。

195 张参考对照中，原始组 45 张合计 4 个像素发生变化，最大通道差 14。固定组 48 张合计 45 个像素、动态组 51 张合计 54 个像素变化，这两组最大通道差均为 1。前三组使用此前同输入的参考图，均在回放容差内。多层组在新路径上建立参考，51 张逐像素一致，只证明相同输入的稳定性。原始场景没有风动、附加 UV 和顶点色。额外材质层在[测试装载阶段](../Samples/GraphicsValidation/Private/Scene.cpp)派生，没有改动源资产。

与上一阶段记录相比，前三组的 GPU P50 分别从 3.106、3.467、4.176 ms 升至 3.483、4.350、5.022 ms。动态组增加 0.846 ms，其中阴影区间从 0.908 升至 0.926 ms。相同动态输入的几何驻留从 603.06 降至 557.95 MiB。原始组也有时间漂移，跨轮数据不能单独证明性能变化的原因。后续应在相同频率与负载下交错回放新旧程序，分开计时顶点目录读取、可见性解析、着色与附件带宽。

## 复现

按样例文档选择程序和本机导出目录。每次使用不同的输出目录，`--reference` 指向同一组输入的已审查回放目录。没有参考图时可以省略该选项，检查数量相应减少。

```powershell
$opts = @('--scene', $scene, '--width', '1800', '--height', '1200', '--frames', '96',
          '--temporal', '--isle-sky', '--single-queue', '--require-timings')
& $exe @opts --output Build/replay-original
& $exe @opts --isle-materials --output Build/replay-fixed
& $exe @opts --isle-materials --animate-materials --output Build/replay-motion
& $exe @opts --layered-materials --animate-materials --output Build/replay-layers
```
