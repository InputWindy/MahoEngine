# Maho 引擎架构冻结基线

2026-12-29，`gameengine`。代码基线为 `b4c78aaa449eeab67073a834c007194f373f5119`。本次结束 Graphics P0、P1 专项，统一登记引擎架构，保留各模块原有的实现冻结与验收限制。新增游戏功能遵循 [Agent 开发范式](../AGENTS.md#架构冻结后的-agent-开发范式)。

## 必须保持的边界

| 领域 | 共同保证 | 项目决定 |
|---|---|---|
| [Core、HAL、Runtime](EngineAcceptance.md) | 零插件启动、原生适配、服务借用、安全停止与失败回滚、统一异步执行 | 宿主、运行方式、插件清单、内存后端与任务输入 |
| [App](WindowInput.md)、[Common](CommonAcceptance.md) | 窗口与输入分工，通用服务可按需组合，使用者只依赖公共契约 | 窗口用途、输入映射、反射登记及存档内容 |
| [Asset](../Plugins/Asset/Public/Asset/IAsset.h)、[Inspect](../Plugins/Inspect/Public/Inspect/IInspect.h) | 逻辑资产身份、格式与加载协议，观测能力可独立裁剪 | 内容、离线生产流程、驻留策略、观测主题 |
| [Gameplay](GameplayAcceptance.md) | 按世界隔离 ECS 与 Feature，明确写权、时间、连续性和交付，向绘制端发布只读事实 | 组件、Lua 或 C++ 行为、后端、模拟与复制规则 |
| [Network](NetworkAcceptance.md) | 通信可独立运行。传输、远端应用与玩法生效分别确认 | 拓扑、接收者、授权、预测和按端构建 |
| [Graphics](GraphicsAcceptance.md) | RenderFramework 校验装配，Feature 按实际输入决策，RDG 编排图与同步，RHI 适配图形 API | 管线组合、材质、后端、视图、预算与输出 |
| [构建与模块](Modules.md) | 构建时选择实现，统一装卸契约，公共接口与具体实现分离 | 项目目标、依赖清单、发布内容与部署配置 |

冻结覆盖共享接口、数据语义、依赖方向、所有权、执行顺序约束和失败处理。各领域仍能独立选择，工具无需游戏循环，离线项目无需网络，无头模拟无需图形设备。样例、测试、工具内部流程和独立项目可以继续演进，须遵守所消费的共享协议，包括资产产物、诊断接入和构建接线。

## 清单与复核

按[冻结清单算法](GameplayAcceptance.md#冻结清单)读取基线提交里的文件。每个范围分别排序和计算，合计行将全部文件统一排序后计算。目录内随附的文档、第三方源码及许可一并计入。清单用于发现差异，具体变化按上述契约与模块冻结规则审查。

| 范围 | 文件数 | SHA-256 |
|---|---:|---|
| `Engine/` | 141 | `3bb948bbf5c88340513f0ef12101a4b5b46f0ce6d50a66851bc5dd090e7cb8dd` |
| `Plugins/` | 625 | `adb624e2c81ac95f174557da3d3d6f06e8e3a2b2e24d4dc06192964ea223c501` |
| `cmake/`、根 `CMakeLists.txt`、`CMakePresets.json` | 23 | `ffd95b4f0883b0a5c56339229ca20489e4e2f2fb01619e520189fe8799ea674c` |
| 合计 | 789 | `ee4ccd3be9fb7be5e4cbe53f60e00ca8833d72fee210a1addd483a5635d7baed` |

插件清单包含 App 10、Asset 25、Common 32、Gameplay 265、Graphics 269、Inspect 7 和 Network 17 个文件。从仓库根目录对照任意后续提交时，可将下列命令中的 `HEAD` 换成待查版本。

```sh
git diff --stat b4c78aaa449eeab67073a834c007194f373f5119 HEAD -- Engine Plugins cmake CMakeLists.txt CMakePresets.json
```

## 冻结验收

本轮重新配置并构建 Windows x64 的 `windows-development` 和 `windows-shipping`，启用外部提供方与 GameTransport 测试。按[构建说明](../README.md#windows-构建与测试)逐项执行 CTest。Development 动态链接通过 174/174 项，耗时 122.28 秒。Shipping 静态链接通过 174/174 项，耗时 112.62 秒。两套均无失败、禁用或跳过。另以[浮空岛实景回放和窗口呈现](GraphicsAcceptance.md#收尾复验)核对跨图状态及实景输出。

本轮没有在 Linux、macOS、Android 或 iOS 运行。设备支持、资产格式、网络部署、性能和历史验证的范围以相应专项记录为准。架构冻结不扩大平台承诺，也不承诺跨构建二进制兼容。
