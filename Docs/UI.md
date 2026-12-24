# 声明式 UI 插件

`UI` 是可独立选用的声明式组件树注册表与排版底座，沿用 [Maho2 73e19235](https://github.com/InputWindy/Maho2/tree/73e19235e3582d60f33721dd2b0cdc250f52cec6/Plugins/UI)，保留 [MIT 归属](../LICENSE.Maho2.txt)。不引入第三方库、平台 SDK、窗口或图形 API，可在 Windows、Linux、macOS、Android、iOS 以及无窗口 / 离屏宿主中运行。

| 逻辑模块 | 公共接口 | 默认实现 | 必需模块 | 可选服务 |
|---|---|---|---|---|
| `UI` | [IUI.h](../Plugins/App/UI/Public/UI/IUI.h)、[UIFontAtlas.h](../Plugins/App/UI/Public/UI/UIFontAtlas.h) | `MahoUI` | 无 | `Log`（记录装卸诊断） |

渲染后端控制接口 `IUIFeatureService` 保留在同一公共头中，当前暂未接入具体图形后端实现，`GetUIFeatureService()` 在未安装 UI 渲染后端插件时返回空借用。

## 宿主接入

```cmake
target_link_libraries(MyApp PRIVATE Maho::UI)
maho_link_plugins(MyApp UI)
```

需要替换默认实现时，通过 `maho_link_plugins(MyApp UI OVERRIDES UI=MyUIImpl)` 在构建时切换，消费者源码与依赖声明保持不变。

## 核心能力与迁移适配

- **零额外插件耦合。** 公共头自带轻量的值语义类型 `FUIVal3`、`FUIVal4` 和 8 字节不透明纹理句柄 `FUITextureHandle { Index, Generation }`，无需等待 Math 或 RHI 迁移即可独立使用。
- **声明式组件树与事件队列。** 使用 `FUIBuilder` 构造值语义的 `std::vector<FUINode>`，通过 `RegisterView` / `UpdateViewTree` 发布视图树；渲染后端通过 `SnapshotViewsForScope` 读取可见快照并回写 `PushEvent`，业务线程用 `DrainEvents` 收取（每视图上限 4096 条，超出淘汰最旧项）。
- **两阶段保留布局与子树哈希缓存。** `UIEvaluateLayout` / `FUIInvalidationCache` 完整支持 `Canvas`、`VerticalBox`、`HorizontalBox`、`Grid`、`Overlay`、`ScrollBox` 六类容器、权重分配、内边距、锚点以及多根节点平铺遍历（修复了上游仅压入 `Root[0]` 漏掉其余同级根节点的问题）。树与视口未变化时直接命中缓存并标记脏保留面板。
- **几何焦点路由与可激活层栈。** `FUIFocusRouter` 基于排版后的矩形执行四向最近邻导航，`Confirm` 派发与点击一致的 `Clicked` 事件，`PushActivatableLayer` / `PopActivatableLayer` / `Back` 支持模态层焦点保存与恢复。
- **脏标记属性绑定。** `BindProperty` / `UpdateBoundValue` / `FlushDirtyBindings` 支持按 `(NodeId, PropertyName)` 暂存变更并批量回写至树，相同值不标脏。
- **纯机制 MSDF 字体排版核心。** [UIFontAtlas.h](../Plugins/App/UI/Public/UI/UIFontAtlas.h) 提供 UTF-8 编解码、字素簇识别、UAX#14-lite 断行、Latin/CJK/Symbol 三级回退链与 3 通道距离场光栅化及采样核心。
- **Maho 生命周期与借用协议。** `GetUIService()` / `GetUIFeatureService()` 返回 `TServiceLease<T>`。`RequestStop` 原子关闭新写操作，已有借用仍可安全执行只读快照与 `DrainEvents`，待全部借用归还后 `Shutdown` 清理数据并注销服务。

## 验证记录

- **Windows x64**：`windows-development`（动态链接）与 `windows-shipping`（静态链接）全量 CTest 各 **43/43** 通过；`Integration.UI` 在两套配置下各连续 10 次回归通过。
- **Android ARM64**：使用 Android NDK 27（Clang 18.0.3）完成 `android-development` 与 `android-shipping` 的 `MahoUI` 静态库完整交叉编译（`libMahoUI.a`）。
- **Linux / macOS / iOS**：通过 Clang 18 `-std=c++20 -Wall -Wextra -Wpedantic -Werror` 对六套平台/配置宏组合完成零警告语法与导出宏校验（macOS/iOS 原生 Xcode 链接与真机运行待具备 Mac 环境后补验）。
