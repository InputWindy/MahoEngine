# 地形多层材质专项冻结

以 `a238f21` 为基线，以下范围已重新冻结，本次局部授权结束。没有新增第三方依赖。验收范围限定为本专项，未运行其他平台。接口、用法及测试条件见[地形多层材质](../LandscapeLayers.md)。

| 路径 | 文件数 | SHA-256 |
|---|---:|---|
| `Plugins/Graphics/Features/GeometryRenderFeature/` | 40 | `97912653123a64bce783e47199016407e377e4540e2c50446c74163daa8d6a41` |
| `Plugins/Graphics/Material/` | 42 | `2397029fb3f3fda7a6db2152b4c7529250163dad73e5bafe627102cdf5ccac02` |

按[架构基线](../ArchitectureBaseline.md#清单与复核)的规范化算法对各路径单独计算。表中摘要只对应本专项独立应用后的文件。多个专项共用目录时，组合版本须逐项复核变更并重新计算摘要。其余范围沿用原基线。

## 验收与成本

Windows x64 Development、Shipping 各通过 Graphics.GPUDriven 和 Graphics.GPUDrivenBackend，后端测试每种配置另连续通过 10 次。验证五层、两张控制图、非单位权重、零权重、错误格式、错误配对和重涂历史。相邻地块换序后逐像素验证直绘与可见性解析。

4,096 个地块、8,192 个候选共享 126 个网格索引。十轮构建 P50 的中位数，普通与涂绘分别为 Development 2.964 / 3.051 ms、Shipping 3.944 / 3.910 ms。与其他任务并行测试，差异不足以说明某种模式更快。

128×128 Vulkan 回读，单地块五层一次绘制。连续 21 次预热后提交的几何复制字节与新建几何驻留缓冲均为零。CPU 到提交接受 P50 / P95 为 Development 1.011 / 1.351 ms、Shipping 0.248 / 0.563 ms。计时不含回读，不代表 GPU 着色耗时。只覆盖桌面 GPUDriven 路径。
