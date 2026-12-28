# 项目光照模型与 GBuffer

材质程序计算每个像素的表面属性，光照模型规定这些属性怎样响应入射光。两件事可以独立变化。例如同一批拉丝金属共用一个各向异性模型，各实例按自己的纹理、UV、时间和数值参数计算粗糙度与拉丝方向。项目通过 [SurfaceLighting.h](../Plugins/Graphics/Material/Public/Material/SurfaceLighting.h) 提供模型表，无需改插件源码。

## 一份项目策略

```cpp
struct FArtShading
{
    static constexpr std::array Models{
        Maho::ClearCoatModel,
        Maho::AnisotropicModel,
        Maho::FMaterialShadingModel{
            "Paint", 1,
            R"glsl(
                float ramp = smoothstep(.15,.45,dot(s.n,L));
                return radiance * mix(GetPayload(0).rgb,s.base,ramp);
            )glsl",
            "return incident*s.base + .05*reflected;"
        }
    };
};
```

- 模型按声明顺序获得管线内 ID。用名称和 `Model_Paint` 这样的符号选模型，避免在资源里保存 ID。模型表须在编译时确定并在整个装配期保持有效。
- 第二项为所需的 `vec4` 数量。材质用 `SetPayload(0, value)` 写入，模型用 `GetPayload(0)` 读取。下标为十进制整数字面量，未写入的分量初值为零。一个模型可以完全不需要额外通道。
- 第三项是直接光函数体。输入为 `SurfacePoint s`、指向光源的单位向量 `L` 和线性 RGB 辐射量 `radiance`。返回 `vec3`，计入材质自身的余弦、透射或其他方向响应。管线处理光源衰减和阴影，不要重复相乘。MegaLights 的候选评估、空间复用和最终局部光计算调用同一函数。
- 第四项是间接光函数体。输入为 `s`、含 AO 的漫反射入射光 `incident` 和未乘菲涅耳项的环境反射 `reflected`。Forward 使用烘焙光，未绑定环境探针时反射输入为零。管线在光照之后叠加自发光。
- `SurfacePoint` 公开相对世界位置 `world`、法线 `n`、指向观察者的 `v`、`base`、`rough`、`metal`、`emission`、`ao` 等属性。着色模型的直接光与间接光必须是可在计算和片元阶段共同使用的纯 GLSL。纹理读取、屏幕梯度和实例参数在材质程序中求值，跨阶段用显式载荷传递。

## 混合两个光照响应

每个声明产生对应的 `Direct_名称` 与 `Indirect_名称` 纯函数。项目可在同一张表里继续增加一层模型，直接在光照阶段混合两个不同的响应。下面让涂料和清漆共用一套表面属性，权重来自 1 号通道的 w 分量。各层共享通道，用户须为各层约定兼容的布局。

```cpp
Maho::FMaterialShadingModel{
    "Layered", 2,
    R"glsl(
        float w = clamp(GetPayload(1).w,0.,1.);
        return mix(Direct_Paint(s,L,radiance),Direct_ClearCoat(s,L,radiance),w);
    )glsl",
    R"glsl(
        float w = clamp(GetPayload(1).w,0.,1.);
        return mix(Indirect_Paint(s,incident,reflected),
                   Indirect_ClearCoat(s,incident,reflected),w);
    )glsl"
}
```

被调模型可以写在声明表的后面。函数之间不能递归。直接光只调用其他直接光函数，MegaLights 的候选生成和空间复用不编译间接光函数。混合多个模型会增加每次光照计算的工作量，需根据目标设备实测评估。

## GPU Driven

```cpp
namespace GD = Maho::GPUDriven;
using FGeometry = GD::TGeometryTraits<void, true, false, FArtShading>;
using FGI = GD::TIndirectTraits<true>;
using FLights = GD::TLightCullingTraits<true, true, FArtShading>;
using FLighting = GD::TDeferredLightingTraits<FLights, Maho::Shadow::TShadowPipeline<>, FGI>;

GD::FSurface Surface;
Surface.Material = MaterialId;
Surface.Model = "Paint";
Surface.Program.Body = R"glsl(
    SetPayload(0,vec4(.08,.03,.02,1.));
    if (mp.WorldPos.y > 0.) {
        SetShadingModel(Model_ClearCoat);
        SetPayload(0,vec4(1.,.17,0.,0.));
        SetPayload(1,vec4(surf.Normal,0.));
    }
)glsl";
```

将以上 Geometry、LightCulling、Lighting 的 Traits 分别传给对应 Feature，配合可见性、材质解析、间接光和输出 Feature 装配。示例省略阴影，选用 CSM 或 VSM 时替换光照的 `TShadowPipeline`。几何、MegaLights 和延迟光照须使用同一份着色策略。仅使用分簇时写 `TLightCullingTraits<true, false>`，将 `FArtShading` 直接传给 `TDeferredLightingTraits` 的第 4 个参数。静态组合由 `TShadingMode` 检查，外部独立装配还会校验本张图上的模型签名、纹理类型、尺寸、数量与别名。

`Surface.Model` 可以是内置的 `ESurfaceModel` 或表中的名称。材质程序可以逐像素选择项目模型。编译时，GPU Driven 通过 `IMaterialShadingModel` 注册 `GPUDriven.Surface`，把项目提供的模型源码写进主材质代码块。直绘与可见性解析都使用同一段表面计算和编码。着色程序不按实例参数值创建变体。

`ClearCoatModel` 的 0 号通道 xy 分别控制清漆覆盖和粗糙度，1 号通道 xyz 为独立的清漆世界法线，填零时使用基底法线。`AnisotropicModel` 用 0 号通道 xyz 指定世界切向，w 为带符号的各向异性强度，负值交换展宽方向。

## Forward 与 Forward+

在项目的 `Forward::FDefaultSurfaces` 派生类中声明 `static constexpr auto Models = FArtShading::Models;`，将同样的 `SetShadingModel` 和 `SetPayload` 写入 `Programs`。实例按 `Forward::FObject::Program` 选择程序，编号从 1 开始。未指定模型时保留内置 Forward 光照。模型只消费片元内的临时量，不分配 GBuffer。两条 Forward 管线都可在没有 Material 服务的配置中使用项目模型。

## 存储、代价和约束

| 内容 | 布局与代价 |
|---|---|
| 基础延迟路径 | 3 个 MRT，RGBA16F 基色与金属度、RGBA16F 法线与粗糙度、RG32UInt 发光与模型数据，合计 24 字节每像素 |
| 速度 | 启用时增加 1 个 RGBA16F，8 字节每像素，位于额外属性之前 |
| 额外属性 | 取模型表中最大的载荷数 N，分配 N 个 RGBA16F。每个通道每像素增加 8 字节，不累加不同模型的通道数 |
| 模型标识 | 保留原有 3 位紧凑编码。项目模型用扩展标记和第二字的低 24 位存放索引，保留高 8 位 AO。内置 Toon 继续独占其阴影染色，项目专属颜色通过载荷传递 |
| 附件上限 | 基础 3 张、可选速度和额外属性的总数须满足设备及 RHI 限制。当前 RHI 最多 8 张，项目载荷最多 5 张，启用速度后最多 4 张 |

例如 1920×1080 的两通道策略比同分辨率紧凑路径多用约 31.6 MiB 的逻辑附件容量。每张图仍由 RDG 管理生命周期和物理复用。策略决定整张视图的布局，某个镜头看不到特定模型也不会临时修改布局。只需要内置模型的管线可直接使用默认策略。

深度和阴影只执行影响轮廓的 WPO 和覆盖率。投影轮廓写在 `Program.Silhouette`，光照函数不参与裁剪。没有延迟光照输入的轻量方向光以及 GPU Driven 的前向透明路径保留自身方向光契约，不会获得延迟局部灯列表、SurfaceCache 或环境探针。项目光照函数不能直接访问单独的图资源，新增资源依赖仍需通过管线的显式参数和 RDG 传递。

## 验证入口

- [GPUDrivenShadingTests.h](../Tests/Integration/GPUDrivenShadingTests.h) 覆盖模型签名、错误输入、混合模型、逐像素选型、清漆法线、各向异性方向、局部背光、直绘与可见性解析对照，以及预热后的资源复用。
- [ForwardAtlasCases.h](../Tests/Integration/ForwardAtlasCases.h) 的 `RunForwardShading` 在移动端和桌面 Forward 档位上使用第三张额外纹理和第三个数值参数，核对 WPO、覆盖率、直射和间接光。桌面运行的移动端档位无法替代移动设备实测。
