# GPU Driven 的几何输入与材质协议

## 验证前提

同一个已驻留的场景，在两个相邻帧中可以具有不同的 GPU 存活数和不同的条带拓扑。原有 FSceneInput 的实例跨度和 FScene 只描述 CPU 发布时的事实。若计算结果只送到颜色绘制，剔除、捕获深度和可见性重建仍读取旧数据。若原地修改驻留表，后续取消操作或切换视图也可能读到错误的内容。

本次局部扩展限于 Graphics 的 GeometryRenderFeature、Material、MaterialResolveRenderFeature、RDG 的缓冲声明查询及其测试。复用 RDG 声明、现有 VF、量化几何布局、GPU 剔除和材质前端。项目负责算法、容量、模拟历史及有效范围。引擎负责分配输出、保持输入只读、检查组合约束和把同一份结果交给后续视图。未启用时应保留原有缓冲和绘制程序。

若插件申请候选输出却只写变换并返回成功，原有 RDG 允许未初始化缓冲成为剔除着色器的输入。仅按长度检查无法区分这两种声明。增加只读查询，检查临时缓冲的首次访问以及插件是否向借入的表声明了写操作。查询不改变图的执行、裁剪或资源分配。

## 可证伪预测

1. 同一发布包的活动实例数可在零、部分和十万之间变化，命令、剔除后计数和像素随之变化。关闭生成器后恢复原图，无需重新发布静态数据。
2. 新的几何来源可以用公开 VF 将自身数据写到图内几何流。直接绘制、可见性重建和深度捕获必须看见同一份几何。各视图不重复执行模拟。
3. 同一材质程序在不同几何来源上对 UV、导数和自定义值的解释保持一致。遮罩改变样本覆盖，光学透明度只参与透明合成。
4. 无法证明对应关系的运动历史必须失效。超预算、无效声明或录制失败必须拒绝当前图，后续静态绘制仍然可用。

## 如何接入

项目先选最小的执行位置。CPU 发布直接沿用 FSceneInput、UpdateTransforms 或 UpdatePoses。无状态的逐顶点位移可继续写在材质的 WorldPositionOffset 并给出 MaxDisplacement。需要多个绘制阶段共用一份模拟结果时，采用下述图内操作。

1. 在场景中声明容量、LOD、材质槽、量化域和保守边界。GPU 可以在容量内改变有效数量。跨越容量和更换编组仍需重新发布。一个实例可以有多个候选，通用算法不能假定候选索引等于对象索引。
2. 实现 [IGeometryOperation](../Plugins/Graphics/Features/GeometryRenderFeature/Public/GPUDriven/GeometryOperation.h)。由主视图 FView.Operations 给出执行顺序。默认声明整张表，读取上一步的只读输入并写满新表。首项还可为对象表与候选表声明连续写入区间。未选的流沿用原句柄。计算可由项目自行融合。空列表无此分配和派发。
3. 需要自定义取数时，使用支持 Compute 的 [TStandardVertexFactory](../Plugins/Graphics/Material/Public/Material/VertexFactories/Standard.h)。加载时调用 [TComputeVertexFactory](../Plugins/Graphics/Features/GeometryRenderFeature/Public/GPUDriven/ComputeVertexFactory.h) 的 Compile，传入项目 VF 和相匹配的参数类型。Record 时给出参数、起点和顶点数。VF 返回网格局部空间下的顶点、法线、切线及 UV0。适配器按已发布的量化域写入现有几何布局，其他属性、未选区间和域表原样保留。摄像机朝向等视图相关数据由调用方明确传入。需要每个视图单独朝向时不能把某一视图的朝向当作公共结果。
4. 由同一份最终几何完成剔除、间接绘制、主视图、图内 DepthOnly 阴影捕获和其他共享视图。自定义 VF 在计算阶段运行一次，后续可见性解析仍使用内置量化读取器。CPU 发布的原始场景和驻留缓冲保持不变。
5. 声明期间借用操作对象。回调不得保存图内句柄或修改已发布数据。需要跨图持久化的模拟依赖自己的提交票据。启用速度时，仅在当前表能够重建上一张已接纳图的表面时设置相同且非零的 GeometryHistoryKey。对象映射、摄像机连续性和逐对象排除位仍然有效。拓扑重建、换代或不连续的形变默认拒绝历史。

## 逐实例数据和局部更新

两个刚体实例可能共享网格及材质行，却具有不同的颜色和覆盖。使用 [FRigidInstanceWord](../Plugins/Graphics/Features/GeometryRenderFeature/Public/GPUDriven/InstanceData.h) 读写对象行的一个 32 位值。按需打包 RGBA 或自定义索引。新占用者须重新赋值。该值不能充当稳定实体身份。Surface 和 Coverage 可用 `GetInstanceWord()`，直接绘制、刚体可见性重建和图内深度视图按同一对象行寻址。顶点表达式、Forward 及独立阴影覆盖没有这条流，遮罩变化也没有上一帧实例字可供重建。

[设备列适配器](../Plugins/ComputeGraph/Rendering/README.md) 允许本图的设备模拟在剔除前写刚体行。它只借用当前图的列，不向独立阴影接口转交设备句柄。独立 CSM、VSM 从单独提交的场景构造投影物。选中的投影物若依赖实例字计算覆盖，两条路径都会拒绝。未选中的材质、仅在表面着色读取实例字或不参与投影的对象不影响其他投影物。[阴影回归](../Tests/Integration/GPUDrivenShadowSceneTests.h) 覆盖混合材质表。需要设备生成的轮廓时应使用继承几何操作的图内深度视图，或显式提供兼容的独立阴影输入。

相同的逻辑实例在两台相机中需要不同几何时，[双视图例子](../Tests/Integration/ComputeGeometry/README.md)复用一套世界数据，分别生成两个可见层的显示行。主视和各自的捕获使用对应层。两个实例共四行，只执行一次几何操作。若需要减少数据副本，项目可在绘制路径支持时改用内联求值。

`WriteRanges()` 默认返回空。首项若选择局部更新，输入仍是完整驻留表。每个选中流从紧凑输出的第 0 行开始写，覆盖全部声明行，候选引用保持全局编号。几何层合并后再向后续操作、剔除及视图提供完整表。对象区间和候选区间独立校验。每个在途槽为选中流保留一份完整镜像，驻留包或区间变化时重新初始化。关闭后待槽位安全复用时退役。见[成本与回收实测](../Tests/Integration/ComputeScale/README.md)。

## 材质边界

直接绘制从硬件插值获得属性和导数。可见性解析从三角形重建同一组输入和解析导数。两者通过 [mahoEvaluatePixel](../Plugins/Graphics/Features/GeometryRenderFeature/Public/GPUDriven/Detail/SurfaceModels.h) 构造像素参数并调用同一份 Surface，着色器缓存键包含这段实现。具名属性、跨阶段裁剪和自定义 Varying 复用 CompileMaterialSurface。内部 InstanceId 沿用材质行语义，不能用作实体身份。

不透明刚体和写入相同布局的生成物可走 VisBuffer。蒙皮、地形和 Masked 继续直接绘制。Coverage 决定深度和阴影中的覆盖，透明合成保留独立的光学透明度。透明绘制复用表面程序，不在单层可见性缓冲中覆盖背景。

不同阶段只声明自己读取的输入。表面程序使用 WorldTangent 时，即使没有法线贴图，量化池也要保留切线和手性。蒙皮的位移深度绘制单独分析 WorldPositionOffset 对 UV0 的依赖。一个表面只按时间进行位移，颜色与遮罩用 UV0 采样时，仍给不透明深度绘制绑定 UV0 会触发 Vulkan 的 Shader-OutputNotConsumed 警告。此时使用 Skin.PositionChannels，保留额外属性的存储读取，省去 UV0 顶点输入。原来的 Masked 深度路径仍提供 UV0。

## 已知边界与成本

- 空间层次结构和 CPU 排序透明依赖已发布的候选边界。只有保持边界的候选写入者能声明 PreservesBounds。动态包围盒使用平面 GPU 剔除和无序透明合成。虚拟几何的分页窗口暂不允许叠加本操作。
- 混合场景中蒙皮、样条和地形的对象变换仍来自固定的 uniform。写对象表的操作须明确保证这些行不变。需要改动这些变换时使用对应的发布入口。独立的 CSM、VSM 场景适配器读取 CPU 场景，不能自动消费本图生成的几何。
- RDG 的 GetBufferWrites 只检查声明。插件仍须保证索引范围、计数、边界、数值格式和所有有效行都正确。归一化打包会限制取值范围，零长度轴不能表达沿该轴的位移。UV0 使用半精度，法线须非零。超出域时先更换载体。
- 整表写入成本由表容量决定。十万对象和十万候选各写一次需要 20,800,000 字节，两步为 41,600,000 字节。GeneratedBytes 表示图声明的逻辑总量，不能直接等同显存峰值。顶点适配器仍覆盖整张顶点表，包括未改动区间。小范围高频更新时需比较区间合并、现有稀疏发布和内联位移的成本。

## 验收入口

在 Windows x64 的 Development 和 Shipping 构建中运行 Graphics.GPUDriven、Graphics.GPUDrivenBackend。新用例均通过原有离屏宿主执行。

| 验证 | 独立对照 |
|---|---|
| [动态实例与失败恢复](../Tests/Integration/GPUDrivenGeneratedInstancesTests.h) | CPU 原物体均在视锥外。核对 0、160、100000、裁至 50000、两步修正、停用恢复、未写输出、误写只读表及预算不足 |
| [自定义 VF 与拓扑](../Tests/Integration/GPUDrivenGeneratedGeometryTests.h) | 原索引全部退化。粒子四边形与两段条带输出不同的顶点、索引和实际绘制数量 |
| [共享材质像素](../Tests/Integration/GPUDrivenProtocolTests.h) | 五种来源乘三种混合状态，分别关闭和请求可见性解析。覆盖 30 帧、491520 组颜色与深度样本，检查三层 mip、切线和符号、导数、位移与阈值。颜色允许一个 8 位量化单位，深度容差为 0.00001 |
| [历史](../Tests/Integration/GPUDrivenMotionTests.h) | 零键、首次启用、同键、换键、未提交图与移除后的运动向量 |
| [输入反射](../Tests/Integration/GPUDrivenMaterialInputTests.h) | 两种通道布局、未使用字段、错误类型和保留字段 |
