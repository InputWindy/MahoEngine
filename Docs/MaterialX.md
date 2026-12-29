# MaterialX 材质资产

美术在 DCC 或外部生成工具中定义表面。给一个实例换色、换图、复用另一份图，或增加一份已支持节点组成的图，都不需要修改引擎。每个逻辑材质使用稳定的 GUID，网格槽位和实例覆盖继续引用 GUID。

## 从源文件到实例

| 变化发生在哪里 | 负责的入口 | 交付物 |
|---|---|---|
| DCC 节点和特殊纹理约定 | 项目的离线导出或适配 | 明确类型、色彩空间、连接与采样方式的自包含 `.mtlx` 和独立纹理 |
| 材质计算、具名输入和有效分支 | [MaterialX 前端](../Tools/AssetCompiler/Public/AssetCompiler/MaterialX.h) | [FSurfaceDocument](../Plugins/Graphics/Material/Public/Material/SurfaceDocument.h)，包含表面源、公共编译结果、参数及纹理声明 |
| 文件位置、GUID 与发布 | [AssetCompiler](../Tools/AssetCompiler/Private/MaterialXAsset.cpp) | 解析相对路径和侧车身份，生成材质与纹理各自的 `.masset`，可打包为 `.mpak` |
| 表面二进制表示 | [SurfaceAssetCodec](../Plugins/Graphics/Material/Public/Material/SurfaceAssetCodec.h) | 同一套编码、解码、版本和绑定校验，独立于 GPU 和 MaterialX SDK |
| 异步加载、解压、预算和直接依赖 | [Asset](../Plugins/Asset/Public/Asset/IAsset.h) 调用 [FSurfaceAssetFactory](../Plugins/Graphics/Material/Public/Material/SurfaceAsset.h) | AssetIO 上解析出不可变的 CPU 表面文档，主线程通过已有的完成泵交付 |
| 实例差异和实际绘制 | [BindSurfaceDocument](../Plugins/Graphics/Features/GeometryRenderFeature/Public/GPUDriven/SurfaceDocument.h) 及对应绘制管线 | 匹配具名属性和已上传的贴图，生成实例行。材质程序编译、排列、缓存和 PSO 仍由 Graphics 负责 |

新增计算节点时扩展前端。新增布料等光照模型时检查着色模型、表面数据、光照和绘制路径。资产二进制表示发生变化时才需要升级 Codec 和版本。旧 `.mmat`、反射归档、材质实例及 PSO 集合保持各自格式，不能把旧 JSON 改扩展名当成 MaterialX。

## 生产端

把下面文档保存为 `Raw/Glass.mtlx`。它在每个实例上读取 `tint`。图中没有声明该属性的默认值，因此绑定时漏填会失败。标量透明度交给半透明管线。

```xml
<materialx version="1.39">
  <geompropvalue name="color" type="color3">
    <input name="geomprop" type="string" value="tint"/>
  </geompropvalue>
  <surface_unlit name="surface" type="surfaceshader">
    <input name="emission_color" type="color3" nodename="color"/>
    <input name="opacity" type="float" value="0.5"/>
  </surface_unlit>
  <surfacematerial name="glass" type="material">
    <input name="surfaceshader" type="surfaceshader" nodename="surface"/>
  </surfacematerial>
</materialx>
```

```powershell
cmake --preset windows-shipping -DMAHO_BUILD_ASSET_COMPILER=ON -DMAHO_ASSET_MATERIALX=ON
cmake --build --preset windows-shipping --target MahoAssetCompiler
.\Binaries\Windows\x64\Shipping\MahoAssetCompiler.exe --input Raw --output Cooked --target neutral --ddc Cache --pak Scene.mpak
```

默认虚拟根为 `/Content`。首次生成的 `.meta` 与源文件一起保存，改名时一起移动。材质与纹理使用不同输出路径，不能共用同一输出文件。单文件编译解析纹理引用，目录编译才一起产出纹理。材质直接依赖表按 GUID 排序、去重。更换纹理 GUID 会重建引用方。只替换同一 GUID 的纹理像素时由纹理资产自身重编。第二级缓存命中仍会校验图与引用，不能当作跳过了前端。校验失败保留上一份已成功发布的材质。

[官方 1.39.4 源包](https://pypi.org/project/MaterialX/1.39.4/) 由[私有构建接线](../Tools/AssetCompiler/Private/MaterialX/Dependencies.cmake)锁定版本和 SHA-256，静态构建 Core、Format，嵌入五份声明库。离线配置用 `MAHO_MATERIALX_ARCHIVE` 指定原始源码包。随工具分发 MaterialX 和 pugixml 许可。只关闭 `MAHO_ASSET_MATERIALX` 时，其他资产照常编译，`.mtlx` 明确报错。仅消费成品时无需构建 AssetCompiler。

## 消费端

项目链接 `Maho::SurfaceAsset`，在构建清单包含 `VFS`、`Asset`。由常驻宿主在加载任何可能引用材质的资产前注册一次工厂。以下示例假定宿主已经挂载并扫描内容目录。宿主持有句柄，在主线程按应用同步点推进完成队列。

```cpp
using namespace Maho;

// 宿主启动时执行一次，检查结果。应在任何资产预取前注册。
bool InstallMaterialDecoder(IAssetService& Assets)
{
    return Assets.RegisterFactory(EAssetType::Material, std::make_shared<FSurfaceAssetFactory>());
}

// 由宿主在已持有 Asset 服务借用的阶段调用。每个请求仅发起一次。
struct FSurfaceRequest
{
    FAssetHandle Handle{};
    std::shared_ptr<const FSurfaceAsset> Surface;

    bool Start(IAssetService& Assets, FAssetGuid Id)
    {
        if (Handle.IsValid()) return false;
        Handle = Assets.LoadAsync(Id);
        return Handle.IsValid();
    }

    // 主线程已统一调用 Assets.PumpCompleted(...) 后检查。
    EAssetLoadState Poll(IAssetService& Assets)
    {
        const auto State = Assets.GetLoadState(Handle);
        if (State != EAssetLoadState::Ready) return State;
        if (!Surface)
            Surface = std::dynamic_pointer_cast<const FSurfaceAsset>(Assets.GetAsset(Handle));
        return Surface ? State : EAssetLoadState::Failed;
    }

    bool Release(IAssetService& Assets)
    {
        Surface.reset();
        if (Handle.IsValid() && !Assets.Release(Handle)) return false;
        Handle = {};
        return true;
    }
};
```

宿主按请求独占上面的状态，避免复制句柄。也可以给 `LoadAsync` 传入回调，检查完成状态后对 `Done.Asset` 做同样的转换。持有对象期间才可访问 `GetDocument()` 引用。每个有效句柄都要以 `Assets.Release(Handle)` 归还并检查结果，取消或失败也要归还。主线程使用 `PumpCompleted`，无帧循环工具可在提交结束后调用 `FlushAsyncLoads`。同步接口也推进同一个完成队列，宿主应在主线程串行调用，避免与同一 GUID 的并发提交交错。完成回调和解码线程不要递归等待。取消回调可能在发起取消的线程同步执行。

- **解码一次，多实例复用。** 工厂按 `EAssetType::Material` 注册，依据类型标签区分表面与通用数据。同一资产在一次驻留期间只解码一次。工厂变更不会改写已驻留对象。注册、回调和对象来自可卸载模块时，必须先停提交、排空在途工作、释放对象与句柄并回收，再卸载代码。注销本身不会等待。
- **直接依赖与绘制条件分别确认。** Asset 只预取已登记的一跳依赖。网格预取的材质在被显式加载时才请求自己的纹理。最后一份调用方引用归还、取消或失败时解除对应持有。再次命中缓存会重新持有，双向引用不靠相互保活持续驻留。材质 `Ready` 只说明 CPU 文档可用。贴图可能缺失、加载失败或只有低分辨率层级。Graphics 必须确认需要的纹理、视图格式、采样器、GPU 上传和程序就绪，再提交绘制。
- **可运行示例。** [资产回归](../Tests/Integration/MaterialXAssetTests.cpp) 包含首次注册、取消、重试、缓存、回调与释放。[像素回归](../Tests/Integration/MaterialXRenderTests.cpp) 从实际包加载表面和贴图，释放文件引用后独立绘制，测试同一图的不同实例、相机、透明混合与热改色。

## 语言边界

- 接受单个自包含的 UTF-8 MaterialX 1.38 或 1.39 文档。工具 API 可用 `FMaterialXOptions::Material` 选择多材质文档中的根，批量发布要求每个输入文件对应一个材质。使用官方声明解析类型、版本、默认值与图作用域。按连接追溯，公共子图按输出和采样位置复用。固定零强度的发光分支可裁掉，实例可覆盖的零默认值保留。
- 覆盖 `surface_unlit`，以及能映射到 DefaultLit 的 `standard_surface`、`open_pbr_surface` 输入子集。支持颜色、基础权重、金属度、粗糙度、发光、法线和可表达的标量不透明度。实际光照行为由 Maho 的着色模型定义。固定介质折射率为 1.5。只有预览 API 能显式允许其他正的常量值近似，生产工具严格拒绝。启用未实现的清漆、透射、次表面、薄膜等层会拒绝。
- 支持图接口、几何属性、顶点色、二维 UV、贴图、世界空间几何输入、通道组合、算术、混合、分支及二维变换等。具体支持范围见[节点实现](../Tools/AssetCompiler/Private/MaterialX/Operations.cpp)与[表面映射](../Tools/AssetCompiler/Private/MaterialX/Surface.cpp)。世界位置使用快照相对原点。图接口属性用图内路径，几何属性使用外部名称。跨来源同名或声明不一致时拒绝。
- 文件引用必须在源根目录内。接受线性或 sRGB 采样，颜色声明必须与纹理侧车一致。支持相同 U/V 模式下的周期、钳位及域外常量，支持最近点和线性过滤。原始 UV 直接传导数，变换 UV 计算相邻采样点差分。拒绝三分量纹理坐标、依赖其他纹理读取的纹理坐标、外部包含、自定义实现库等未覆盖的语义。DCC 特有的颜色管理、图集与预乘过滤顺序必须显式适配。
- 当前表面格式为 `Maho.SurfaceDocument`、SURF v1、平台无关的小端载荷。保存经过转换的源、具名字段、实例默认值、纹理 GUID、采样约定、模型与混合方式。运行时重建公共表面程序并核对布局，不解析 XML。此版本不承载自定义 WPO、覆盖函数和跨阶段变量。光学不透明度与覆盖率分别计算，在 GPU Driven 半透明路径相乘。未装配半透明、Forward 不支持的场景必须明确失败。
- XML 最多 4 MiB、32,768 个元素、64 层结构，图遍历活动栈最多 96 项。表面代码最多 120,000 字节，具名输入最多 1,024 个，载荷最多 8 MiB。运行时同时检查块摘要、版本、字段布局、直接依赖和载荷校验。与其他着色器一样，只部署可信来源的程序。格式检查不提供代码沙箱。

## 复核

```powershell
ctest --preset windows-development --output-on-failure -R "MaterialX|WorldAssets|SceneAssetLoad|AssetPipeline"
ctest --preset windows-shipping --output-on-failure -R "MaterialX|WorldAssets|SceneAssetLoad|AssetPipeline"
```

### Windows x64 实测

Development 动态和 Shipping 静态各通过 199/199 项，六项专项在两种配置下各连续通过 5 轮。各测试单独启进程，依次运行。下表是各轮中位数。数据为本机观测，用于发现数量级回退。

| 测量项 | Development | Shipping |
|---|---:|---:|
| 32 层共享子图首次编译，含声明库初始化 | 12.91 ms | 11.28 ms |
| 同一文档预热后 257 次编译 P50 / P95 | 443.5 / 488.7 μs | 413.7 / 463.7 μs |
| 小材质和单像素纹理从请求到完成，含首次取消重试和排空 | 0.603 ms | 0.603 ms |
| 缓存命中、归还、交付回调，1,024 次的单次均值 | 0.256 μs | 0.240 μs |

- [前端回归](../Tests/Integration/MaterialXCompilerTests.cpp) 每轮交替提交非法与合法输入，512 份并行编译的输入与串行输出一致。5,951 字节文档生成 1,412 字节表面程序。另测 58 类运算共 690 份 XML，683 份有效表面通过 GLSL 编译，5 份非法输入和 2 份三分量 UV 按预期拒绝。22 组及 5 个边界样例的 SPIR-V 均通过校验。编译与校验未覆盖每个算子的像素结果。
- [Asset 依赖回归](../Tests/Integration/WorldAssetTests.cpp) 覆盖网格预取升级、重复 GUID、重登记、缓存重取、失败重试、取消、互相引用和并发借还。另测工厂析构时回查 Asset、旧身份文件、损坏数据和配置隔离。Development 单独关闭 MaterialX 后旧数据可编译，禁用 AssetCompiler 的最小宿主可独立构建运行。
- 浮空岛取两份经核对的材质图和 77 张云片。Shipping 以 VFS 从未压缩的包读入两个表面与两张纹理的全部层级，四组分别约 27.3 至 28.7 ms。该时间包含 IO 和 CPU 解码，不含 GPU 上传。使用原透视机位 1,152 × 768，GPU Driven 排序 Alpha 每组 16 帧，首末帧读回一致，预热后新增编译 0 次，RHI 验证错误 0 次。每组后 15 帧平均耗时 3.82 至 3.96 ms，包含等待、读回和写盘。
- 对照 Cycles 的线性 RGB，在覆盖并集内将通道换算到 0–255。原图与 PNG 直接入库的平均绝对误差为 2.079。只调整图集 UV 表达为 1.831，只还原预乘过滤顺序为 1.636，两项都做为 1.131。两项适配在仓库外的导出端完成。后者全图有 11,238 个像素的最大通道差超过 8，其中 11,059 个在逐像素交点与按中心排序的 CPU 对照间也相差超过 8。剩余偏差与透明排序高度相关。
- 这组测试不覆盖整岛。另两份 OpenPBR 图以 1.47 的折射率被严格模式拒绝，未生成资产。允许预览近似时编译成功，未验证其像素。MaterialX 前端无法恢复 DCC 未导出的节点，导出完整性需独立检查。其他平台本轮未实测。
