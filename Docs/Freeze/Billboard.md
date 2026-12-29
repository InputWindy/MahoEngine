# 多视图广告牌专项冻结

以 `a238f21` 为基线，以下范围已重新冻结，本次局部授权结束。没有新增第三方依赖。验收范围限定为本专项，未运行其他平台。接口、用法及测试条件见[多视图广告牌](../Billboard.md)。

| 路径 | 文件数 | SHA-256 |
|---|---:|---|
| `Plugins/Gameplay/Features/RenderFeature/` | 16 | `ba5c0049fce3358a099da788c399f52d96baf96b45f9ccd227df15f67e845d5d` |
| `Plugins/Graphics/Features/BillboardRenderFeature/` | 3 | `48899c874cbf6f73ca97fe68329112c429e87661cd28343125a0b5a5509eca06` |
| `Plugins/Graphics/Features/GeometryRenderFeature/` | 39 | `9ee6ed342760c0ed8bb471b16b25d6956e3f9f5abf4b758a3ddc4fa827a0eb25` |
| `Plugins/Graphics/CMakeLists.txt` | 1 | `6521cbd7bd48a5aabefed6a69d032502d74778ef6a12b61f5faffde089572e80` |

按[架构基线](../ArchitectureBaseline.md#清单与复核)的规范化算法对各路径单独计算。表中摘要只对应本专项独立应用后的文件。多个专项共用目录时，组合版本须逐项复核变更并重新计算摘要。其余范围沿用原基线。

## 验收与成本

Windows x64 Development 与 Shipping 各通过 7 项。经真实 ECS、场景快照、RDG 和 Vulkan 回读验证多视图朝向、透视与深度、透明顺序、混合代理、异常页表拒绝和恢复、显式跳过 GI 采集。交替图集保持原顺序，单图集连续段合批。

32×32 离屏目标、20 帧。10,000 个可见实例一次绘制，上传 800,000 字节。CPU 到提交接受 P50 / P95 分别为 Development 1.215 / 1.365 ms 和 Shipping 1.152 / 1.368 ms。10,000 行混合场景只变一页时扫描 128 行，上传 80 字节，分别为 0.296 / 0.425 ms 和 0.104 / 0.185 ms。

计时含图声明和框架工作，不含像素读回，不能反映高分辨率的 GPU 填充开销。支持三维无光照透明绘制，使用单采样 RGBA16F 和反向 D32。跨透明管线按阶段排序。项目对间接光采集显式关闭该槽的可见掩码。
