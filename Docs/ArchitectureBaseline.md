# Maho 引擎架构冻结基线

2027-01-02，按[跨品类能力验收](GameReadiness.md)恢复本轮局部冻结。范围包括 Runtime 邮箱计数、VFS 路径与 Asset 生命周期、Gameplay 涉及的世界与后端、ComputeGraph 绘制接入、Graphics 透明排序与地表权重、Vulkan 入口、资产编译和构建打包接线。共享契约以本轮已验证范围为限。替代后端需核对接口并重编，网格、骨架与动画须整组重烘。机型性能、项目算法和发行条件留在项目验收。

2027-01-01，分层计算 P8–P12 完成。按[交付与反例验收](ComputationDeliveryAcceptance.md)恢复冻结 ComputeGraph、几何与时序 Feature、材质、AssetCompiler 和 ComputeBake 涉及的通用契约。公共头与动态模块需要配套重编。任务、设备、资产注册与游戏状态的所有权保持不变。领域存档、算法、容量、负载与硬件数据仅作为接入实例。

2027-01-01，按[分层计算冻结稿 v1](ComputationFreeze.md)完成 P0–P7。[逐项验收](ComputationAcceptance.md)覆盖主机与设备同源表达式、捕获与执行图绑定、行求值、粒子发射与重放、组合位置修正、历史覆盖、材质输出与可选 MaterialX 离线入口。涉及的 ComputeGraph、Graphics、AssetCompiler 和构建接线恢复冻结。外部调用方与动态模块需配套重编。领域算法、样例的编码和性能数据留在项目侧。未变更 TaskSystem、RDG、RHI 和资产容器的所有权或调度职责。

2027-01-01，场景计算 P0–P5 复核后冻结共享契约。运行时覆盖可选逻辑图、精确步进、候选确认、CPU 批次、设备票据与显式读回、异步样本交接。离线覆盖主机图输出求值、领域 Codec、原始数据包验证及普通失败回滚。绘制覆盖刚体实例字、首项连续区间、同图设备列接入及独立阴影的输入拒绝。任务执行、RDG 调度、Asset 格式、Gameplay 世界写权和 RHI 队列归属不变。具体求解器、示例检查点布局和平台性能保留为验证实例。逐项判据、未覆盖的情况与重建命令见[场景计算验收](SceneComputationAcceptance.md)。涉及公共头和虚函数的调用方须一起重编。

2027-01-01，本地几何输入与表面求值专项。GeometryRenderFeature、MaterialResolveRenderFeature、Material 和 RDG 声明查询的局部授权在本次验收后结束。外部消费者和动态模块需要配套重编。详见[接入方式与验收](GPUDrivenGeometryOperations.md)。

2026-12-30，T28 的 GeometryRenderFeature、MaterialResolveRenderFeature、VirtualShadowMap 与验收测试恢复冻结。新增混合场景姿态增量发布、可选的设备端绘制表和分块复用。外部消费者需重编，输入约束与 Windows 验收范围见[共享几何与阴影更新](GraphicsAcceptance.md#t28-共享几何与阴影更新)。Engine、Gameplay、RHI、RDG、其他领域与共享构建保持原基线。

2026-12-29，`gameengine`。在八项集成基线 `b6cff81` 上完成 [MaterialX 材质资产](MaterialX.md)专项。Asset、Graphics 和 AssetCompiler 的本轮局部授权已结束。Engine、Gameplay 和共享构建契约保持原基线。新增游戏功能遵循 [Agent 开发范式](../AGENTS.md#架构冻结后的-agent-开发范式)。

2026-12-29，静态网格 `COLOR_0` 追加验收完成。Asset 两个头文件的专项授权已收回，详见下文。未改动 Engine、Graphics 或共享构建契约。

2026-12-30，Graphics 的几何、延迟光照和桌面后处理完成[实景回放专项](GraphicsAcceptance.md#实景回放与光照)。本轮改动限于这三个 Feature、Material 的表面光照与覆盖表达式及集成测试，包含虚拟阴影准备与发布的分离、薄层反射透射和定向光扩散，验收后恢复冻结。Engine、共享构建和其他领域维持原基线。

## 必须保持的边界

| 领域 | 共同保证 | 项目决定 |
|---|---|---|
| [Core、HAL、Runtime](EngineAcceptance.md) | 零插件启动、原生适配、服务借用、安全停止与失败回滚、统一异步执行 | 宿主、运行方式、插件清单、内存后端与任务输入 |
| [App](WindowInput.md)、[Common](CommonAcceptance.md) | 窗口与输入分工，通用服务可按需组合，使用者只依赖公共契约 | 窗口用途、输入映射、反射登记及存档内容 |
| [Asset](../Plugins/Asset/Public/Asset/IAsset.h)、[Inspect](../Plugins/Inspect/Public/Inspect/IInspect.h) | 逻辑资产身份、格式与加载协议，观测能力可独立裁剪 | 内容、离线生产流程、驻留策略、观测主题 |
| [Gameplay](GameplayAcceptance.md) | 按世界隔离 ECS 与 Feature，明确写权、时间、连续性和交付，向绘制端发布只读事实 | 组件、Lua 或 C++ 行为、后端、模拟与复制规则 |
| [ComputeGraph](../Plugins/ComputeGraph/README.md) | 依赖声明、版本与时间窗、按需裁剪、候选隔离、主机与设备提交分离 | 算法、数据列、阶段、采样精度、事件、驻留、快照身份与编解码 |
| [场景资产](SceneAssetFormat.md)与[场景装配](SceneAssembly.md) | 统一场景和预制体定义、稳定的实例路径、显式角色绑定、原子发布、兼容状态保留和分区拒绝处理 | 美术导出、角色语义、组件适配、替身、状态迁移与存档 |
| [Network](NetworkAcceptance.md) | 通信可独立运行。传输、远端应用与玩法生效分别确认 | 拓扑、接收者、授权、预测和按端构建 |
| [Graphics](GraphicsAcceptance.md) | RenderFramework 校验装配，Feature 按实际输入决策，RDG 编排图与同步，RHI 适配图形 API | 管线组合、材质、后端、视图、预算与输出 |
| [构建与模块](Modules.md) | 构建时选择实现，统一装卸契约，公共接口与具体实现分离 | 项目目标、依赖清单、发布内容与部署配置 |

冻结覆盖共享接口、数据语义、依赖方向、所有权、执行顺序约束和失败处理。各领域仍能独立选择，工具无需游戏循环，离线项目无需网络，无头模拟无需图形设备。样例、测试、工具内部流程和独立项目可以继续演进，须遵守所消费的共享协议，包括资产产物、诊断接入和构建接线。

## 清单与复核

### 跨品类能力验收

以 `0656c88` 为起点，按[冻结清单算法](GameplayAcceptance.md#冻结清单)纳入已跟踪文件与本轮未忽略的新文件。合计覆盖 Engine、Plugins 和共享构建，子目录不重复相加。两项工具单列。文档、样例和测试目录不纳入合计。历史表按原版本保留。

| 范围 | 文件数 | SHA-256 |
|---|---:|---|
| Engine | 141 | `57952336fc89524d4cd61a9b45a2497d0c3ff56b8e391f8797bfbb0619fba185` |
| Plugins | 724 | `2ccb85028be706283bacc89726466b39d99d9e8fbb9f78625ca2ff7dc38c5a23` |
| Plugins/Common/VFS | 5 | `3104b75d84ecab4c1b9d9e69d27972386d7a9cb47808c51f7cf3f46bd177b17f` |
| Plugins/Asset | 28 | `1fd1d1c32044b55785b11112f0bad11fff7e22f62a9a9fc4e42f176c84cbcfb0` |
| Plugins/Gameplay | 288 | `d89553b8c561227fa9b215a4a1d1730bd14ef0eb1f5a1853af4d9ea2196ad632` |
| Plugins/ComputeGraph | 57 | `039cd5ba7e37e4e94ebbd61331ef16954787e16518e30520cd23670e3173a89f` |
| Plugins/Graphics | 284 | `3b818a8f65543f99f45d5f2e090753b62c8eab688c14e247834c4777e7e51a5e` |
| Tools/AssetCompiler | 22 | `9e353e041bf86efa32336c9505034dcaf127ed191f783f623c8db8522f3360af` |
| Tools/ComputeBake | 8 | `8e2c22fae8bbece27116a92acb9c7c4e8d50f146295f91a191266ab9a1dd2f3f` |
| cmake、CMakeLists.txt、CMakePresets.json | 24 | `c8a1c76e2836e45bc68b9b0ebea58e4e3eafc7a270cd7732c29c9434539b71d3` |
| 合计 | 889 | `6203e4e7ee601cccca831da6baf5476276244ad258ecb0cca32e4f0735331735` |

### 分层计算交付 P8–P12

依照[冻结清单算法](GameplayAcceptance.md#冻结清单)统计本次交付的文件。合计包括 Engine、Plugins 和共享构建，子目录不重复相加。工具单列，测试、样例和外部二进制不计入合计。

| 范围 | 文件数 | SHA-256 |
|---|---:|---|
| Engine | 141 | `3bb948bbf5c88340513f0ef12101a4b5b46f0ce6d50a66851bc5dd090e7cb8dd` |
| Plugins | 722 | `23c4829ec4ed634d1bd213f265fd4fb3fa0dea743a24815d1b81edd538de89c8` |
| Plugins/ComputeGraph | 56 | `c8563ff1314cb7bc629bb520a16140353f4131b19126b82a7c29529f3afda296` |
| Plugins/Graphics | 284 | `0a8a572cca0494e3766a5ef2ee507b4448ebe9203513e6da012afaf17eda75a0` |
| Plugins/Graphics/Features/GeometryRenderFeature | 45 | `c251318fecc300b0432c89d4a425705987732158bf0663381b72d13f937955da` |
| Plugins/Graphics/Material | 47 | `22d4c7091ae5af2be483f6c53ea0ecca54b1a61178db66c89ea03d87ba58c138` |
| Tools/AssetCompiler | 22 | `cdc5331e4789a342d88b57eb013ba425e43be1e0e4c441cef79275e0e8323f55` |
| Tools/ComputeBake | 8 | `7a450d69b2a1fa85b9124fab6f923b0134e54fd30de8e184928deae2ad7d0b09` |
| Plugins/Graphics/Features/TemporalRenderFeature | 7 | `03a53737e371e4f18e33e7c5800fd19dbb2913d8afa44527ebe5d44fef16a7a8` |
| cmake、CMakeLists.txt、CMakePresets.json | 23 | `6b57ebd574866aab0643d21273e54a0acbba3599a2099b8925fc38a1a3851272` |
| 合计 | 886 | `b26455cd7114c23e1442e048f31fd266c9f299d276af10446f293d2ae5731d06` |

### 本地场景计算专项

基于 `3fe0633` 的本地工作树，包含前一轮几何专项和本轮新增源文件。按[相同算法](GameplayAcceptance.md#冻结清单)统计已跟踪和未忽略的新文件，按目录分组。共享构建仅在根 CMake 清单增加目标选择。合计覆盖 Engine、Plugins 和共享构建，工具单列，样例与测试留在契约之外。历史表保留当时的版本。

| 范围 | 文件数 | SHA-256 |
|---|---:|---|
| `Engine/` | 141 | `3bb948bbf5c88340513f0ef12101a4b5b46f0ce6d50a66851bc5dd090e7cb8dd` |
| `Plugins/` | 701 | `d0f75fdc2a58d68e4bb9d05a31cc4f1324e9a8a8cca3b554a192f7f028a864d5` |
| `Plugins/ComputeGraph/` | 37 | `47de66b64c8b15a1ebccd37e091a2a8ca304bf55465fb309863025275be42e27` |
| `Plugins/Graphics/` | 282 | `44c1533605ade97a1d4aafc560e237794efd8c96108913ce4dde030cc5cc9573` |
| `Plugins/Graphics/Features/GeometryRenderFeature/` | 45 | `ce72706bffafe6087e06d6a34aa75f66a3351b0782da2c0b69d0a3898c5c30f5` |
| `Plugins/Graphics/Features/MaterialResolveRenderFeature/` | 8 | `2b28410841921469d3501bbfb704a3d3f35b9e968baa275a51097250d919d868` |
| `Plugins/Graphics/Features/ForwardRenderFeature/` | 10 | `9c8a94fe15cd5977ebe8eaaef29386d461eae150aa1844e79a6daafaa9063887` |
| `Plugins/Graphics/Material/` | 45 | `1589e11f7584a9535269f8c14ef4d72a8f55bb7e36c79a1f13b380e681ab6d93` |
| `Plugins/Graphics/RDG/` | 10 | `937a0a81af1e53cb803b29f2444e5b0726701753d26a7c287d43b23ac6b26f34` |
| `cmake/`、根 `CMakeLists.txt`、`CMakePresets.json` | 23 | `a45c73354acf4a692b4bce0114a7adb9c2430637759d896cce4a54640d0f4100` |
| 合计 | 865 | `923010052e7d7f85b7a1baf2b4b918edce61ff1b7c4678009bcfb71b9c1424c9` |
| `Tools/ComputeBake/` | 8 | `5ca22ef27958ee2a7bd399d8babc4ec38d0c84413c139706d22f2da34236bfd4` |

### 本地几何专项补充

基于 `3fe0633` 的本地工作树，按同一规范统计受影响的目录并计入本次新增的两个公共头。下方历史集成清单仍对应其各自版本。

| 范围 | 文件数 | SHA-256 |
|---|---:|---|
| `Plugins/Graphics/` | 280 | `d9be8dbd6f1ee1ba7e804020a6c8fb59613119ebbb5048f3b27145157d7b89b4` |
| `Plugins/Graphics/Features/GeometryRenderFeature/` | 43 | `0cf94126a09b506f56376eb5bb698633a499ce05dc2f2c4e0c55f7e3a016b9f5` |
| `Plugins/Graphics/Features/MaterialResolveRenderFeature/` | 8 | `c6efebc0a37433b77d9dfcc13401a7bbaed9aa9d59630e8cb964819c446137e2` |
| `Plugins/Graphics/Material/` | 45 | `e3925e9d1e77f1b413c9965913cedaeb19d4e69e18486da183f0ecc9d1af757b` |
| `Plugins/Graphics/RDG/` | 10 | `937a0a81af1e53cb803b29f2444e5b0726701753d26a7c287d43b23ac6b26f34` |

### 历史集成清单

[历史单项清单](Freeze/)记录各自的独立验收。八项集成版使用 `b6cff81` 复核，下表包括材质、静态顶点色、实景回放和 T28 共享几何与阴影更新。按[冻结清单算法](GameplayAcceptance.md#冻结清单)读取文件，去除开头的 UTF-8 BOM 并把 CRLF 转为 LF。合计行将所有纳入文件统一排序后计算。随插件分发的文档、第三方源码与许可计入所属目录。表内共享构建采用原有已冻结版本，本次未更改这三处。工作区中独立于本专项的其他工具与根构建改动未计入。

| 范围 | 文件数 | SHA-256 |
|---|---:|---|
| `Engine/` | 141 | `3bb948bbf5c88340513f0ef12101a4b5b46f0ce6d50a66851bc5dd090e7cb8dd` |
| `Plugins/` | 660 | `3c18c83cfc9aea6e3db6481220b62ecc9caa047c2f85117d44e7e7cd2980b0ad` |
| `cmake/`、根 `CMakeLists.txt`、`CMakePresets.json` | 23 | `ffd95b4f0883b0a5c56339229ca20489e4e2f2fb01619e520189fe8799ea674c` |
| 合计 | 824 | `47090b1eb5bd8ceccda05142526c32d578f097586bd58705a558500cef88086e` |

插件清单包含 App 10、Asset 28、Common 32、Gameplay 288、Graphics 278、Inspect 7 和 Network 17 个文件。下列子目录分别校验。资产编译器单列，不计入上表合计。

| 本次重新冻结的范围 | 文件数 | SHA-256 |
|---|---:|---|
| `Plugins/Asset/` | 28 | `19602b0d4bc552f3cf2fa977a2073b347bdac4adcce491e3736098215a699248` |
| `Plugins/Graphics/` | 278 | `67ea907d3654f8134f35db06c257bab51f6370c9126a7f1be270857b447e9ff0` |
| `Plugins/Graphics/Material/` | 45 | `0acc5a08691c3456de20a6b59b992549110d1df7b27f5d743d6652adbe60111d` |
| `Plugins/Graphics/Features/GeometryRenderFeature/` | 41 | `a21d09d4e18b7e1b2bd8d6f479229cf06cce6be2f5a79e11ba7a0ef6056fc02d` |
| `Plugins/Graphics/Features/MaterialResolveRenderFeature/` | 8 | `2fc0d7c51ebb15f20a62b84c6636b67485f986790bbbc2cadb04d96161aaec6e` |
| `Plugins/Graphics/VirtualShadowMap/` | 17 | `3f5272e85a3a235f022c68b58e7142d9ac75eec0a01741ab6c8aab1a873860db` |
| `Plugins/Graphics/Features/LightingRenderFeature/` | 4 | `5986047baeb62504a2eb727a825845d40a0d012564c73b02350b35a35947c08a` |
| `Plugins/Graphics/Features/PostProcessRenderFeature/` | 8 | `696ae81b67303187df23314616be7a6ba710c4fda0ef73e6237626950926de85` |
| `Plugins/Graphics/Features/ForwardRenderFeature/` | 10 | `9d6cbb2be7deb5f84ed4167fdd06a8d94d156c62acc633054c2bdb6c9f161e70` |
| `Tools/AssetCompiler/` | 22 | `c1cabdd8e3b1ec07a0595967f11271651378dccf3decef8f21f37abfa813be04` |

从仓库根目录对照本次专项与上一版集成时，另用 `git status --short` 核对尚未提交的新文件。

```sh
git diff --stat b6cff81 -- Plugins/Asset Plugins/Graphics Tools/AssetCompiler Tests/Integration
git diff --stat ccaa3ec3f9226dc9d3078a0dae718c8494160e82 HEAD -- Engine cmake CMakeLists.txt CMakePresets.json
```

## 冻结验收

### 静态网格顶点色

`color0` 工单仅解冻 AssetTypes.h 和 AssetFormat.h。静态网格可以在各 MeshLod 旁保存同级 MeshColor0，线性 RGBA float4 的数量必须等于本级顶点数。调用方按需读取，使用现有 FMeshSource.Channels。无色资产沿用原有布局。AssetCompiler 按颜色和顶点共同重排并更新缓存版本。未扩充骨骼网格、第二套颜色或自动材质翻译。

Windows x64 Development 和 Shipping 各通过 8 项相关 CTest，覆盖资产管线、流送、替换、场景、世界与材质。另以 Blender 色缝和真实地面检查运行时按级回读，两种配置均保留 5 个色缝顶点及透明度，地面 3 个 LOD 共 7,385 条颜色，LOD0 与源值最大通道偏差 0.00000763。损坏、截断、数量不匹配及多个颜色集拒绝，旧无色包回读通过。全场景发布的相机类型仍另案处理。本次未跑全量 CTest 或其他平台。

### MaterialX 材质资产

在 Windows x64 开启外部提供方、GameTransport 和 MaterialX 后，Development 动态链接通过 199/199 项，用时 133.72 秒。Shipping 静态链接通过 199/199 项，用时 116.84 秒。场景资产、世界依赖、材质编译、异步资产、像素读回及资产管线六项在两种配置下又各连续通过 5 轮。独立验证禁用 MaterialX 的工具和不构建离线工具的运行时。专项以两张真实云片材质、77 个实例核对资产包到像素的运行链路。支持的材质输入、严格拒绝、排序误差与平台限制见[专项记录](MaterialX.md#复核)。

### 八个专项集成

- 动画接入[自动蒙皮](Freeze/AnimationSkin.md)、[逆向运动学](Freeze/IK.md)和[动作匹配](Freeze/MotionMatching.md)。同一网格选择一个姿态来源。
- 玩法接入[传感器重叠](Freeze/PhysicsOverlap.md)和[空间感知](Freeze/AIPerception.md)。[场景编译](Freeze/SceneCompiler.md)贯通场景定义、资产包和运行时加载。
- 绘制接入[多视图 Billboard](Freeze/Billboard.md)和[地形多层材质](Freeze/LandscapeLayers.md)。两者均有 Vulkan 像素读回测试。

同一份集成源码在 Windows x64 干净目录中配置和构建，启用外部提供方和 GameTransport。Development 动态链接通过 196/196 项，用时 154.76 秒。Shipping 静态链接通过 196/196 项，用时 129.94 秒。测试包括新增的 15 项和原有 GPUDriven 场景中的地形、混合代理回归。其他平台本轮未运行。

### 场景资产与装配

Windows x64 Development 动态链接和 Shipping 静态链接各通过 181/181 项，分别用时 140.57 秒和 107.94 秒。两种配置启用外部提供方和 GameTransport。七项专项在两种配置下各连续通过 12 轮，另在独立 Development AddressSanitizer 构建中各通过 3 轮。见[木门验收与性能边界](SceneAssembly.md)。其他平台本轮未运行。

### 首次架构冻结与 Graphics P0、P1

本轮重新配置并构建 Windows x64 的 `windows-development` 和 `windows-shipping`，启用外部提供方与 GameTransport 测试。按[构建说明](../README.md#windows-构建与测试)逐项执行 CTest。Development 动态链接通过 174/174 项，耗时 122.28 秒。Shipping 静态链接通过 174/174 项，耗时 112.62 秒。两套均无失败、禁用或跳过。另以[浮空岛实景回放和窗口呈现](GraphicsAcceptance.md#收尾复验)核对跨图状态及实景输出。

本轮没有在 Linux、macOS、Android 或 iOS 运行。设备支持、资产格式、网络部署、性能和历史验证的范围以相应专项记录为准。架构冻结不扩大平台承诺，也不承诺跨构建二进制兼容。
