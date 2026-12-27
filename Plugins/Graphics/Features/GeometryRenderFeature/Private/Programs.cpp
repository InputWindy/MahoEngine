// Copyright (c) 2026 Maho Engine contributors.
#include "Programs.h"
#include <GPUDriven/Detail/SurfaceModels.h>
#include <MaterialResolveRenderFeature/VisibilityBuffer.h>

#include <cmath>

#include <algorithm>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace Maho::GPUDriven
{
namespace
{
// These registrations contain no device state, leases or graph references.
// They remain alive through service shutdown even on a failed device drain.
const TQuantizedVertexFactory<> Rigid;
const FSkinVertexFactory Skin;
const TQuantizedSplineFactory<> Spline;
const FLandscapeVertexFactory Landscape;
constexpr std::array<const IMaterialVertexFactory*, 4> Factories{&Rigid, &Skin, &Spline, &Landscape};
template<class VF> const VF DepthInputs;
template<bool Clip> constexpr std::array<const IMaterialVertexFactory*, 4> DepthFactories{
    &DepthInputs<TQuantizedVertexFactory<DepthFetch<Clip>>>, &DepthInputs<TSkinDepthFactory<Clip>>,
    &DepthInputs<TQuantizedSplineFactory<DepthFetch<Clip>>>, &DepthInputs<TLandscapeDepthFactory<Clip>>};

const IMaterialVertexFactory* FactoryAt(std::size_t I)
{
    return I < 4 ? Factories[I] : I < 8 ? DepthFactories<false>[I-4] : DepthFactories<true>[I-8];
}
static_assert(static_cast<unsigned>(EGeometry::Rigid) == 0 && static_cast<unsigned>(EGeometry::Skin) == 1
    && static_cast<unsigned>(EGeometry::Spline) == 2 && static_cast<unsigned>(EGeometry::Landscape) == 3);

constexpr std::string_view VertexMain = R"glsl(
layout(location=0) out vec3 World;
layout(location=1) out vec3 Normal;
layout(location=2) out vec2 UV;
layout(location=3) flat out uint MaterialRow;
layout(location=4) out vec4 WorldTangent;

void main() {
    uint item = uint(gl_InstanceIndex);
    uint object = VisibleRows[item * 4u];
    FVertexFactoryOutput vertex = GetVertexFactoryOutput(uint(gl_VertexIndex), object);
    World = vertex.WorldPosition;
    Normal = vertex.WorldNormal;
    WorldTangent = vertex.WorldTangent;
    UV = vertex.UV0;
    MaterialRow = VisibleRows[item * 4u + 3u];
    gl_Position = Params.ViewProjection * vec4(World, 1.0);
}
)glsl";

constexpr std::string_view FragmentMain = R"glsl(
layout(location=0) in vec3 World;
layout(location=1) in vec3 Normal;
layout(location=2) in vec2 UV;
layout(location=3) flat in uint MaterialRow;
#ifndef MAHO_GPU_TRANSLUCENT
layout(location=1) out vec4 NormalRoughness;
#endif

void main() {
    FMaterialPixelParams mp = FMaterialPixelParams(World, Normal, UV, vec4(1.0), MaterialRow);
    FMaterialSurfaceOut surf = MahoDefaultSurface();
    float ao;
    Surface(mp, surf, ao);
    vec4 tintClip = PARAM_FOR_TintClip(MaterialRow);
    if (surf.Opacity < tintClip.w) discard;
    vec4 e = vec4(surf.Emissive, PARAM_FOR_EmissionModel(MaterialRow).w);
#ifdef MAHO_GPU_TRANSLUCENT
    writeTranslucent(forwardSurface(surf.BaseColor,surf.Normal,e,tintClip.xyz,Params.Sun.xyz,Params.Sun.w,ao),
                     surf.Opacity);
#else
    EncodedSurface = packSurface(e, tintClip.xyz, ao);
    if (Params.Sun.w < 0.0) Color = vec4(surf.BaseColor, surf.Metallic);
    else {
        vec3 rgb = e.w == 3.0 ? MahoEvaluateShading(surf, mp).rgb
            : forwardSurface(surf.BaseColor,surf.Normal,e,tintClip.xyz,Params.Sun.xyz,Params.Sun.w,ao);
        Color = vec4(rgb, 1.0);
    }
    NormalRoughness = vec4(surf.Normal, surf.Roughness);
#endif
}
)glsl";

constexpr std::string_view DepthMain = R"glsl(
void main() {
    uint object = VisibleRows[uint(gl_InstanceIndex) * 4u];
    vec3 position = GetVertexFactoryOutput(uint(gl_VertexIndex), object).WorldPosition;
    gl_Position = Params.ViewProjection * vec4(position, 1.0);
}
)glsl";

constexpr std::string_view ClipVertexMain = R"glsl(
layout(location=0) out vec2 UV;
layout(location=1) flat out uint Row;
void main() {
    uint i = uint(gl_InstanceIndex) * 4u;
    FVertexFactoryOutput vertex = GetVertexFactoryOutput(uint(gl_VertexIndex), VisibleRows[i]);
    gl_Position = Params.ViewProjection * vec4(vertex.WorldPosition, 1.0);
    UV = vertex.UV0;
    Row = VisibleRows[i + 3u];
}
)glsl";
constexpr std::string_view ClipFragmentMain = R"glsl(
layout(location=0) in vec2 UV;
layout(location=1) flat in uint Row;
void main() {
    vec4 transform = PARAM_FOR_UVScaleOffset(Row);
    vec2 uv = UV * transform.xy + transform.zw;
    float alpha = PARAM_FOR_BaseColor(Row).a;
    if (PARAM_FOR_Textured(Row)) alpha *= MahoSampleTexture2D(PARAM_FOR_Albedo(Row), uv).a;
    if (alpha < PARAM_FOR_TintClip(Row).w) discard;
}
)glsl";

enum class EMeshPass { Opaque, Translucent, Depth, DepthMasked };
template<EMeshPass Kind, class TBlend = void>
class TMeshPass final : public IMaterialPassTemplate
{
public:
    static constexpr bool Blended = Kind == EMeshPass::Translucent;
    static constexpr bool MaskDepth = Kind == EMeshPass::DepthMasked;
    static constexpr bool PositionOnly = Kind == EMeshPass::Depth;
    std::string_view GetName() const noexcept override
    {
        if constexpr (PositionOnly) return "GPUDriven.Depth";
        else if constexpr (MaskDepth) return "GPUDriven.DepthMasked";
        else if constexpr (Blended) return TBlend::Name;
        else return "GPUDriven.Opaque";
    }

    bool ShouldCompile(const FMaterialAsset& Asset, const FMaterialStaticAnalysisResult&,
        const IMaterialVertexFactory& VF) const noexcept override
    {
        const auto& Allowed = PositionOnly ? DepthFactories<false> : MaskDepth ? DepthFactories<true> : Factories;
        return Asset.Domain == "GPUDriven" && Asset.ShadingModel == "Unlit"
            && Asset.BlendMode == EMaterialBlendModeType::Opaque && Asset.HasUsageTag(VF.GetUsageTag())
            && std::ranges::any_of(Allowed, [&](const auto* F) { return F->GetName() == VF.GetName(); });
    }

    std::vector<EShaderStageType> GetRequiredStages(const FMaterialAsset&,
        const FMaterialStaticAnalysisResult&) const override try
    {
        if constexpr (PositionOnly) return {EShaderStageType::Vertex};
        else return {EShaderStageType::Vertex, EShaderStageType::Fragment};
    }
    catch (...) { return {}; }

    FMaterialPassBindingLayout GetBindingLayout(const FMaterialAsset&,
        const IMaterialVertexFactory& VF, bool Bindless) const noexcept override
    {
        return FMaterialPassBindingLayout::FromParameters<FOpaqueParameters>(VF, Bindless);
    }

    bool EmitStageGlsl(EShaderStageType Stage, const FMaterialEmitContext& Ctx,
        std::string& Out, std::string& Error) const override try
    {
        if (!Ctx.bBindless || !Ctx.VertexFactory || !Ctx.ShadingModel)
        {
            Error = "GPUDriven requires bindless, a vertex factory and a shading model";
            return false;
        }
        Out = Ctx.VersionHeaderGlsl + Ctx.StaticSwitchDefinesGlsl + Ctx.ParameterAbiGlsl;
        if (Stage == EShaderStageType::Vertex)
        {
            Out += Ctx.VertexFactoryGlsl;
            Out += PositionOnly ? DepthMain : MaskDepth ? ClipVertexMain : VertexMain;
            return true;
        }
        if constexpr (PositionOnly) return false;
        if (Stage != EShaderStageType::Fragment) return false;
        if constexpr (MaskDepth)
        {
            Out += ClipFragmentMain;
            return true;
        }
        Out += Ctx.ShadingModelLibraryGlsl;
        if constexpr (Blended) Out += "\n#define MAHO_GPU_TRANSLUCENT\n";
        Out += SurfaceEncoding;
        Out += "\nlayout(location=0) out vec4 Color;\n";
        if constexpr (Blended) Out += TBlend::Writer;
        Out += "\nlayout(location=4) in vec4 WorldTangent;\n";
        Out += "\nvoid Surface(in FMaterialPixelParams mp, inout FMaterialSurfaceOut surf, out float ao) {\n";
        Out += Ctx.FindWrappedCodeBlock("Surface");
        Out += "}\n";
        std::string Evaluate;
        Ctx.ShadingModel->EmitEvaluateGlsl(Ctx, Evaluate);
        Out += Evaluate;
        Out += FragmentMain;
        return true;
    }
    catch (...) { return false; }

    FMaterialHash128 GetCodeHash() const noexcept override
    {
        static const auto Key = []() noexcept
        {
            FMaterialHasher H;
            H.AppendText(TMeshPass{}.GetName());
            H.AppendText("GPUDriven.Pass.6");
            H.AppendText(DepthMain);
            H.AppendText(ClipVertexMain);
            H.AppendText(ClipFragmentMain);
            H.AppendText(SurfaceEncoding);
            H.AppendText(VertexMain);
            H.AppendText(FragmentMain);
            if constexpr (Blended) H.AppendText(TBlend::Writer);
            return H.Finalize128();
        }();
        return Key;
    }
};

const TMeshPass<EMeshPass::Opaque> Pass;
const TMeshPass<EMeshPass::Depth> DepthPass;
const TMeshPass<EMeshPass::DepthMasked> DepthClip;

FMaterialAsset MakeMaster(bool Resolve)
{
    FMaterialAsset Asset;
    Asset.Name = Pass.GetName();
    Asset.Domain = "GPUDriven";
    Asset.ShadingModel = "Unlit";
    Asset.BlendMode = EMaterialBlendModeType::Opaque;
    Asset.bTwoSided = true;
    for (std::size_t I = 0; I < 3 * Factories.size(); ++I)
        Asset.UsageTags.emplace_back(FactoryAt(I)->GetUsageTag());
    if (Resolve) Asset.UsageTags.emplace_back(VisibilityFactory().GetUsageTag());
    Asset.Params = {
        {.Name="Metallic", .Type=EMaterialParamType::Float, .UiGroup={}},
        {.Name="Roughness", .Type=EMaterialParamType::Float, .UiGroup={}},
        {.Name="BaseColor", .Type=EMaterialParamType::Float4, .DefaultFloat4={1,1,1,1}, .UiGroup={}},
        {.Name="Textured", .Type=EMaterialParamType::Bool, .UiGroup={}},
        {.Name="Albedo", .Type=EMaterialParamType::Texture2D, .UiGroup={}},
        {.Name="HasNormal", .Type=EMaterialParamType::Bool, .UiGroup={}},
        {.Name="NormalMap", .Type=EMaterialParamType::Texture2D, .UiGroup={}},
        {.Name="UVScaleOffset", .Type=EMaterialParamType::Float4, .UiGroup={}},
        {.Name="EmissionModel", .Type=EMaterialParamType::Float4, .UiGroup={}},
        {.Name="TintClip", .Type=EMaterialParamType::Float4, .UiGroup={}},
        {.Name="HasORM", .Type=EMaterialParamType::Bool, .UiGroup={}},
        {.Name="ORM", .Type=EMaterialParamType::Texture2D, .UiGroup={}},
        {.Name="HasEmission", .Type=EMaterialParamType::Bool, .UiGroup={}},
        {.Name="EmissionMap", .Type=EMaterialParamType::Texture2D, .UiGroup={}}
    };
    // Untextured instances need no bound white texture, including at slot zero.
    Asset.SetCodeBlock("Surface", R"glsl(
    vec2 uv = mp.UV0 * PARAM_UVScaleOffset.xy + PARAM_UVScaleOffset.zw;
    vec4 base = PARAM_BaseColor;
    if (PARAM_Textured) base *= MahoSampleTexture2D(PARAM_Albedo, uv);
    vec3 orm = vec3(1.,PARAM_Roughness,PARAM_Metallic);
    if (PARAM_HasORM) {
        orm *= clamp(MahoSampleTexture2D(PARAM_ORM, uv).rgb, 0.0, 1.0);
        orm.g = max(orm.g, 0.04);
    }
    vec4 e = PARAM_EmissionModel;
    if (PARAM_HasEmission) e.rgb *= MahoSampleTexture2D(PARAM_EmissionMap, uv).rgb;
    surf.Opacity = base.a;
    surf.Emissive = e.rgb;
    ao = orm.r;
    surf.BaseColor = base.rgb;
    surf.Metallic = orm.b;
    surf.Roughness = orm.g;
    vec3 n = normalize(mp.WorldNormal);
    if (PARAM_HasNormal) {
        vec3 t = normalize(WorldTangent.xyz - n * dot(n, WorldTangent.xyz));
        vec3 b = cross(n, t) * sign(WorldTangent.w);
        vec3 local = MahoSampleTexture2D(PARAM_NormalMap, uv).xyz * 2.0 - 1.0;
        n = normalize(mat3(t, b, n) * local);
    }
    surf.Normal = n;
)glsl");
    return Asset;
}

bool ValidSurfaces(std::span<const FSurface> Surfaces)
{
    if (Surfaces.empty() || Surfaces.size() > UINT32_MAX) return false;
    std::unordered_set<FAssetGuid, FAssetGuidHasher> Seen;
    Seen.reserve(Surfaces.size());
    std::unordered_map<std::uint32_t, FRHITextureHandle> Slots;
    std::unordered_map<std::uint32_t, const FSurfaceImage*> Images;
    const auto ValidImage = [&](const FSurfaceImage& Surface)
    {
        if (!Surface.Texture.IsValid())
        {
            if (Surface.Texture != FRHITextureHandle{} || Surface.BindlessIndex != KInvalidBindlessIndex) return false;
            return true;
        }
        const auto& D = Surface.Desc;
        if (Surface.BindlessIndex > FMaterialTextureRef::KSlotMask
            || !D.Width || !D.Height || !D.MipLevels || D.Depth != 1 || D.ArrayLayers != 1 || !D.HasValidUsage()
            || D.Dimension != ERHITextureDimension::Texture2D || D.SampleCount != ERHISampleCount::Count1
            || !HasFlag(D.Usage, ERHITextureUsage::Sampled) || D.Format == ERHIFormat::Unknown
            || IsDepthFormat(D.Format) || IsIntegerColorFormat(D.Format)) return false;
        const auto [Slot, NewSlot] = Slots.emplace(Surface.BindlessIndex, Surface.Texture);
        if (!NewSlot && Slot->second != Surface.Texture) return false;
        const auto [Image, NewImage] = Images.emplace(Surface.Texture.Index, &Surface);
        if (!NewImage)
        {
            const auto& Other = Image->second->Desc;
            if (Image->second->Texture != Surface.Texture || Other.Format != D.Format || Other.Width != D.Width
                || Other.Height != D.Height || Other.MipLevels != D.MipLevels || Other.Usage != D.Usage) return false;
        }
        return true;
    };
    for (const auto& Surface : Surfaces)
    {
        if (!Surface.Material.IsValid() || !Seen.insert(Surface.Material).second || !Surface.Color.IsFinite()
            || !(Surface.Roughness >= 0 && Surface.Roughness <= 1 && Surface.Metallic >= 0 && Surface.Metallic <= 1)
            || Surface.Model > ESurfaceModel::WaterOptical || Surface.Blend > ESurfaceBlend::Translucent
            || !Surface.UVScaleOffset.IsFinite() || !(Surface.AlphaCutoff >= 0 && Surface.AlphaCutoff <= 1)
            || !std::ranges::all_of(Surface.Emission, [](float V) { return V >= 0 && V <= 65504; })
            || !std::ranges::all_of(Surface.ShadowTint, [](float V) { return V >= 0 && V <= 1; })
            || !ValidImage(Surface.ORM) || !ValidImage(Surface.EmissionMap)
            || !ValidImage(Surface.Albedo) || !ValidImage(Surface.NormalMap)) return false;
    }
    return true;
}
} // namespace

bool FPrograms::Initialize(const FRenderContext& Context, std::span<const FSurface> Surfaces, std::string& Error,
                          const Translucency::FPass* TranslucentPass, bool Resolve)
{
    if (Material || !Context.Material || !Context.Material->IsGpuReady() || !Context.Caps
        || !Context.Material->FindShadingModel("Unlit") || !ValidSurfaces(Surfaces)) return false;
    if (TranslucentPass && (!TranslucentPass->Shader || !TranslucentPass->ColorTargets
        || TranslucentPass->ColorTargets > KMaxRHIColorAttachments)) return false;
    BlendPass = TranslucentPass;
    Material = Context.Material;
    // The feature owns the one rollback path, including partial registration.
    return Register(Surfaces, Error, Resolve);
}

bool FPrograms::Register(std::span<const FSurface> Surfaces, std::string& Error, bool Resolve)
{
    const auto Asset = MakeMaster(Resolve);
    const auto Masked = std::ranges::any_of(Surfaces, [](const auto& S) { return S.Blend == ESurfaceBlend::Masked; });
    const auto Count = Factories.size() * (Masked ? 3u : 2u);
    for (std::size_t I = 0; I < Count; ++I)
    {
        auto& Layout = Layouts[I];
        Layout = Pass.GetBindingLayout(Asset, *FactoryAt(I), true);
        const auto Fields = Layout.GetParameterBindings();
        if (!Layout.IsValid(true) || Layout.Layout.PushConstantBytes != sizeof(FPassParameters)
            || Fields.size() != 3u || Fields[0].Offset != 0
            || Fields[1].Offset != offsetof(FPassParameters, Sun)) return false;
        if (!Material->RegisterVertexFactory(FactoryAt(I))) return false;
        ++RegisteredFactories;
    }
    RegisteredPass = Material->RegisterPassTemplate(&Pass);
    if (!RegisteredPass) return false;
    RegisteredDepth = Material->RegisterPassTemplate(&DepthPass);
    if (!RegisteredDepth) return false;
    if (Masked)
    {
        RegisteredDepthClip = Material->RegisterPassTemplate(&DepthClip);
        if (!RegisteredDepthClip) return false;
    }
    if (BlendPass && std::ranges::any_of(Surfaces, [](const auto& S) { return S.Blend == ESurfaceBlend::Translucent; }))
    {
        RegisteredTranslucent = Material->RegisterPassTemplate(BlendPass->Shader);
        if (!RegisteredTranslucent) return false;
    }
    if (Resolve)
    {
        RegisteredPulling = Material->RegisterVertexFactory(&VisibilityFactory());
        if (!RegisteredPulling) return false;
        RegisteredResolve = Material->RegisterPassTemplate(&VisibilityTemplate());
        if (!RegisteredResolve) return false;
    }
    FMaterialCompileDiagnostic Diagnostic{};
    Master = Material->RegisterMaterial(Asset, &Diagnostic);
    if (!Master.IsValid())
    {
        Error = Diagnostic.Message;
        return false;
    }
    Instances.reserve(Surfaces.size());
    Rows.reserve(Surfaces.size());
    for (const auto& S : Surfaces)
    {
        FMaterialInstanceAsset Instance;
        Instance.Name = "GPUDriven.Surface." + std::to_string(Instances.size());
        Instance.ParentMaterial = Master;
        Instance.Vectors.push_back({"BaseColor", S.Color});
        Instance.Vectors.push_back({"UVScaleOffset", S.UVScaleOffset});
        Instance.Vectors.push_back({"EmissionModel", {S.Emission[0], S.Emission[1], S.Emission[2], float(S.Model)}});
        Instance.Vectors.push_back({"TintClip", {S.ShadowTint[0], S.ShadowTint[1], S.ShadowTint[2],
            S.Blend == ESurfaceBlend::Masked ? S.AlphaCutoff : -1.f}});
        if (S.ORM.Texture.IsValid())
        {
            Instance.Bools.push_back({"HasORM", true});
            Instance.Textures.push_back({"ORM", {}, FMaterialTextureRef::Make(S.ORM.BindlessIndex).Packed});
        }
        if (S.EmissionMap.Texture.IsValid())
        {
            Instance.Bools.push_back({"HasEmission", true});
            Instance.Textures.push_back({"EmissionMap", {}, FMaterialTextureRef::Make(S.EmissionMap.BindlessIndex).Packed});
        }
        Instance.Scalars.push_back({"Roughness", S.Roughness});
        Instance.Scalars.push_back({"Metallic", S.Metallic});
        if (S.Albedo.Texture.IsValid())
        {
            Instance.Bools.push_back({"Textured", true});
            Instance.Textures.push_back({"Albedo", {}, FMaterialTextureRef::Make(S.Albedo.BindlessIndex).Packed});
        }
        if (S.NormalMap.Texture.IsValid())
        {
            Instance.Bools.push_back({"HasNormal", true});
            Instance.Textures.push_back({"NormalMap", {}, FMaterialTextureRef::Make(S.NormalMap.BindlessIndex).Packed});
        }
        const auto Handle = Material->CreateInstance(Instance);
        if (!Handle.IsValid()) return false;
        Instances.push_back(Handle);
        const auto Row = Material->GetInstanceIndex(Handle, Master);
        if (Row == KMaterialInvalidSlot) return false;
        Rows.push_back(Row);
    }
    return true;
}

bool FPrograms::IsReady() const
{
    if (!Material || Instances.empty()) return false;
    // Every instance uses the same master with no static switches.
    for (std::size_t I = 0; I < Factories.size(); ++I)
        if (!Material->IsPermutationReady(Instances.front(), Factories[I]->GetName(), Pass.GetName())
            || !Material->IsPermutationReady(Instances.front(), DepthFactories<false>[I]->GetName(), DepthPass.GetName())
            || (RegisteredDepthClip && !Material->IsPermutationReady(Instances.front(), DepthFactories<true>[I]->GetName(), DepthClip.GetName()))
            || (RegisteredTranslucent && !Material->IsPermutationReady(Instances.front(),
                Factories[I]->GetName(), BlendPass->Shader->GetName()))) return false;
    return !RegisteredResolve ||
        Material->IsPermutationReady(Instances.front(), VisibilityFactory().GetName(), VisibilityTemplate().GetName());
}

FRHIPipelineHandle FPrograms::Pipeline(EGeometry Geometry, const FRHIRenderTargetLayout& Targets,
                                       ERHICompareOp Compare, bool Clip, bool Translucent) const
{
    const auto Index = static_cast<std::size_t>(Geometry);
    const bool Depth = !Targets.ColorAttachmentCount;
    if (!Material || Instances.empty() || Index >= Factories.size() || !Targets.IsValid()
        || (Translucent && (!RegisteredTranslucent || Targets.ColorAttachmentCount != BlendPass->ColorTargets))
        || (!Depth && !Translucent && Targets.ColorAttachmentCount != 3) || Targets.DepthFormat == ERHIFormat::Unknown) return {};
    FMaterialPipelineTargetDesc Target{.Targets = Targets};
    Target.DepthCompareOp = Compare;
    if (Translucent)
    {
        Target.bOverrideBlend = true;
        Target.BlendMode = BlendPass->Blend;
        Target.bOverrideDepth = true;
        Target.bDepthTest = true;
        Target.bDepthWrite = false;
    }
    const auto& Inputs = Depth ? (Clip ? DepthFactories<true> : DepthFactories<false>) : Factories;
    return Material->GetGraphicsPipeline(Instances.front(), Inputs[Index]->GetName(),
        Depth ? (Clip ? DepthClip.GetName() : DepthPass.GetName()) : Translucent ? BlendPass->Shader->GetName() : Pass.GetName(),
        Target, EMaterialPipelinePolicy::Exact);
}

bool FPrograms::Release(const FRenderContext& Context) noexcept
{
    if (!Material) return true;
    if (Context.Material != Material) return false;
    bool Clean = true;
    const auto Remove = [&](auto Operation)
    {
        try { if (!Operation()) Clean = false; }
        catch (...) { Clean = false; }
    };
    for (auto I = Instances.rbegin(); I != Instances.rend(); ++I)
        Remove([&] { return Material->DestroyInstance(*I); });
    if (Master.IsValid()) Remove([&] { return Material->UnregisterMaterial(Master); });
    if (RegisteredResolve) Remove([&] { return Material->UnregisterPassTemplate(VisibilityTemplate().GetName()); });
    if (RegisteredPulling) Remove([&] { return Material->UnregisterVertexFactory(VisibilityFactory().GetName()); });
    if (RegisteredTranslucent) Remove([&] { return Material->UnregisterPassTemplate(BlendPass->Shader->GetName()); });
    if (RegisteredDepthClip) Remove([&] { return Material->UnregisterPassTemplate(DepthClip.GetName()); });
    if (RegisteredDepth) Remove([&] { return Material->UnregisterPassTemplate(DepthPass.GetName()); });
    if (RegisteredPass) Remove([&] { return Material->UnregisterPassTemplate(Pass.GetName()); });
    while (RegisteredFactories)
    {
        const auto* VF = FactoryAt(--RegisteredFactories);
        Remove([&] { return Material->UnregisterVertexFactory(VF->GetName()); });
    }
    OnDeviceFault();
    return Clean;
}

void FPrograms::OnDeviceFault() noexcept
{
    Instances.clear();
    Rows.clear();
    RegisteredFactories = 0;
    RegisteredResolve = RegisteredPulling = false;
    RegisteredPass = RegisteredTranslucent = RegisteredDepth = RegisteredDepthClip = false;
    Master = {};
    BlendPass = nullptr;
    Material = nullptr;
    Layouts = {};
}
} // namespace Maho::GPUDriven

namespace Maho::Translucency
{
const FPass* FAlphaTraits::MaterialPass() noexcept
{
    static const GPUDriven::TMeshPass<GPUDriven::EMeshPass::Translucent, FAlphaTraits> Shader;
    static const auto Pass = FPass::Bind<FAlphaTraits>(Shader);
    return &Pass;
}

const FPass* FWeightedOITTraits::MaterialPass() noexcept
{
    static const GPUDriven::TMeshPass<GPUDriven::EMeshPass::Translucent, FWeightedOITTraits> Shader;
    static const auto Pass = FPass::Bind<FWeightedOITTraits>(Shader);
    return &Pass;
}
} // namespace Maho::Translucency
