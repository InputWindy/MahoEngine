# HZB 深度历史

每个相机由驱动线程持有一份 `HZB::FHistory` 和两张按 `FHistory::Describe(Grid)` 创建的纹理。历史对象只借用纹理句柄。宿主在 GPU 退休前保活纹理，调整尺寸或退出时先排空，再调用 `Reset()` 并释放资源。设备故障后清空历史，按设备故障协议处理失效资源。

`Prepare` 根据最后一次真正写入且被接纳的结果选择写入目标。保持相机、场景和坐标空间的 `SourceId` 稳定，专用相机可用零。切镜、来源变化、未填充的原始深度网格变化或历史图像已被替换时不读取旧金字塔。即使切镜也保留旧图像，取消后可重试。

```cpp
// GPU Driven，在几何声明前执行
if (!History.Prepare(Images, Context.TargetExtent, SourceId, CameraCut))
    return Context.RequestAbort();
View.Occlusion = &History;
```

几何阶段通过 `Import` 将本次候选绑定到当前图，金字塔后端在所有 mip 声明成功后调用 `MarkRecorded`。替换后端同样须保证写入在剪枝后保留。Forward 使用受跟踪的外部目标时可在视图输入声明阶段导入两张图像。

```cpp
// Forward，也可以只为本图提供一个临时金字塔句柄，省略 History
if (!History.Prepare(Images, Context.TargetExtent, SourceId, CameraCut))
    return Context.RequestAbort();
auto& Target = Context.Blackboard->Emplace<Forward::FHZBTarget>();
Target.History = &History;
FRDGTextureHandle Previous{};
if (!History.Import(Context.Builder, Context.TargetExtent, Target.Current, Previous))
    return Context.RequestAbort();
```

下一次 `Prepare`、`GetCommittedGraphId` 或显式 `Poll` 会非阻塞地确认图的结果。仍在声明或等待提交时，重复使用同一历史返回失败。取消、拒图、异步失败以及没有完成金字塔声明的图都不会发布候选。仅当本图被接纳且全部 mip 已声明，才允许后续图复用该结果。GPU 跨图依赖由 RDG 根据真实图像句柄处理。
