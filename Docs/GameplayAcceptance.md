# Gameplay 冻结与验收

## 2026-12-27 冻结范围

冻结 `Plugins/Gameplay/` 的公共协议、默认实现、后端选择、依赖和构建接入。允许验收、测试、缺陷修复和文档维护。扩展能力或改变契约前须由开发者明确解冻相应范围。项目可以在目录之外使用现有公共接口实现新组件、Feature 和可替换后端。

| 范围 | 保持的边界 |
|---|---|
| [ECS](../Plugins/Gameplay/ECS/) | 独立存储和 Registry 工厂。实体、组件和快照的值类型可独立引用 |
| [GameplayFramework](../Plugins/Gameplay/GameplayFramework/) | 按世界组织 Registry、时钟、更新顺序、任务同步和退出，不依赖具体 Feature |
| [九个领域](../Plugins/Gameplay/Features/) | Scene、Render、Physics、Navigation、Animation、AI、Audio、Script、UI。组件随所属 Feature 分发，后端仍可独立使用及替换 |
| [RenderFeature](../Plugins/Gameplay/Features/RenderFeature/README.md) | 消费世界变换，向可替换的 RenderScene 提交代理，发布只读快照。图形侧逐图解析资源，选择 LOD、Section、材质和绘制方式 |
| [UIFeature](UI.md) | 负责界面声明、交互、输入及逻辑后端，向 UIRenderFeature 交付可复用的只读绘制包 |

## 网格数据迁移

网格组件保留整个网格引用。资产的材质槽记录默认材质，Section 按槽索引关联，实例在其上覆盖。实例化静态网格和植被共用实例数据协议。测试覆盖 12 类代理的组合、挂载与移除、分区再激活、实体复用、无效批次回滚和跨图快照访问。

**旧网格需重新编译。** 本轮配套的 [AssetFormat](../Plugins/Asset/Public/Asset/AssetFormat.h) 将网格元数据升级为 Schema 2。用 [AssetCompiler](../Tools/AssetCompiler/) 从源文件重建旧版网格，避免复用旧编译缓存。独立的 Asset、资产工具和项目样例不在本目录冻结范围内。

## Windows x64 验收

Development 动态链接和 Shipping 静态链接均通过全量 CTest 121/121。启用外部提供方与样例，覆盖组件独立引用、默认与替代后端、世界隔离、ECS 单独使用、2D 裁剪、世界端到端、图形交接、资产管线和压力测试。同期 [Graphics 验收](GraphicsAcceptance.md)含九种通用 VertexFactory 的 GPU 回读。

[RenderFeatureStress](../Tests/Integration/RenderFeatureStress.cpp) 每组 32,768 个代理，快照共 256 页。空闲时复用同一快照，单点变更只更新一页。材质用例为每个实例配置 64 个覆盖项，逐次更改一个实例，随后批量替换全体实例的覆盖表，再替换一半实体，核对新旧快照及未继承覆盖的重建实例。

| Shipping 工况 | 2D | 3D |
|---|---:|---:|
| 空闲同步 | 19.70 µs | 18.20 µs |
| 单个变换写入后同步 | 64.90 µs | 106.45 µs |
| 全体变换写入后同步 | 14.28 ms | 15.21 ms |
| 替换半数实体后同步 | 37.44 ms | 33.12 ms |
| 单实例修改一个材质槽，含写入 | — | 169.30 µs |
| 全体批量替换覆盖表，含写入 | — | 31.25 ms |

以上为本机一次全量运行中各工况的中位数。同步耗时包含 `Game.Tick` 和快照发布。材质总耗时另包含写入操作。计时均不含 GPU 绘制，不作为跨设备性能保证。其他操作系统、真实开放世界规模的流送及长时间无人值守运行未在本轮验收。

### 重复测试

Shipping 对下方筛选的 13 项用例串行执行三轮，39 次均通过。三轮中 3D 单实例修改一个材质槽的含写入中位数为 112.35 至 153.30 µs，全体替换覆盖表为 27.85 至 30.82 ms。全体替换的耗时超过 60 Hz 的单帧时间预算，项目应按实际负载评估批量更新规模。

## 复测

在仓库根目录执行。保留样例和外部提供方，串行运行两个配置。

```powershell
foreach ($cfg in 'windows-development','windows-shipping') {
    cmake --preset $cfg -DMAHO_BUILD_SAMPLES=ON -DMAHO_TEST_EXTERNAL_PROVIDERS=ON
    cmake --build --preset $cfg --parallel 6
    ctest --preset $cfg --output-on-failure --no-tests=error
}
ctest --preset windows-shipping --no-tests=error --repeat until-fail:3 -V -R '^(Integration[.](Material|RDGGraphStress|RDGQueueStress|AssetPipeline|PCCanvas[.]Stress|PCForward[.]Stress)|Graphics[.]RenderScene(E2E)?|Gameplay[.](RenderFeature(Stress|Replacement)?|RenderScene(Replacement)?))$'
```

## 冻结清单

`Plugins/Gameplay/` 下 206 个版本库文件，含 ECS 10、GameplayFramework 6、Features 188、顶层构建文件与 README 各 1。已纳入版本库的第三方源码和许可随目录计入。SHA-256 为 `a4c53ad8d91a93181c15404d34dbd2d2d2bbef28eb19cc1f6322c95542f83fdc`。

本轮两个目录分别计算。使用各自目录下的 Git 文件，去掉开头的 UTF-8 BOM，将 CRLF 规范为 LF，其余字节不变。按使用 `/` 的仓库相对路径逐字符升序排列，每行依次写文件 SHA-256 小写十六进制、两个空格、相对路径和 LF，对这份 UTF-8 清单再计算 SHA-256。
