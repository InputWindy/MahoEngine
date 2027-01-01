# 跨品类能力验收

2027-01-02 · 以 `0656c88` 为起点 · [冻结清单](ArchitectureBaseline.md) · [第一个游戏](FirstGame.md)

作为游戏开发者，我会把下表的**已验证契约**当作可以直接依赖的 S 级能力。开项时先查最后一列。如果核心玩法依赖其中的条件，应先做目标项目的小规模验证，再决定制作量。整个平台或整个品类仍需单独验收。

这里的 S 级要求调用方能从公开接口判断能否接入，换项目无需改引擎，成功和失败都有可观测的结果，已有反例可在开发与发布配置复现，并且知道负载上限或如何测量成本。功能存在、单场景通过和缺设备数据分别记录。

## 先看品类的关键风险

| 开发场景 | 可以直接依赖的契约 | 本轮验证 | 开项时另外验证 |
|---|---|---|---|
| 动作游戏、角色扮演 | [动画预检](Animation.md)、[运动匹配连续性](MotionMatching.md)、IK 姿态写权 | 未注册、同骨数错骨架、切片补齐、分区重建、同帧重试、同时要求两种姿态来源。预检失败保留原播放，冲突在写入网格键前拒绝 | 动作库覆盖、根运动与碰撞的项目规则、镜头下的脚滑。切换期间项目必须保持目标已注册 |
| 射击、横版、固定俯视 | [射线区间](Physics.md)、[AI 驻留时间](AI.md) | 29 米与 104 米入口、零长区间、缩短一个浮点刻度、相切和最近目标。状态从第 1 秒起恰好驻留 1/60 秒可按时切换，预算不足可延后出队 | 世界尺度、子步、碰撞形状、跨平台确定性。输入已损失的位置精度无法恢复。AI 计时每实例增加 16 字节 |
| 策略、塔防、经营 | [动态阻挡同步](Navigation.md)、[分区与装配](SceneAssembly.md) | 两种后端各用 10 万活动请求。强制更新触发 10 万次重查，相同阻挡面重复同步 128 轮共 0 次，阻挡改变及恢复共 20 万次 | 同步完整障碍集合仍有成本。频繁改变通行性要压测全量重查。拥堵、队形和局部避让由项目选择 |
| 联机对战、多人合作 | [复制授权换代](NetworkAcceptance.md) | 控制权 A→B→A、单槽通知、旧包在途、授权记录后到、迟到确认。默认和紧凑存储都只交付新授权的持有者字段，公开变更保留 | 重建会使未交齐的对象暂时不可见。跨地域延迟、断线、峰值带宽和实服并发另测 |
| 持续更新、脚本玩法 | [Lua 模块热更](../Plugins/Gameplay/Features/ScriptFeature/README.md) | 两个 VM、加载器异常、指令及内存上限、32,768 项混合导出、失败后弱引用释放、旧闭包有效、修复后重试 | 恢复只覆盖对应模块缓存与未交付引用。其他模块、旧表和外部世界的副作用由项目管理。恢复本身失败应重建 VM |
| 手游、多人本地输入 | [UI 触点归属](UI.md)、[按世界暂停音频](../Plugins/Gameplay/Features/AudioFeature/README.md) | 双指同时拖摇杆与点按钮、触点 0、失焦和窗口换代。两个世界共用设备，主总线与子总线交错暂停，逐样本对照游标与声道 | 默认 UI 同时捕获一个触点。多指手势由项目实现。真实设备触感、音频路由和延迟另验 |
| 特效密集、俯视战斗 | [设备端透明排序](../Plugins/ComputeGraph/Rendering/README.md)、[材质求值](MaterialX.md) | 两个视图中 1,025 个候选交叉移动，5 帧核对 163,840 个像素，另逐项核对 65,890 个排序结果 | 每个排序视图仅一个刚体批次和一个材质程序。排序点是刚体原点。几何互穿、跨程序次序和目标分辨率过绘另验 |
| 开放地图、建造 | [地形分层与图集](LandscapeLayers.md)、[资产交付](../Plugins/Asset/Public/Asset/IAsset.h) | 两张控制图反向排列，五层混合。核对接缝两侧及单纹素更新，另一地块保持不变。整件与分块加载在预算为 1 时都持续前进 | 高度场走直绘。多级图集需分块降采样与边缘填充。世界大小、远景误差、IO 峰值和驻留上限另验 |

## 保持最小模型

1. **身份与版本。** 逻辑身份相同只说明“指向谁”。能否沿用结果还取决于当前代次、内容和写权。槽回收后，后续回调必须重新核对句柄。授权改变后，旧的私有通知需要退出队列。姿态差分仅在时间与实例连续时成立。
2. **观察结果相等才复用。** 对于固定导航网格和查询条件，令 `B(O)` 为障碍集合 O 最终阻挡的面集。只有 `B(O₁) = B(O₂)` 才可以沿用这部分结果。目标、根位置、区域等输入各自检查。依赖视图的透明顺序则取决于当前矩阵和最终几何，两个相机共享模拟，各自求排列。
3. **准备、检查、发布。** 生产端先生成候选，检查整组约束和交付预算，再替换当前结果。失败处理由掌握资源的一层完成。Lua 管理模块缓存，编译器管理文件组，Gameplay 管理世界写入。每个领域只承诺自己能撤销的部分。沿用原有 TaskSystem、RDG 和 Feature 装配关系。
4. **只为实际选择付费。** 动态透明排序按视图启用，各上传和输出 `4N` 字节的候选编号，临时键缓冲为 0、`8N` 或 `16N` 字节，最坏工作量 `O(N log² N)`。N 取候选容量。65,537 项使用 12 个计算 Pass 和 1,048,592 字节临时键缓冲。静态视图可沿用原序，采用加权 OIT 的视图不挂排序器。详见[排序测试](../Tests/Integration/ComputeGeometry/README.md)。

## 美术生产、烘焙与运行时

- **网格与动画。** [静态节点和骨架导入](SceneAssetFormat.md)覆盖父子变换、重复引用、镜像绕序、法线以及骨骼和动画的单位换算。网格、骨架、动画共用组修订，等长替换也能拒绝旧清单。测试用程序生成的 glTF 和 GLB，避免依赖项目内容。实际 DCC 导出器、骨架约定和美术观感仍需用项目样本验收。
- **发布失败。** [编译回归](../Tests/Integration/AssetPipelineTests.cpp)包含缓存损坏、跨目录一致性、预检失败。Windows 还锁住最后替换的主网格，实际触发中途失败，检查三份旧产物逐字节一致、无多余文件、释放占用后重试成功。断电与并发读取不保证多文件原子性。生产发布应先写独立版本目录。
- **材质。** 同一 RGBA 图的颜色和透明度复用一次采样，静态文件输入解析为纹理 GUID。`standard_surface.opacity` 支持可证明灰度的表达式。透明背景上把标量从 0.5 调到 1，排序 Alpha 和加权 OIT 都从 `64/255` 变为 `128/255`。允许 RGB 独立变化的有色透射仍拒绝导入。详见[源图到像素](../Tests/Integration/MaterialXRenderTests.cpp)。
- **运行时。** [世界资产测试](../Tests/Integration/WorldAssetTests.cpp)混排 32 个整件和 32 个分块请求，逐次检查待派发数量。首位订阅者回收并复用槽位时，后续订阅者不能收到旧成功句柄。VFS 与资产登记使用相同的虚拟路径规则。指定 GUID 的逐出不会顺带清掉无关资产。
- **独立烘焙。** [ComputeBake](../Tools/ComputeBake/README.md)发出的内容经历独立进程加载和设备消费。火花用例同 GUID 替换 128 次，拒绝 8 个过期头，服务统计的留存增量为 0。动态沙地包含离线重烘、缓存命中、损坏初态拒绝、CSM 与 VSM 消费和 1,024 步设备驻留压力回归。当前设备模拟产生的几何流仍不直接供独立主机阴影投影包读取。

## 升级项目

1. 同时重编引擎、动态模块、外部调用方与替代提供者。自定义动画世界实现 `IAnimationWorld::CanPlay`，导航世界实现 `INavWorld::SyncObstacles`。`IAudioService::SetClipsPaused`、`IAssetService::TryEvictUnreferenced` 有默认拒绝行为，调用方检查返回值。多指输入按 `FUIInputCapture::TouchId` 分流。彩色视图按需设置 `FView::TranslucentOrder`。
2. 用新编译器从源模型整组重烘。网格缓存使用 `mesh bundle v5`。如果项目已在外部写入模型内部节点变换，要防止重复变换。换包前排空请求，释放旧驻留，切换目录并重扫。
3. 并行开发的项目各用不同的 `-B`，且开启 `-DMAHO_OUTPUT_IN_BUILD_TREE=ON`。默认值保持 OFF。实测两个同名应用、两份不同资产在各自目录和解包后的 Shipping ZIP 中独立运行。[入门脚本](FirstGame.md)已按这条路线构建执行。

## 复核范围与复跑

| 环境 | 结果与限制 |
|---|---|
| Windows x64，RTX 5070，Vulkan 离屏 | Development 动态模块、Shipping 静态链接各通过 207 项 CTest，均无失败、无跳过。每种配置另跑 `MahoAudioTests.exe --headless`。全清单各 219 项，排除 11 个桌面窗口或呈现相关用例与常规设备音频用例。单 Pass 计时不推算游戏帧率 |
| Android x86_64，API 36，SwiftShader | [四个应用](../Tests/E2E/AndroidGameplay/CMakeLists.txt)在专用无窗模拟器内运行，逐次确认对应进程退出值为 0。覆盖物理与导航、无声混音与 Lua、VFS 与跨世界资源、Mobile 前向离屏像素。另两轮通过[生命周期脚本](../Tests/E2E/AndroidLifecycle/Run.cmake)，覆盖内存告警、前后台、保存以及换进程恢复 |
| Android arm64-v8a，Shipping | 已交叉构建 4 个未签名 APK。两种 ABI 共 8 个包核对清单、解压完整性、ELF 架构、16 KiB 包和段对齐。直接引用的 Vulkan 符号均能在对应 ABI 的 API 26 库中解析。运行时仍要求 Vulkan 1.1。ARM64 未上机 |
| 仍需目标环境验收 | Android 真机驱动、温控、功耗与触摸延迟，Apple 设备及其他桌面平台，窗口呈现与真实音频链路，可选 GameNetworkingSockets 提供者、真实弱网与长时在线服。重型开放世界、电影级角色、海量透明过绘需要目标内容的负载数据 |

桌面复跑使用 Windows x64 开发者终端、Ninja 和各后端已备好的依赖。MaterialX 使用 1.39.4。需要本地缓存时按[材质说明](MaterialX.md)配置归档。以下命令在源码根执行，只运行本次无窗口清单。音频停止测试可能尝试初始化系统设备。Android 的构建与指定设备命令见[设备验收](Android.md)。

```powershell
$exclude = '^(Integration\.(Window.*|RHIRDG|RHIValidation|RHIFailure\.(Present|AttachSyncException|AttachWatchException)|Audio)|Core\.HAL\.(Window|WindowsEvents)|Graphics\.TemporalPipeline\.Window)$'
foreach ($config in 'Development','Shipping') {
    $build = "Build/check-$config"
    cmake -S . -B $build -G Ninja "-DMAHO_CONFIGURATION=$config" `
        -DMAHO_OUTPUT_IN_BUILD_TREE=ON -DBUILD_TESTING=ON -DMAHO_BUILD_SAMPLES=OFF `
        -DMAHO_BUILD_ASSET_COMPILER=ON -DMAHO_ASSET_MATERIALX=ON -DMAHO_TEST_GAME_TRANSPORT=OFF
    if ($LASTEXITCODE) { throw "Configure $config" }
    cmake --build $build
    if ($LASTEXITCODE) { throw "Build $config" }
    ctest --test-dir $build -E $exclude --no-tests=error --output-on-failure --output-junit "$config.xml"
    if ($LASTEXITCODE) { throw "Tests $config" }
    & "./$build/Binaries/Windows/x64/$config/MahoAudioTests.exe" --headless
    if ($LASTEXITCODE) { throw "Audio $config" }
}
```

复核时检查 CTest 的登记数和实际执行数，防止因缺少依赖而少跑。新加测试后先用 `ctest --test-dir <构建目录> -N` 检查是否需要窗口，再更新清单。
