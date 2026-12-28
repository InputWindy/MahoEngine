// Copyright (c) 2026 Maho Engine contributors.
#include "Programs.h"
#include <RHI/TextureLayout.h>
#include <GPUDriven/Detail/SurfaceModels.h>
#include <MaterialResolveRenderFeature/VisibilityBuffer.h>

#include <cmath>

#include <algorithm>
#include <map>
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
const FSkinSurfaceVertexFactory Skin;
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
layout(location=6) out vec2 UV1;
layout(location=7) out vec4 VertexColor;
#ifdef MAHO_VELOCITY
layout(location=5) out vec3 PreviousWorld;
#endif

void main() {
    uint item = uint(gl_InstanceIndex);
    uint object = VisibleRows[item * 4u];
    FVertexFactoryOutput vertex = GetVertexFactoryOutput(uint(gl_VertexIndex), object);
    MaterialRow = VisibleRows[item * 4u + 3u];
    UV1 = vertex.UV1;
    VertexColor = vertex.Color;
    World = surfacePosition(MaterialRow, vertex.WorldPosition, vertex.UV0, Params.MaterialTimes.x);
#ifdef MAHO_VELOCITY
    PreviousWorld = surfacePosition(MaterialRow, vertex.PreviousWorldPosition, vertex.UV0, Params.MaterialTimes.y);
#endif
    Normal = vertex.WorldNormal;
    WorldTangent = vertex.WorldTangent;
    UV = vertex.UV0;
    gl_Position = Params.ViewProjection * vec4(World, 1.0);
}
)glsl";

constexpr std::string_view FragmentMain = R"glsl(
layout(location=0) in vec3 World;
layout(location=1) in vec3 Normal;
layout(location=2) in vec2 UV;
layout(location=3) flat in uint MaterialRow;
layout(location=6) in vec2 UV1;
layout(location=7) in vec4 VertexColor;
#ifndef MAHO_GPU_TRANSLUCENT
layout(location=1) out vec4 NormalRoughness;
#ifdef MAHO_VELOCITY
layout(location=5) in vec3 PreviousWorld;
#endif
#endif

void main() {
    FMaterialPixelParams mp = FMaterialPixelParams(World, Normal, UV, VertexColor, MaterialRow,
        UV1, dFdx(UV1), dFdy(UV1), Params.MaterialTimes.x);
    FMaterialSurfaceOut surf = MahoDefaultSurface();
    float ao;
    Surface(mp, WorldTangent, dFdx(UV), dFdy(UV), surf, ao);
    vec4 tintClip = PARAM_FOR_TintClip(MaterialRow);
    float baseAlpha = surf.Opacity;
    surf.Opacity = surfaceOpacity(MaterialRow, baseAlpha, UV, Params.MaterialTimes.x);
    if (!materialCovered(surf.Opacity, tintClip.w)) discard;
    vec4 e = vec4(surf.Emissive, PARAM_FOR_EmissionModel(MaterialRow).w);
#ifdef MAHO_GPU_TRANSLUCENT
    writeTranslucent(forwardSurface(surf.BaseColor,surf.Normal,e,tintClip.xyz,Params.Sun.xyz,Params.Sun.w,ao),
                     surf.Opacity);
#else
#ifdef MAHO_VELOCITY
    SceneMotion = surfaceMotion(World, PreviousWorld);
    // A newly uncovered texel has no matching previous material sample,
    // even if the old background happened to pass the depth test.
    if (tintClip.w >= 0.0 && floatBitsToUint(Params.MaterialTimes.x) != floatBitsToUint(Params.MaterialTimes.y) &&
        !materialCovered(surfaceOpacity(MaterialRow,baseAlpha,UV,Params.MaterialTimes.y),tintClip.w))
        SceneMotion.w = -1.0;
#endif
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
#ifdef MAHO_DEPTH_DISPLACED
vec2 UV;
uint Row;
#else
layout(location=0) out vec2 UV;
layout(location=1) flat out uint Row;
#endif
void main() {
    uint i = uint(gl_InstanceIndex) * 4u;
    FVertexFactoryOutput vertex = GetVertexFactoryOutput(uint(gl_VertexIndex), VisibleRows[i]);
    UV = vertex.UV0;
    Row = VisibleRows[i + 3u];
    vec3 world = surfacePosition(Row, vertex.WorldPosition, UV, Params.MaterialTimes.x);
    gl_Position = Params.ViewProjection * vec4(world, 1.0);
}
)glsl";
constexpr std::string_view ClipFragmentMain = R"glsl(
layout(location=0) in vec2 UV;
layout(location=1) flat in uint Row;
void main() {
    vec4 transform = PARAM_FOR_UVScaleOffset(Row);
    vec4 base = SurfaceBase(Row, materialUV(UV,transform), dFdx(UV)*transform.xy, dFdy(UV)*transform.xy);
    float opacity = surfaceOpacity(Row, base.a * PARAM_FOR_BaseColor(Row).a, UV, Params.MaterialTimes.x);
    if (!materialCovered(opacity, PARAM_FOR_TintClip(Row).w)) discard;
}
)glsl";

enum class EMeshPass { Opaque, Translucent, Depth, DepthMasked, DepthDisplaced };
template<EMeshPass Kind, class TBlend = void>
class TMeshPass final : public IMaterialPassTemplate
{
public:
    static constexpr bool Blended = Kind == EMeshPass::Translucent;
    static constexpr bool Displaced = Kind == EMeshPass::DepthDisplaced;
    static constexpr bool MaskDepth = Kind == EMeshPass::DepthMasked;
    static constexpr bool PositionOnly = Kind == EMeshPass::Depth;
    std::string_view GetName() const noexcept override
    {
        if constexpr (PositionOnly) return "GPUDriven.Depth";
        else if constexpr (MaskDepth) return "GPUDriven.DepthMasked";
        else if constexpr (Displaced) return "GPUDriven.DepthDisplaced";
        else if constexpr (Blended) return TBlend::Name;
        else return "GPUDriven.Opaque";
    }

    bool ShouldCompile(const FMaterialAsset& Asset, const FMaterialStaticAnalysisResult&,
        const IMaterialVertexFactory& VF) const noexcept override
    {
        const auto& Allowed = PositionOnly ? DepthFactories<false> : (MaskDepth || Displaced) ? DepthFactories<true> : Factories;
        return Asset.Domain == "GPUDriven" && Asset.ShadingModel == "Unlit"
            && Asset.BlendMode == EMaterialBlendModeType::Opaque && Asset.HasUsageTag(VF.GetUsageTag())
            && std::ranges::any_of(Allowed, [&](const auto* F) { return F->GetName() == VF.GetName(); });
    }

    std::vector<EShaderStageType> GetRequiredStages(const FMaterialAsset&,
        const FMaterialStaticAnalysisResult&) const override try
    {
        if constexpr (PositionOnly || Displaced) return {EShaderStageType::Vertex};
        else return {EShaderStageType::Vertex, EShaderStageType::Fragment};
    }
    catch (...) { return {}; }

    FMaterialPassBindingLayout GetBindingLayout(const FMaterialAsset& Asset,
        const IMaterialVertexFactory& VF, bool Bindless) const noexcept override
    {
        if constexpr (Kind == EMeshPass::Opaque)
            if (!Asset.FindCodeBlock("Velocity").empty())
                return FMaterialPassBindingLayout::FromParameters<FVelocityOpaqueParameters>(VF, Bindless);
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
        if constexpr (Kind == EMeshPass::Opaque)
            if (!Ctx.FindWrappedCodeBlock("Velocity").empty())
            {
                Out += "\n#define MAHO_VELOCITY\n";
                if (Stage == EShaderStageType::Fragment) Out += MotionSource;
            }
        if constexpr (!PositionOnly) AppendSilhouette(Ctx, Out);
        if (Stage == EShaderStageType::Vertex)
        {
            Out += Ctx.VertexFactoryGlsl;
            if constexpr (Displaced) Out += "\n#define MAHO_DEPTH_DISPLACED\n";
            Out += PositionOnly ? DepthMain : (MaskDepth || Displaced) ? ClipVertexMain : VertexMain;
            return true;
        }
        if constexpr (PositionOnly || Displaced) return false;
        if (Stage != EShaderStageType::Fragment) return false;
        if constexpr (MaskDepth)
        {
            AppendSurfaceBase(Out);
            Out += ClipFragmentMain;
            return true;
        }
        Out += Ctx.ShadingModelLibraryGlsl;
        if constexpr (Blended) Out += "\n#define MAHO_GPU_TRANSLUCENT\n";
        Out += SurfaceEncoding;
        Out += "\nlayout(location=0) out vec4 Color;\n";
        if constexpr (Blended) Out += TBlend::Writer;
        Out += "\nlayout(location=4) in vec4 WorldTangent;\n";
        AppendSurfaceProgram(Ctx, Out);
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
            H.AppendText("GPUDriven.Pass.8");
            HashSurfaceProgram(H);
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
const TMeshPass<EMeshPass::DepthDisplaced> DisplacedDepth;

using FSurfaceVariants = std::map<std::string_view, std::int32_t>;

FMaterialAsset MakeMaster(bool Resolve, const FSurfaceVariants& Variants,
                          const FMaterialSilhouettes& Silhouettes, std::uint32_t Samples)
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
    for (std::uint32_t I=0; I<Samples; ++I)
        Asset.Params.push_back({.Name="Sample"+std::to_string(I), .Type=EMaterialParamType::Texture2D, .UiGroup={}});
    if (!Silhouettes.Programs.empty())
    {
        Asset.Params.push_back({.Name="SilhouetteId", .Type=EMaterialParamType::Int, .UiGroup={}});
        Asset.SetCodeBlock("Silhouette", Silhouettes.Glsl() + R"glsl(
vec3 surfacePosition(uint row, vec3 world, vec2 uv0, float time) {
    return materialPosition(uint(PARAM_FOR_SilhouetteId(row)),world,uv0,time);
}
float surfaceOpacity(uint row, float alpha, vec2 uv0, float time) {
    return materialOpacity(uint(PARAM_FOR_SilhouetteId(row)),alpha,uv0,time);
}
)glsl");
    }
    if (!Variants.empty())
    {
        Asset.Params.push_back({.Name="SurfaceKind", .Type=EMaterialParamType::Int, .UiGroup={}});
        std::string Dispatch = "    vec4 custom0 = MahoCustomData(mp.InstanceId,0u), custom1 = MahoCustomData(mp.InstanceId,1u);\n"
                               "    switch (PARAM_SurfaceKind) {\n";
        for (const auto& [Body, Index] : Variants)
        {
            const std::string Name = "Variant" + std::to_string(Index);
            Asset.SetCodeBlock(Name, std::string(Body));
            AppendMaterialCase(Dispatch,std::to_string(Index),Name);
        }
        Dispatch += "    }\n";
        Dispatch += MaterialFinishSurface;
        Asset.SetCodeBlock("Dispatch", Dispatch);
    }
    // Untextured instances need no bound white texture, including at slot zero.
    Asset.SetCodeBlock("Surface", R"glsl(
    vec2 uv = materialUV(mp.UV0, PARAM_UVScaleOffset);
    dx *= PARAM_UVScaleOffset.xy;
    dy *= PARAM_UVScaleOffset.xy;
    vec4 base = SurfaceBase(mp.InstanceId, uv, dx, dy);
    vec3 orm = PARAM_HasORM ? SurfaceTexture(PARAM_ORM, uv, dx, dy).rgb : vec3(1);
    vec3 emission = PARAM_HasEmission ? SurfaceTexture(PARAM_EmissionMap, uv, dx, dy).rgb : vec3(1);
    vec3 normal = PARAM_HasNormal ? SurfaceTexture(PARAM_NormalMap, uv, dx, dy).xyz : vec3(0);
    surf.Opacity = PARAM_BaseColor.a;
    surf.Emissive = PARAM_EmissionModel.rgb;
    ao = 1.0;
    surf.BaseColor = PARAM_BaseColor.rgb;
    surf.Metallic = PARAM_Metallic;
    surf.Roughness = PARAM_Roughness;
    surf.Normal = mp.WorldNormal;
    materialMaps(surf, ao, WorldTangent, base, orm, normal, emission, PARAM_HasORM, PARAM_HasNormal);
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
            || !RHI::Texture2DPayloadBytes(D) || !D.HasValidUsage()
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
            || !(Surface.Color.W >= 0 && Surface.Color.W <= 1)
            || !Surface.Custom0.IsFinite() || !Surface.Custom1.IsFinite()
            || !(Surface.Roughness >= 0 && Surface.Roughness <= 1 && Surface.Metallic >= 0 && Surface.Metallic <= 1)
            || Surface.Model > ESurfaceModel::WaterOptical || Surface.Blend > ESurfaceBlend::Translucent
            || !Surface.UVScaleOffset.IsFinite() || !(Surface.AlphaCutoff >= 0 && Surface.AlphaCutoff <= 1)
            || !std::ranges::all_of(Surface.Emission, [](float V) { return V >= 0 && V <= 65504; })
            || !std::ranges::all_of(Surface.ShadowTint, [](float V) { return V >= 0 && V <= 1; })
            || !ValidImage(Surface.ORM) || !ValidImage(Surface.EmissionMap)
            || !ValidImage(Surface.Albedo) || !ValidImage(Surface.NormalMap)
            || (Surface.Blend == ESurfaceBlend::Opaque && !Surface.Program.Silhouette.Coverage.empty())) return false;
        for (std::size_t I=0; I<Surface.Samples.size(); ++I)
            if (!ValidImage(Surface.Samples[I])
                || Surface.Samples[I].Texture.IsValid() != (I < Surface.Program.TextureCount)) return false;
    }
    return true;
}
} // namespace

bool FPrograms::Initialize(const FRenderContext& Context, std::span<const FSurface> Surfaces, std::string& Error,
                          const Translucency::FPass* TranslucentPass, bool Resolve, bool Velocity)
{
    if (Material || !Context.Material || !Context.Material->IsGpuReady() || !Context.Caps
        || !Context.Material->FindShadingModel("Unlit") || !ValidSurfaces(Surfaces)) return false;
    if (TranslucentPass && (!TranslucentPass->Shader || !TranslucentPass->ColorTargets
        || TranslucentPass->ColorTargets > KMaxRHIColorAttachments)) return false;
    bVelocity = Velocity;
    BlendPass = TranslucentPass;
    Material = Context.Material;
    // The feature owns the one rollback path, including partial registration.
    if (!Register(Surfaces, Error, Resolve)) return false;
    if (Resolve)
    {
        FMaterialSilhouettes Table;
        std::vector<FVisibilityMaterialRow> Selection;
        Selection.reserve(Rows.size());
        for (std::size_t I = 0; I < Rows.size(); ++I)
        {
            const auto& S = Surfaces[I];
            const auto Id = S.Blend == ESurfaceBlend::Opaque && !S.Program.Silhouette.Empty()
                ? Table.Add(S.Program.Silhouette) : 0u;
            Selection.push_back({Rows[I], Id});
        }
        Raster = CompileVisibilityMaterials(Context, Table, Selection, Error);
        if (!Raster) return false;
    }
    return true;
}

std::span<const std::uint32_t> FPrograms::SilhouetteRemap() const noexcept
{
    return Raster ? VisibilityRowLayout(*Raster).ProgramRemap : std::span<const std::uint32_t>{};
}

bool FPrograms::Register(std::span<const FSurface> Surfaces, std::string& Error, bool Resolve)
{
    // Deterministic source irrespective of scene ordering. Material slots
    // and parameter values do not contribute to permutation cardinality.
    FSurfaceVariants Variants;
    std::uint32_t Samples = 0;
    for (const auto& S : Surfaces)
    {
        Samples = std::max(Samples, S.Program.TextureCount);
        if (!S.Program.IsValid())
        {
            Error = "Surface expression violates coverage, derivative or pass independence at material "
                + std::to_string(&S - Surfaces.data());
            return false;
        }
        if (!S.Program.Body.empty()) Variants.try_emplace(S.Program.Body);
    }
    if (Variants.size() > INT32_MAX) return false;
    std::int32_t Next = 0;
    for (auto& Item : Variants) Item.second = ++Next;
    const auto Silhouettes = CollectSilhouettes(Surfaces);
    if (!Silhouettes.IsValid()) return false;
    auto Asset = MakeMaster(Resolve, Variants, Silhouettes, Samples);
    if (bVelocity) Asset.SetCodeBlock("Velocity", "// Stable object motion");
    bOpaqueWPO = std::ranges::any_of(Surfaces, [](const auto& S) {
        return S.Blend == ESurfaceBlend::Opaque && !S.Program.Silhouette.WorldPositionOffset.empty();
    });
    const auto Masked = std::ranges::any_of(Surfaces, [](const auto& S) { return S.Blend == ESurfaceBlend::Masked; });
    const auto Count = Factories.size() * ((Masked || bOpaqueWPO) ? 3u : 2u);
    for (std::size_t I = 0; I < Count; ++I)
    {
        auto& Layout = Layouts[I];
        const auto* Factory = FactoryAt(I);
        Layout = I < 4 ? Pass.GetBindingLayout(Asset, *Factory, true)
                       : DepthPass.GetBindingLayout(Asset, *Factory, true);
        if (I < 4 && BlendPass)
        {
            // Blended draws use the same indirection as opaque draws, without motion.
            // A valid material layout alone does not guarantee this recorder's ABI.
            auto& Expected = BlendedLayouts[I];
            Expected = FMaterialPassBindingLayout::FromParameters<FOpaqueParameters>(*Factory, true);
            const auto Actual = BlendPass->Shader->GetBindingLayout(Asset, *Factory, true);
            if (!Expected.IsValid(true) || !Actual.IsValid(true) || !Actual.Matches(*Factory)
                || Actual.GetParameterBindings().size() != Expected.GetParameterBindings().size()
                || Actual.GetDeclarations() != Expected.GetDeclarations() || Actual.Layout != Expected.Layout
                || Actual.MaterialGlobalsUboSlot != Expected.MaterialGlobalsUboSlot
                || Actual.MaterialParamSsboSlot != Expected.MaterialParamSsboSlot
                || Actual.MaterialCubeTextureSlot != Expected.MaterialCubeTextureSlot
                || Actual.MaterialArray2DTextureSlot != Expected.MaterialArray2DTextureSlot)
            {
                Error = "Translucency pass layout does not match mesh draw inputs";
                return false;
            }
        }
        const auto Fields = Layout.GetParameterBindings();
        if (!Layout.IsValid(true) || Layout.Layout.PushConstantBytes != sizeof(FPassParameters)
            || Fields.size() != ((bVelocity && I < 4) ? 5u : 4u) || Fields[0].Offset != 0
            || Fields[1].Offset != offsetof(FPassParameters, Sun)) return false;
        if (!Material->RegisterVertexFactory(FactoryAt(I))) return false;
        ++RegisteredFactories;
    }
    RegisteredPass = Material->RegisterPassTemplate(&Pass);
    if (!RegisteredPass) return false;
    RegisteredDepth = Material->RegisterPassTemplate(&DepthPass);
    if (!RegisteredDepth) return false;
    if (bOpaqueWPO)
    {
        RegisteredDisplaced = Material->RegisterPassTemplate(&DisplacedDepth);
        if (!RegisteredDisplaced) return false;
    }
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
        if (!S.Program.Silhouette.Empty())
            Instance.Ints.push_back({"SilhouetteId", static_cast<std::int32_t>(Silhouettes.Find(S.Program.Silhouette))});
        for (std::uint32_t I=0; I<S.Program.TextureCount; ++I)
            Instance.Textures.push_back({"Sample"+std::to_string(I), {}, FMaterialTextureRef::Make(S.Samples[I].BindlessIndex).Packed});
        if (!Variants.empty())
        {
            if (!S.Program.Body.empty()) Instance.Ints.push_back({"SurfaceKind", Variants.at(S.Program.Body)});
            Instance.CustomData0 = S.Custom0;
            Instance.CustomData1 = S.Custom1;
        }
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
        if (!S.Program.Body.empty()) Authored.emplace(S.Material, Handle);
        const auto Row = Material->GetInstanceIndex(Handle, Master);
        if (Row == KMaterialInvalidSlot) return false;
        Rows.push_back(Row);
    }
    return true;
}

bool FPrograms::SetSurfaceData(FAssetGuid Id, FVec4 Custom0, FVec4 Custom1)
{
    if (!Material || !Custom0.IsFinite() || !Custom1.IsFinite()) return false;
    const auto It = Authored.find(Id);
    return It != Authored.end() && Material->SetInstanceCustomData(It->second, Custom0, Custom1, {}, {});
}

EMaterialPermutationState FPrograms::GetState(FMaterialCompileDiagnostic* Diagnostic) const
{
    using E = EMaterialPermutationState;
    if (Diagnostic) *Diagnostic = {};
    if (!Material || Instances.empty()) return E::Unavailable;
    E Result = E::Ready;
    // All instances use the same master with no static switches. A failed
    // job takes priority even while other factories are still compiling.
    const auto Check = [&](const IMaterialVertexFactory& VF, const IMaterialPassTemplate& Shader)
    {
        if (Result == E::Failed || Result == E::Unavailable) return;
        const auto Current = Material->GetPermutationState(Instances.front(),VF.GetName(),Shader.GetName(),Diagnostic);
        if (Current != E::Ready) Result = Current;
    };
    for (std::size_t I = 0; I < Factories.size(); ++I)
    {
        Check(*Factories[I], Pass);
        Check(*DepthFactories<false>[I], DepthPass);
        if (RegisteredDisplaced) Check(*DepthFactories<true>[I], DisplacedDepth);
        if (RegisteredDepthClip) Check(*DepthFactories<true>[I], DepthClip);
        if (RegisteredTranslucent) Check(*Factories[I], *BlendPass->Shader);
    }
    if (RegisteredResolve) Check(VisibilityFactory(), VisibilityTemplate());
    return Result;
}

FRHIPipelineHandle FPrograms::Pipeline(EGeometry Geometry, const FRHIRenderTargetLayout& Targets,
                                       ERHICompareOp Compare, EDepthPath Path, bool Translucent) const
{
    const auto Index = static_cast<std::size_t>(Geometry);
    const bool Depth = !Targets.ColorAttachmentCount;
    if (!Material || Instances.empty() || Index >= Factories.size() || !Targets.IsValid()
        || (Translucent && (!RegisteredTranslucent || Targets.ColorAttachmentCount != BlendPass->ColorTargets))
        || (!Depth && !Translucent && Targets.ColorAttachmentCount != (bVelocity ? 4u : 3u)) || Targets.DepthFormat == ERHIFormat::Unknown) return {};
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
    const auto& Inputs = Depth ? (Path == EDepthPath::Position ? DepthFactories<false> : DepthFactories<true>) : Factories;
    const auto DepthName = Path == EDepthPath::Position ? DepthPass.GetName()
        : Path == EDepthPath::Masked ? DepthClip.GetName() : DisplacedDepth.GetName();
    return Material->GetGraphicsPipeline(Instances.front(), Inputs[Index]->GetName(),
        Depth ? DepthName : Translucent ? BlendPass->Shader->GetName() : Pass.GetName(),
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
    if (RegisteredDisplaced) Remove([&] { return Material->UnregisterPassTemplate(DisplacedDepth.GetName()); });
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
    Raster.reset();
    bOpaqueWPO = false;
    Instances.clear();
    Authored.clear();
    Rows.clear();
    RegisteredFactories = 0;
    RegisteredResolve = RegisteredPulling = false;
    RegisteredPass = RegisteredTranslucent = RegisteredDepth = RegisteredDepthClip = RegisteredDisplaced = false;
    Master = {};
    BlendPass = nullptr;
    Material = nullptr;
    Layouts = {};
    BlendedLayouts = {};
    bVelocity = false;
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
