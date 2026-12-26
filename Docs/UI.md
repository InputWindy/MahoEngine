# 声明式 UI、输入与绘制

应用给 [UI](../Plugins/App/UI/Public/UI/IUI.h) 提交声明式视图树。每次逻辑更新由 UI 读取已发布的输入、计算交互、生成事件并冻结绘制数据。[UIRenderFeature](../Plugins/Graphics/UIRenderFeature/Public/UIRenderFeature/IUIRenderFeature.h) 只读最近一次成功更新的绘制包。一次更新可以不绘制，也可以绘制到多张图里。重复绘制不会再次消费输入。

| 逻辑模块 | 默认实现 | 运行期必需模块 | 可选服务 |
|---|---|---|---|
| `UI` | `MahoUI`，私有 Dear ImGui 核心 | 无 | `Input` 提供有序帧，`Window` 对接原生文本会话，`Log` 提供诊断 |
| `UIRenderFeature` | `MahoUIRenderFeature` | `UI`、`RHI`、`RDG`、`ShaderCompiler` | `Log` 提供编译错误诊断 |

上层接口保留 [Maho2 声明式 UI](../LICENSE.Maho2.txt) 的构造方式。默认实现固定 [Dear ImGui v1.92.9b](https://github.com/ocornut/imgui/tree/f1cc2ae15e53a861a874c3034aae6798fde194ab)，核心源码和 [MIT 许可](../Plugins/App/UI/Private/ThirdParty/imgui/LICENSE.imgui.txt) 随仓库提供。只编入默认实现，禁用系统窗口后端、默认文件、系统时间和 shell 入口。每个 UI 服务拥有独立上下文。升级时要复验排队事件清理、活跃控件、输入法选区与动态字体页，私有适配使用了该版本的内部接口。构建时可用 `OVERRIDES UI=MyUIImpl` 替换，公共头不暴露 ImGui 或图形 SDK。

## 接入

只处理 UI 数据的宿主可以只选 `UI`。使用图形默认实现时，以下清单与[离屏集成测试](../Tests/Integration/UIRenderFeatureTests.cpp)一致。应用按自己的其他功能追加模块，所有依赖合并到一次声明。

```cmake
target_link_libraries(MyApp PRIVATE Maho::UI Maho::Input Maho::Window
    Maho::RenderFramework Maho::UIRenderFeature)
maho_link_plugins(MyApp Log Paths Config Window Input UI ShaderCompiler RHI RDG UIRenderFeature)
```

初始化时注册视图。控件 ID 要在父节点下唯一且稳定，涉及按 ID 查找的属性和事件应在视图内唯一。多次修改先更新绑定，再调 `FlushDirtyBindings`。保留式容器沿用排版缓存和锚点，其余控件采用 ImGui 流式排列。几何焦点路由和层栈仍可显式使用。

```cpp
auto UI = Maho::GetUIService();
if (!UI) return false;
Maho::FUIViewDesc View;
View.Id = "Tools";
View.Title = "Tools";
if (!UI->RegisterView(View)) return false;

std::vector<Maho::FUINode> Nodes;
Maho::FUIBuilder Build(Nodes);
Build.InputText("Name", "Name", "");
Build.Button("Save", "Save");
if (!UI->UpdateViewTree(View.Id, Build.TakeNodes())) return false;
```

在 UI 启动线程驱动更新。需要系统输入法时，该线程还要拥有窗口。应用继续负责正常泵事件和发布 Input 帧。事件已经发布时直接调用 `Update`，不要重复调用 `PollEvents`。下例假设 `Events`、`Metrics` 等来自本次宿主采样。

```cpp
auto Input = Maho::GetInputFrames();
if (!Input || !Input->PollEvents(Number, Events, WindowId, Metrics, CursorLocked, Devices))
    return false;
if (!UI->Update(DeltaSeconds)) return false;
const auto Capture = UI->GetInputCapture();
std::vector<Maho::FUIEvent> EventsForTools;
UI->DrainEvents("Tools", EventsForTools);
```

- UI 通过独立游标读 `IInputFrames`，不要求项目操作 `ImGuiIO`。未安装 Input 时仍可运行无输入更新，逻辑尺寸来自 `FUIUpdateOptions`。有有效窗口数据时使用窗口逻辑尺寸和实际像素比例。`DeltaSeconds` 要有限且大于零。
- UI 处理鼠标、滚轮、键盘及修饰键、主触点、笔和首个手柄。其他手指仍在 Input 原始记录中。触摸结束会移走悬停点。失焦、窗口代次变化或历史溢出时取消旧交互，`InputOverflow` 报告历史缺失。
- 项目按 `Mouse`、`Keyboard`、`Text` 决定游戏输入分派，结合 `Buttons` 和 `Keys` 屏蔽已捕获的按下及相应释放。隐藏面板仍保留已捕获的释放。UI 不改写其他读者的帧或自动禁用动作映射。事件队列每个视图最多保留 4,096 项，超出淘汰最早的事件。快速按下和松开可能分两次 UI 更新处理。
- `IWindow::SetTextInput` 负责系统会话。UI 在 UTF-16 文档和 UTF-8 字节位置间转换选区，按会话隔离字符。预编辑不写入业务值，取消时丢弃，已提交文档与关闭通知同批抵达时保留最终文本。原生会话失败会报告 `TextSessionFailed`。没有可用原生会话时只能使用已有的键盘字符和布局输入。
- 默认内置字体覆盖有限。中文等字形需要项目在首次更新前调用一次 `SetFontData`，传入有授权、受信任且覆盖所需字符的字体字节。UI 复制数据。这里只做基本格式检查，不能用于不可信文件。独立的 [UIFontAtlas](../Plugins/App/UI/Public/UI/UIFontAtlas.h) 和字体回退元数据仍可用于排版分析，不会自动安装字体到 ImGui。

## 图形接入与寿命

1. 取得 `GetUIRenderFeatureProvider()` 借用后检查有效性。挂载前设置 `FUIRenderFeatureConfig`，使用 `Renderer.AttachExternalFeature(Provider->GetRenderFeature())`，检查结果。维持借用直到成功拆下或框架完成退出。
2. 上游在黑板发布已写入、可加载的二维颜色附件，默认键为 `SceneColor`。特性按目标尺寸设置绘制区域，通过 `RenderTargets[0]` 绑定目标。RDG 按实际格式和采样数选择管线，支持多采样目标在 UI 后解析。未提供目标时仅在 `bFallbackToSwapchain` 允许且可用时直接清屏绘入交换链。需要保留底图时务必发布目标。
3. `RegisterImageTexture(Handle, Key)` 关联生成号和黑板键，每张使用该图像的图都要发布可线性采样、单采样的二维颜色纹理。缺失绑定、无效纹理或资源准备失败会放弃该图。空包无需 UI Pass。绘制失败不会回滚已经完成的 UI 逻辑。
4. `GetDrawPacket()` 返回只读顶点、32 位索引、剪裁命令和字形页。更新会发布新包，旧包可继续读。所有包、图集及其弱引用必须在 UI 服务借用期内释放。UI 停止后拒绝新更新，存量借用仍可读和取走事件。
5. 几何数据交给 RDG 临时缓冲。字形页按槽和版本复用，每槽首次使用、字号改变或出现新字形时可能执行同步上传。稳定版本不重复上传。`GetLastFrameStats()` 统计建图和实际上传次数，GPU 完成由提交与回读结果确认。

## 回归入口

[UI](../Tests/Integration/UITests.cpp) 检查无输入、绑定、嵌套容器、停止与重新安装。[UIInput](../Tests/Integration/UIInputTests.cpp) 检查输入事件、取消与会话隔离、图集和 2,000 按钮压力。可从二进制目录运行 `MahoPluginUIInputTests.exe <受信任的中文字体路径>` 追加字形扩容检查，测试不会将字体写入仓库。[UIRenderFeature](../Tests/Integration/UIRenderFeatureTests.cpp) 用真实像素回读验证多图、图像、变换、裁剪、超过 65,535 个顶点和多采样目标。平台覆盖与实测见[图形验收](GraphicsReliability.md)。
