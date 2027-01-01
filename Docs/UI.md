# 声明式 UI、输入与绘制

每个世界的 [FUIFeature](../Plugins/Gameplay/Features/UIFeature/Public/UIFeature/UIFeature.h) 负责逻辑更新。工具可直接使用 [FUIContext](../Plugins/Gameplay/Features/UIFeature/Public/Context/UI/UI.h)。项目为每张图选择一个 [FUIDrawSnapshot](../Plugins/Gameplay/Features/UIFeature/Public/DrawTypes/UIDrawTypes/UIDrawTypes.h)，[`TUIRenderFeature<FUIRenderTraits>`](../Plugins/Graphics/Features/UIRenderFeature/Public/UIRenderFeature/UIRenderFeature.h) 只读这份快照。一次逻辑更新可以不绘制，也可用于多张图。重放不会重复消费输入。

## 独立选择

| 用途 | 编译目标 | 运行期选择 |
|---|---|---|
| 实体视图开关 | `Maho::UIComponent` | 无 |
| 声明式视图、布局和事件数据 | `Maho::UITypes` | 无 |
| 自定义后端 | `Maho::UIBackend` | 提供逻辑模块 `UI` |
| 独立工具 | `Maho::UI` | `UI`，可选 `Input`、`Window` 和 `Log` |
| 按世界更新 | `Maho::UIFeature` | `ECS UI`，输入同上 |
| 只传递或保存快照 | `Maho::UIDrawTypes` | 无 |
| 绘制到显示线性图像 | `Maho::UIRenderFeature` | 使用渲染框架选定的图形模块，无需 UI、输入或世界 |
| 编码并输出到窗口或离屏目标 | `Maho::OutputRenderFeature` | 始终与场景共用同一终端，纯 UI 可单独挂接 |

绘制快照归 `UIFeature/Public/DrawTypes/` 维护，和 `Public/Components/` 一样有独立的头文件目标。只读写快照的工具链接 `Maho::UIDrawTypes`，使用 `#include <UIDrawTypes/UIDrawTypes.h>` 即可。[独立编译检查](../Tests/Integration/UIDrawTypesContract.cpp)验证该目标只公开绘制数据，且无需任何运行时模块。

完整应用把模块及其必需依赖合并到一次构建声明。绘制特性随消费者静态链接，无需加载绘制模块。以下示例包含 UI 逻辑、绘制和终端输出。若还要对场景光照进行曝光与色调映射，再链接 `Maho::PostProcessRenderFeature` 并挂接对应特性。

```cmake
target_link_libraries(MyApp PRIVATE Maho::Runtime Maho::UIFeature
    Maho::UIRenderFeature Maho::OutputRenderFeature)
maho_link_plugins(MyApp Log Paths Config Window Input ECS UI ShaderCompiler RHI RDG)
```

## 声明视图

下文示例使用 `Maho` 命名空间。工具和游戏共用 `FUIViews`。视图 ID 在上下文内唯一。控件 ID 在同一父节点下保持唯一，按 ID 查找的控件应在视图内唯一。对属性调用 `UpdateBoundValue` 后用 `FlushDirtyBindings` 合并写回。容器沿用排版缓存和锚点，其他控件默认按流式排列。

```cpp
bool RegisterTools(FUIViews& Views, std::uint64_t Key = 0)
{
    FUIViewDesc View;
    View.Id = "Tools";
    View.Title = "Tools";
    View.ActivationKey = Key;
    if (!Views.RegisterView(View)) return false;
    std::vector<FUINode> Nodes;
    FUIBuilder Build(Nodes);
    Build.InputText("Name", "Name", "");
    Build.Button("Save", "Save");
    return Views.UpdateViewTree(View.Id, Build.TakeNodes());
}
```

### 工具独立使用

编译时链接 `Maho::UI`，在 `maho_link_plugins` 选用 `UI` 即可。宿主先启动所选模块，再在 UI 启动线程上创建和更新上下文。使用自有服务表时传给 `Initialize(Services)`。

```cpp
FUIContext UI;
if (!UI.Initialize() || !RegisterTools(UI)) return false;
if (!UI.Update(1.f / 60.f, {.Width = 1280, .Height = 720})) return false;
auto Frozen = UI.GetDrawPacket();
std::vector<FUIEvent> Events;
const auto Loss = UI.DrainEvents("Tools", Events);
if (!Loss.Complete()) return false;
if (!UI.Shutdown()) return false;
```

`Initialize`、`Update`、`SetFontData`、`Shutdown` 和析构在同一驱动线程串行执行，宿主保证初始化和关闭期间没有其他调用。上下文持有后端借用直至销毁后端实例。模块停止后拒绝创建、编辑和更新，仍可读取旧快照、取走事件并关闭上下文。在模块管理器等待卸载之前归还借用。

### Gameplay 世界

在源文件顶部引入 `<GameplayFramework/GameplayFramework.h>` 和 `<UIFeature/UIFeature.h>`。下方片段放在宿主启动后执行的函数内，复用上文的 `RegisterTools`。纯工具上下文无需引入 Gameplay 框架。

```cpp
TGameplayWorld<ESpaceDimType::Space3D> Game;
auto* Logic = Game.AddFeature<FUIFeature>();
if (!Logic || !Game.Initialize()) return false;
Logic->SetOptions({.Width = 1280, .Height = 720});
if (!RegisterTools(Logic->Views(), 91)) return false;
const auto Owner = Game.GetRegistry().CreateEntity(FUIViewComponent{91});
if (!Owner.IsValid() || Game.Tick({}) != EGameplayTickResult::Success) return false;
auto Frozen = Logic->Views().GetDrawPacket();
const auto Capture = Logic->Views().GetInputCapture();
```

- `ActivationKey` 为零的视图无需实体。其他视图需要同一世界内至少一个处于活动分区的可见 `FUIViewComponent` 匹配 `ViewKey`。还需满足视图可见性和作用域，空作用域匹配所有作用域。独立工具可给 `Update` 传入升序排列的可见键。
- `FUIFeature` 在 `OnBeginFrame` 同步组件访问，顺序为 -1000。每次正时长逻辑更新驱动一次 UI，固定步数量和绘图次数不影响它。零时长保留上一份结果。更新失败不发布新的绘制包或输入捕获，Gameplay 报告本次推进失败。
- 若启用 Inspect，把 `&Logic->Views()` 赋给 `FInspectWorldBinding::UI` 并登记世界。通过 `/app/ui?world=First&scope=Game` 读取指定世界的元数据。该指针不持有所有权，须在解绑特性或关闭世界前注销世界。

## 输入与字体

宿主先泵窗口事件并发布一次 Input 帧，再更新 UI。使用系统输入法时，驱动线程也要拥有窗口。

- 默认后端通过每个上下文独立的游标读 `IInputFrames`，不要求项目操作 `ImGuiIO`。未安装 Input 时仍可运行无输入更新，逻辑尺寸来自 `FUIUpdateOptions`。有有效窗口数据时使用窗口逻辑尺寸和实际像素比例。`DeltaSeconds` 要有限且大于零。
- UI 处理鼠标、滚轮、键盘及修饰键、触摸、笔和首个手柄。失焦、窗口代次变化或历史溢出时取消旧交互，`InputOverflow` 报告历史缺失。
- 默认后端同时操纵控件的触点只有一个。没有鼠标按键或其他 UI 触点占用时，首个按在上次绘制的 UI 窗口内的触点获得交互。命中使用裁剪后的逻辑坐标，透明面板的空白处也属于该窗口。弹出菜单开启时，外部点按可关闭菜单。没有弹出菜单时，面板外按下可结束文本编辑，仍可持续控制游戏，另一指此时可点击 UI。拖入或拖出窗口都不转移触点。触摸结束会移走悬停点。
- 多指分派用 `GetInputCapture().TouchId` 对照 `FInputFrame::Touches` 与原始事件的 `TouchId`。仅屏蔽归 UI 的触点。该可选值允许编号 0，保留到收到匹配释放的更新，取消时清空。一次 UI 更新读到多次连续点按时只报告当前或最后释放的触点。其余手指仍由项目按需处理。
- 项目按 `Mouse`、`Keyboard`、`Text` 决定游戏输入分派，结合 `Buttons` 和 `Keys` 屏蔽已捕获的按下及相应释放。隐藏面板仍保留已捕获的释放。UI 不改写其他读者的帧或自动禁用动作映射。快速按下和松开可能分两次 UI 更新处理。
- `IWindow::SetTextInput` 负责系统会话。同一窗口一次只有一个原生文本编辑者。UI 在 UTF-16 文档和 UTF-8 字节位置间转换选区，按会话隔离字符。预编辑不写入业务值，取消时丢弃，已提交文档与关闭通知同批抵达时保留最终文本。原生会话失败会报告 `TextSessionFailed`。没有可用原生会话时只能使用已有的键盘字符和布局输入。
- 默认内置字体覆盖有限。中文等字形需要项目在首次更新前调用一次 `SetFontData`，传入有授权、受信任且覆盖所需字符的字体字节。UI 复制数据。这里只做基本格式检查，不能用于不可信文件。独立的 [UIFontAtlas](../Plugins/Gameplay/Features/UIFeature/Public/Types/UI/UIFontAtlas.h) 和字体回退元数据仍可用于排版分析，不会自动安装字体到 ImGui。

## 交互事件交付

每个已注册视图独立保留最多 `FUIViews::MaxEventsPerView`（4,096）条交互事件。直接调用 `PushEvent` 要检查返回值，未注册视图、无效事件和停止期间的写入会遭拒。焦点确认、后端事件和直接写入使用相同的容量限制。

- 容量不足时，优先淘汰最早的浮点数、向量、颜色或视口尺寸采样。若全部位置都已用于点击、提交等离散动作，则拒绝新事件。`PushEvent` 和焦点确认对当次拒绝返回 `false`。已接收的动作保持原顺序，不会被新事件覆盖。
- `DrainEvents` 按到达顺序把保留的事件追加至输出，取走后不再重复交付。返回的 `FUIEventLoss` 包含自上次取走以来的采样损失数 `DroppedSamples` 与拒绝动作数 `RejectedActions`，读取时同时重置。采样丢失时可重新读取控件状态，动作被拒时应报告或请求再次确认，不能假定已执行。该报告独立于上游输入帧的 `InputOverflow`。
- 注销视图或关闭上下文会终止该事件流并清空未取走的内容，重用视图名不会继承旧事件。后端返回失败时丢弃本批事件。更新成功后发生的世界失败不会撤销已经发布的事件和绘制快照。

## 交给渲染框架

### 场景叠加与纯 UI

两个入口共用[视图资源协议](../Plugins/Graphics/RenderFramework/Public/RenderFramework/RenderResources.h)。在渲染框架初始化前挂接特性。下面使用纯 UI 画布，假定项目已经选择支持窗口和 Shader 编译的策略。项目在驱动线程持有特性和框架，直到关闭完成。

```cpp
TUIRenderFeature<FUICanvasTraits> Canvas({
    .CanvasClear = FRHIClearColor{0.04f, 0.04f, 0.04f, 1.f}});
TOutputRenderFeature<FPresentOutputTraits> Output;
if (!Renderer.AssemblePipeline(Canvas, Output)) return false;
```

- 场景叠加使用 `TUIRenderFeature<FUIRenderTraits>`。3D 或需要场景效果的 2D 先发布 HDR `Main.SceneColor`，再由[后处理](../Plugins/Graphics/Features/PostProcessRenderFeature/README.md)生成独立的 `Main.DisplayColor`。已按显示亮度绘制的画布可以直接发布 `Main.DisplayColor`。UI 默认顺序为 900，在后处理 800 之后加载该附件并叠加，界面不参加曝光和辉光。有效的纯深度主视图跳过叠加。
- 纯 UI 指定 `CanvasClear`。底色为 [0,1] 内的线性 RGBA，输入使用直通 alpha。UI 在没有其他视图生产者的图内创建一张 RGBA16F 的 `Main.DisplayColor`，在附件加载时清为预乘底色。没有可见绘制时只声明清屏。无需场景或后处理，也无需项目创建额外的底图。
- [共享输出](../Plugins/Graphics/Features/OutputRenderFeature/README.md)默认顺序为 1000，读取单采样且可采样的 `Main.DisplayColor`，发布 `Main.OutputColor`。交换链旋转和最终 RGB 编码只在输出阶段处理。该特性独占本图的呈现声明，项目和其他特性不得另行调用 `ImportSwapchainTexture` 或 `SetPresentSource`。离屏时改用 `TOutputRenderFeature<FOutputTraits>`，在提交完成后按目标名和槽读取结果。默认目标名为 `Output.Color`，默认编码为 `Linear`，检查显示字节时显式指定 `SRGB`。

### 发布与重放快照

项目可以在更早的特性中填入黑板，也可以在项目的渲染策略中定义以下钩子。示例约定 `UserFrameData` 指向本图的 `FUIDrawSnapshot`，项目有其他输入时可改用包含该成员的结构。

```cpp
static constexpr bool bHasInlineFrameHooks = true;

static void OnBeforeRecordInline(FRenderFrameContext& Ctx)
{
    if (const auto* Source = static_cast<const FUIDrawSnapshot*>(Ctx.UserFrameData))
        Ctx.Blackboard->Emplace<FUIDrawSnapshot>(*Source);
}
```

项目在驱动线程调用 `Renderer.RenderFrame(Tasks, {.UserFrameData = &Frozen})` 并检查结果。指针指向的对象须在调用过程中有效，黑板复制只读共享引用。每次建图重新选择输入。完整的无 UI 宿主示例见[纯绘制测试](../Tests/Integration/UIRenderOnlyTests.cpp)。

1. 非空叠加包要求 `Main.DisplayColor` 是本图已写入、可加载且与当前视图同尺寸的二维颜色附件，不能与 `Main.SceneColor` 使用同一句柄。缺少目标、无效几何或可见图像缺失时中止本图。没有快照或绘制包为空时跳过叠加。自定义多采样附件可在 UI 之后解析，须在共享输出前发布解析后的显示颜色。见[离屏集成测试](../Tests/Integration/UIRenderFeatureTests.cpp)。
2. 顶点色为直通 alpha。`VertexEncoding` 默认按线性 RGB 解读，选择 `EOutputEncoding::SRGB` 时先解码 RGB 再插值。图集字节为线性 RGBA。混合在线性光下完成，alpha 不参与 sRGB 编解码。黑底上覆盖 50% 白色，sRGB 读回的三个颜色分量应接近 188。
3. `RegisterImageTexture(Handle, Key)` 关联纹理索引、代次和黑板键。各图分别发布可线性采样的单采样二维颜色纹理，采样结果为线性 RGB 和直通 alpha。sRGB 图像使用相应的 sRGB 格式。跨图只传数据，禁止把图内资源句柄塞进快照。
4. 快照包含逻辑坐标顶点、32 位绝对索引、裁剪命令和不可变 RGBA 字形页。版本号仅在同一上下文内有意义。宿主分配包、页及控制块。即便世界已销毁、后端动态库已卸载，宿主仍能重放旧包。持有分配代码的宿主须活到所有强弱引用释放。
5. 几何交给 RDG 临时缓冲。字体页按槽和页对象复用，换序不会重复上传。每槽首次使用或页面内容变化仍可能阻塞上传。`GetLastFrameStats()` 记录建图数量和实际上传数，GPU 完成需由提交与回读确认。

## 后端替换

[默认实现](../Plugins/Gameplay/Features/UIFeature/Private/CMakeLists.txt) 只在选中时构建。[适配代码](../Plugins/Gameplay/Features/UIFeature/Private/ImGui/)和第三方原版源码分别放在 `Private/ImGui/` 与 `Private/ThirdParty/imgui/`。`Public/Backend/` 仅公开可替换的后端协议。声明式接口源自 [Maho2](../LICENSE.Maho2.txt)。默认后端私有使用 [Dear ImGui v1.92.9b](https://github.com/ocornut/imgui/tree/f1cc2ae15e53a861a874c3034aae6798fde194ab)，保留 [MIT 许可](../Plugins/Gameplay/Features/UIFeature/Private/ThirdParty/imgui/LICENSE.imgui.txt)。升级时复验控件 ID、活跃输入、预编辑和字体页，私有适配使用了该版内部接口。

替换实现依赖 [IUIBackend](../Plugins/Gameplay/Features/UIFeature/Public/Backend/UI/IUIBackend.h)。用自身的 `Context.Services` 注册工厂。每个实例独立持有输入游标、编辑状态和图集。同步更新期间不得重入、保留借来的节点或改变树结构。只在成功时写回交互值。后端能确认所有节点未变时才将 `NodesChanged` 设为假，下一次更新只核对布局参数。替换树、刷新绑定或修改字体仍会重新检查布局。通过宿主的 `CreateAtlas` 创建新页，已发布的页永久只读。

```cmake
maho_add_plugin(NAME ProjectUI MODULE UI SOURCES ProjectUI.cpp PRIVATE_DEPS Maho::UIBackend)
target_link_libraries(MyTool PRIVATE Maho::UI)
maho_link_plugins(MyTool UI OVERRIDES UI=ProjectUI)
```

[替代后端](../Tests/Integration/AlternativeUIBackend.cpp) 与默认实现运行相同的[独立上下文](../Tests/Integration/UITests.cpp)和[世界测试](../Tests/Integration/UIFeatureTests.cpp)。[输入测试](../Tests/Integration/UIInputTests.cpp)覆盖事件、会话隔离和 2,000 按钮。`Integration.UIInput` 另以 640×360 逻辑坐标、1280×720 像素模拟同帧与跨帧双指操作，检查面板外拖动与按钮点击并存、触点取消、失焦和窗口换代。可从二进制目录执行 `MahoPluginUIInputTests.exe <受信任的中文字体路径>` 追加字形扩容检查。

## UI 逻辑与绘制拆分时的验收记录

Windows x64 的 Development 与 Shipping 分别通过 114/114 项。另用 `ctest --preset windows-development -R '^(Integration|Gameplay)[.]UI' --repeat until-fail:10 --output-on-failure` 和对应 Shipping 命令，各通过 70 次。独立 MSVC AddressSanitizer 构建中 7 项各通过 3 次。另在关闭 Vulkan、无外部源码缓存的构建中编译并运行 `UIWithoutImGui`，未生成默认 UI 后端目标。

- 逻辑验证覆盖替树后的同值绑定、失败更新、重入和错误线程、停止与重新安装、跨动态库释放强弱引用、两个世界独立运行、分区切换和固定步。两套配置均用本机字体额外绘制 1,200 个中文字符，旧图集保持可读。
- 真实像素回读验证世界销毁后依次重放可见、隐藏、可见快照，跨 16 位索引边界、图像代次、裁剪和 4 倍多采样。纯绘制宿主不装载 ECS、UI、Input、Window，22 张图共 8 次图集上传。双页换序和缩页未引发额外上传。
- 本轮未在其他四个平台执行，也未通过真实系统输入法设备验收。以下为本机 Shipping 测量值，适用于这里的测试负载。

| 负载 | 采样方式 | 结果 |
|---|---|---|
| 2,000 个按钮，输入发布和 UI 更新 | 与 `c7bdaad` 的可执行程序交替运行 12 对，每次预热 10 次后采样 120 次，对各次分位数取中位数 | P50 从 384.70 降到 280.45 微秒，P95 从 485.90 降到 385.35 微秒，输出均为 16,000 个顶点，图集稳定 |
| 8,192 个实体控制同一视图 | 12 轮，每轮分别推进 128 次，取各轮平均值的中位数 | 分区活动时每次 Tick 9.88 微秒，停用后 1.30 微秒 |
| 75,204 个顶点、112,806 个索引、2 次绘制 | 7 轮，每轮预热两个槽后连续重放同一快照 40 次，取各轮分位数的中位数 | `RenderFrame` 返回耗时 P50 为 256.1 微秒，P95 为 354.6 微秒，预热后没有阻塞上传。此数值含槽等待，GPU 执行时间未单独测量 |
