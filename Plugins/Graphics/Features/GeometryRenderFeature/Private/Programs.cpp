// Copyright (c) 2026 Maho Engine contributors.
#include "Programs.h"
#include <Material/SurfaceDependencies.h>
#include <Material/VertexFactories/Usage.h>
#include <Material/VertexFactories/Varyings.h>
#include <RHI/TextureLayout.h>
#include <GPUDriven/Detail/SurfaceModels.h>
#include <GPUDriven/InstanceData.h>
#include <GPUDriven/Landscape.h>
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
class FSurfacePolicyModel final : public IMaterialShadingModel
{
public:
    std::string_view GetName() const noexcept override { return "GPUDriven.Surface"; }
    void EmitLibraryGlsl(const FMaterialEmitContext& Ctx, std::string& Out) const override
    {
        Out = MaterialSurfaceABI;
        // Asset code blocks participate in the permutation and disk keys.
        Out += Ctx.FindWrappedCodeBlock("SurfaceShading");
    }
    void EmitEvaluateGlsl(const FMaterialEmitContext&, std::string& Out) const override { Out = SurfaceEncoding; }
    FMaterialHash128 GetCodeHash() const noexcept override
    {
        static const auto Key = []() noexcept
        {
            FMaterialHasher H;
            H.AppendText(MaterialSurfaceABI);
            H.AppendText(SurfaceEncoding);
            return H.Finalize128();
        }();
        return Key;
    }
};
const FSurfacePolicyModel PolicyModel;
const TQuantizedVertexFactory<> Rigid;
const FSkinSurfaceVertexFactory Skin;
const TQuantizedSplineFactory<> Spline;
const FLandscapeVertexFactory Landscape;
constexpr std::array<const IMaterialVertexFactory*, 4> Factories{&Rigid, &Skin, &Spline, &Landscape};
template<class VF> const VF DepthInputs;
const TSkinDepthFactory<true,false> SkinChannels;
template<bool Clip> constexpr std::array<const IMaterialVertexFactory*, 4> DepthFactories{
    &DepthInputs<TQuantizedVertexFactory<DepthFetch<Clip>>>, &DepthInputs<TSkinDepthFactory<Clip>>,
    &DepthInputs<TQuantizedSplineFactory<DepthFetch<Clip>>>, &DepthInputs<TLandscapeDepthFactory<Clip>>};

const IMaterialVertexFactory* FactoryAt(std::size_t I)
{
    return I < 4 ? Factories[I] : I < 8 ? DepthFactories<false>[I-4] : DepthFactories<true>[I-8];
}
static_assert(static_cast<unsigned>(EGeometry::Rigid) == 0 && static_cast<unsigned>(EGeometry::Skin) == 1
    && static_cast<unsigned>(EGeometry::Spline) == 2 && static_cast<unsigned>(EGeometry::Landscape) == 3);

// The actual interface is derived from the active semantic set in MakeMaster.
// Plain depth has no vertex channels and displacement needs no varyings.
constexpr std::string_view VertexInputs = R"glsl(
void prepareVertex(uint id, uint row, vec2 uv) {
    loadMaterialInputs(row);
#ifdef MAHO_DEPTH_DISPLACED
    mahoPositionInputs(id,uv);
#else
    mahoVertexInputs(id,uv);
#endif
}
)glsl";

// Position and motion use the final two words. The preceding word belongs
// to the factory (rigid instance attribute or skin channel flag).
constexpr std::string_view RigidHistory = R"glsl(
uvec2 historyExclusions(uint object) {
    uint i = object * 36u + 34u;
    return uvec2(VFObjects[i], VFObjects[i+1u]);
}
)glsl";
constexpr std::string_view FixedHistory = R"glsl(
uvec2 historyExclusions(uint object) { return VFObject[8].zw; }
)glsl";
constexpr std::string_view TileHistory = R"glsl(
uvec2 historyExclusions(uint object) { return VFTile[8].zw; }
)glsl";

// Only the coverage subset crosses the rasterizer on a masked depth pass.
constexpr std::string_view InstanceInterpolant = R"glsl(
#if defined(MAHO_INSTANCE_WORD) && (!defined(MAHO_DEPTH_MASKED) || defined(MAHO_INSTANCE_COVERAGE))
#define MAHO_PASS_INSTANCE
layout(location=MAHO_FIRST_CHANNEL) flat MAHO_DIRECTION uint mahoPassInstance;
#undef MAHO_FIRST_CHANNEL
#ifdef MAHO_DEPTH_MASKED
#define MAHO_FIRST_CHANNEL 3
#else
#define MAHO_FIRST_CHANNEL 7
#endif
#endif
)glsl";

constexpr std::string_view VertexMain = R"glsl(
layout(location=0) out vec3 World;
layout(location=1) out vec3 Normal;
layout(location=2) out vec2 UV;
layout(location=3) flat out uint DrawRow;
layout(location=4) out vec4 WorldTangent;
#ifdef MAHO_VELOCITY
layout(location=5) out vec4 PreviousWorld;
#endif

void main() {
    uint item = uint(gl_InstanceIndex);
    uint object = VisibleRows[item * 4u];
#ifdef MAHO_PASS_INSTANCE
    mahoPassInstance = LoadInstanceWord(VFObjects,object);
#endif
    FVertexFactoryOutput vertex = GetVertexFactoryOutput(uint(gl_VertexIndex), object);
    DrawRow = VisibleRows[item * 4u + 3u];
    uint MaterialRow = DrawRow & 0x3fffffffu;
    bool displace = (DrawRow & 0x40000000u) == 0u;
    prepareVertex(uint(gl_VertexIndex),MaterialRow,vertex.UV0);
    World = displace ? surfacePosition(MaterialRow, vertex.WorldPosition, vertex.UV0, Params.MaterialTimes.x) : vertex.WorldPosition;
#ifdef MAHO_VELOCITY
    bool history = hasSurfaceHistory(historyExclusions(object));
    vec3 previous = vertex.PreviousWorldPosition;
    if (history && displace) previous = surfacePosition(MaterialRow, previous, vertex.UV0, Params.MaterialTimes.y);
    PreviousWorld = vec4(previous, history ? 1.0 : 0.0);
#endif
    Normal = vertex.WorldNormal;
    WorldTangent = vertex.WorldTangent;
    UV = vertex.UV0;
#ifdef MAHO_VARYING_PACKS
    mahoEvaluateVertex(0u,World,Normal,UV,Params.MaterialTimes.x,mahoPassVarying);
#endif
    gl_Position = Params.ViewProjection * vec4(World, 1.0);
}
)glsl";

constexpr std::string_view FragmentMain = R"glsl(
layout(location=0) in vec3 World;
layout(location=1) in vec3 Normal;
layout(location=2) in vec2 UV;
layout(location=3) flat in uint DrawRow;
#ifndef MAHO_GPU_TRANSLUCENT
layout(location=1) out vec4 NormalRoughness;
#ifdef MAHO_VELOCITY
layout(location=5) in vec4 PreviousWorld;
#endif
#endif

void main() {
    uint MaterialRow = DrawRow & 0x3fffffffu;
    loadMaterialInputs(MaterialRow);
#ifdef MAHO_PASS_INSTANCE
    mahoInstanceWord = mahoPassInstance;
#endif
    mahoPixelInputs(UV);
    float ao;
    FMaterialSurfaceOut surf = mahoEvaluatePixel(MaterialRow, World, Normal, WorldTangent, UV,
        dFdx(UV), dFdy(UV), gl_FragCoord.xy, Params.MaterialTimes.zw, ao);
    vec4 tintClip = PARAM_FOR_TintClip(MaterialRow);
    float baseAlpha = surf.Opacity;
    surf.Opacity = surfaceOpacity(MaterialRow, baseAlpha, UV, Params.MaterialTimes.x);
    if (!materialCovered(surf.Opacity, tintClip.w)) discard;
    vec4 e = surfaceEmission(surf,MaterialRow);
#ifdef MAHO_GPU_TRANSLUCENT
#ifdef MAHO_OPTICAL_OPACITY
    surf.Opacity *= mahoOpticalOpacity;
#endif
    writeTranslucent(forwardSurface(surf,World,e,tintClip.xyz,Params.Sun.xyz,Params.Sun.w,ao),
                     surf.Opacity);
#else
#ifdef MAHO_VELOCITY
    SceneMotion = PreviousWorld.w > 0.5 ? surfaceMotion(World, PreviousWorld.xyz) : vec4(0,0,0,-1);
#ifdef MAHO_INSTANCE_COVERAGE
    // No previous coverage word is available to prove sample continuity.
    SceneMotion.w = -1.0;
#endif
    // A newly uncovered texel has no matching previous material sample,
    // even if the old background happened to pass the depth test.
#ifdef MAHO_ORDERED_HISTORY
    if (SceneMotion.w > 0.0 && tintClip.w >= 0.0) {
        vec4 clip = motionMatrix(4u) * vec4(PreviousWorld.xyz,1.0);
        vec2 prior = 0.5 + 0.5 * clip.xy / clip.w + uintBitsToFloat(MotionView[8].zw);
        if (!all(greaterThanEqual(prior,vec2(0))) || !all(lessThan(prior,vec2(1)))) {
            SceneMotion.w = -1.0;
        } else {
            uvec2 cell = uvec2(prior * Params.MaterialTimes.zw);
            if (!materialCovered(mahoRasterOpacity(uint(PARAM_FOR_SilhouetteId(MaterialRow)),baseAlpha,
                    UV,Params.MaterialTimes.y,cell),tintClip.w))
                SceneMotion.w = -1.0;
        }
    }
#else
    if (SceneMotion.w > 0.0 && tintClip.w >= 0.0 && floatBitsToUint(Params.MaterialTimes.x) != floatBitsToUint(Params.MaterialTimes.y) &&
        !materialCovered(surfaceOpacity(MaterialRow,baseAlpha,UV,Params.MaterialTimes.y),tintClip.w))
        SceneMotion.w = -1.0;
#endif
#endif
    EncodedSurface = packSurface(e, tintClip.xyz, ao);
    if (Params.Sun.w < 0.0) Color = vec4(surf.BaseColor, surf.Metallic);
    else {
        vec3 rgb = forwardSurface(surf,World,e,tintClip.xyz,Params.Sun.xyz,Params.Sun.w,ao);
        Color = vec4(rgb, 1.0);
    }
    NormalRoughness = vec4(surf.Normal, encodeRoughness(surf.Roughness, DrawRow));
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
#ifdef MAHO_PASS_INSTANCE
    mahoPassInstance = LoadInstanceWord(VFObjects,VisibleRows[i]);
#endif
    FVertexFactoryOutput vertex = GetVertexFactoryOutput(uint(gl_VertexIndex), VisibleRows[i]);
    UV = vertex.UV0;
    uint draw = VisibleRows[i + 3u];
    Row = draw & 0x3fffffffu;
    prepareVertex(uint(gl_VertexIndex),Row,UV);
    vec3 world = (draw & 0x40000000u) == 0u ? surfacePosition(Row, vertex.WorldPosition, UV, Params.MaterialTimes.x) : vertex.WorldPosition;
    gl_Position = Params.ViewProjection * vec4(world, 1.0);
}
)glsl";
constexpr std::string_view ClipFragmentMain = R"glsl(
layout(location=0) in vec2 UV;
layout(location=1) flat in uint Row;
void main() {
    loadMaterialInputs(Row);
#ifdef MAHO_PASS_INSTANCE
    mahoInstanceWord = mahoPassInstance;
#endif
    mahoPixelInputs(UV);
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
        const auto Accepts = [&](const IMaterialVertexFactory* F)
        {
            if constexpr (Displaced)
                if (F == DepthFactories<true>[1] && Asset.HasUsageTag(SkinChannels.GetUsageTag())) F = &SkinChannels;
            return F->GetName() == VF.GetName();
        };
        return Asset.Domain == "GPUDriven" && Asset.ShadingModel == PolicyModel.GetName()
            && Asset.BlendMode == EMaterialBlendModeType::Opaque && Asset.HasUsageTag(VF.GetUsageTag())
            && Asset.HasUsageTag(GetName())
            && std::ranges::any_of(Allowed, Accepts);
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
                return FMaterialPassBindingLayout::FromParameters<FVelocityOpaqueParameters>(VF, Bindless, {}, &Asset);
        constexpr bool HasSurface = Kind == EMeshPass::Opaque || Blended;
        return FMaterialPassBindingLayout::FromParameters<FOpaqueParameters>(VF, Bindless, {}, HasSurface ? &Asset : nullptr);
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
        if constexpr (!PositionOnly)
        {
            Out += MaskDepth ? "\n#define MAHO_DEPTH_MASKED\n#define MAHO_FIRST_CHANNEL 2\n"
                             : "\n#define MAHO_FIRST_CHANNEL 6\n";
            AppendSilhouette(Ctx, Out);
            if constexpr (!MaskDepth && !Displaced)
            {
                if (Stage==EShaderStageType::Vertex) Out += "\n#define MAHO_EVALUATE_VERTEX\n";
                Out += Ctx.FindWrappedCodeBlock("Varyings");
            }
        }
        if (Stage == EShaderStageType::Vertex)
        {
            Out += Ctx.VertexFactoryGlsl;
            if constexpr (Kind == EMeshPass::Opaque)
                if (!Ctx.FindWrappedCodeBlock("Velocity").empty())
                {
                    Out += MotionEligibility;
                    const auto Name = Ctx.VertexFactory->GetName();
                    if (Name == Rigid.GetName()) Out += RigidHistory;
                    else if (Name == Landscape.GetName()) Out += TileHistory;
                    else if (Name == Skin.GetName() || Name == Spline.GetName()) Out += FixedHistory;
                    else return false;
                }
            if constexpr (Displaced) Out += "\n#define MAHO_DEPTH_DISPLACED\n";
            if constexpr (!PositionOnly)
            {
                if constexpr (!Displaced)
                {
                    Out += "\n#define MAHO_DIRECTION out\n";
                    Out += InstanceInterpolant;
                    Out += VertexChannels::Interpolants;
                    Out += VertexChannels::Vertex;
                }
                else Out += VertexChannels::Position;
                Out += VertexInputs;
            }
            Out += PositionOnly ? DepthMain : (MaskDepth || Displaced) ? ClipVertexMain : VertexMain;
            return true;
        }
        if constexpr (PositionOnly || Displaced) return false;
        if (Stage != EShaderStageType::Fragment) return false;
        Out += "\n#define MAHO_DIRECTION in\n";
        Out += InstanceInterpolant;
        Out += VertexChannels::Interpolants;
        Out += VertexChannels::Pixel;
        if constexpr (MaskDepth)
        {
            AppendSurfaceBase(Out);
            Out += ClipFragmentMain;
            return true;
        }
        Out += Ctx.ShadingModelLibraryGlsl;
        if constexpr (Blended) Out += "\n#define MAHO_GPU_TRANSLUCENT\n";
        Out += "\nlayout(location=0) out vec4 Color;\n";
        if constexpr (Blended)
        {
            Out += TBlend::Writer;
            Out += Ctx.FindWrappedCodeBlock("OpticalOpacity");
        }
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
            H.AppendText(VertexChannels::Interpolants);
            H.AppendText(VertexChannels::Vertex);
            H.AppendText(VertexChannels::Position);
            H.AppendText(VertexChannels::Pixel);
            H.AppendText(VertexInputs);
            H.AppendText(InstanceInterpolant);
            H.AppendText(RigidHistory);
            H.AppendText(FixedHistory);
            H.AppendText(TileHistory);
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

// Exact key over lowered operations, not names, GUIDs or bound values.
// Resource names are significant because a view supplies them by name.
std::string ProgramKey(const FMaterialSurfaceProgram& Program)
{
    std::string Key;
    const auto Add=[&](std::string_view Text)
    {
        Key += std::to_string(Text.size()) + ":";
        Key += Text;
    };
    Add(Program.Body);
    Add(Program.Silhouette.WorldPositionOffset);
    Add(Program.Silhouette.Coverage);
    Add(std::to_string(std::bit_cast<std::uint32_t>(Program.Silhouette.MaxDisplacement)));
    Add(std::to_string(Program.TextureCount));
    Add(MaterialVaryingKey(Program));
    for (const auto& Field : Program.Bindings)
        if (Field.IsGraphResource())
        {
            Add(Field.Name);
            Add(std::to_string(static_cast<unsigned>(Field.Type)));
            Add(std::to_string(Field.Index));
        }
    return Key;
}

FMaterialAsset MakeMaster(bool Resolve, const FMaterialSurfaceProgram& Program)
{
    const auto Inputs=Program.Inputs();
    FMaterialSilhouettes Silhouettes;
    Silhouettes.Add(Program.Silhouette);
    FMaterialAsset Asset;
    Asset.Name = Pass.GetName();
    Asset.Domain = "GPUDriven";
    Asset.ShadingModel = PolicyModel.GetName();
    Asset.BlendMode = EMaterialBlendModeType::Opaque;
    Asset.bTwoSided = true;
    for (std::size_t I = 0; I < 3 * Factories.size(); ++I)
        // The position-only permutation is shared by every material.
        if (!Inputs.InstanceWord || I % Factories.size() == 0 || I / Factories.size() == 1)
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
    FMaterialVertexUsage VertexUsage;
    VertexUsage.Include(Program);
    std::string Library;
    if (Inputs.InstanceWord)
    {
        Library += FRigidInstanceWord::Shader;
        Library += R"glsl(
#define MAHO_INSTANCE_WORD
uint mahoInstanceWord;
uint GetInstanceWord() { return mahoInstanceWord; }
)glsl";
        if (Program.Silhouette.Inputs().InstanceWord) Library += "#define MAHO_INSTANCE_COVERAGE\n";
    }
    Library += Silhouettes.Glsl(Inputs,VertexUsage.Glsl());
    if (Program.Silhouette.Coverage.find("OrderedCoverage") != std::string::npos)
        Library += "\n#define MAHO_ORDERED_HISTORY\n";
    Library += "\nvoid loadMaterialInputs(uint row) {\n";
    for (std::uint32_t I=0; I<Inputs.Values; ++I)
    {
        const auto Id = std::to_string(I);
        Asset.Params.push_back({.Name="Value"+Id, .Type=EMaterialParamType::Float4, .UiGroup={}});
        Library += "    mahoValue["+Id+"] = PARAM_FOR_Value"+Id+"(row);\n";
    }
    for (std::uint32_t I=0; I<Inputs.Textures; ++I)
    {
        const auto Id = std::to_string(I);
        Library += "    mahoTexture["+Id+"] = PARAM_FOR_Sample"+Id+"(row) & "
            + std::to_string(FMaterialTextureRef::KSlotMask)+"u;\n";
        Asset.Params.push_back({.Name="Sample"+std::to_string(I), .Type=EMaterialParamType::Texture2D, .UiGroup={}});
    }
    Library += "}\n";
    if (!Silhouettes.Programs.empty())
    {
        Asset.Params.push_back({.Name="SilhouetteId", .Type=EMaterialParamType::Int, .UiGroup={}});
        Library += R"glsl(
vec3 surfacePosition(uint row, vec3 world, vec2 uv0, float time) {
    return materialPosition(uint(PARAM_FOR_SilhouetteId(row)),world,uv0,time);
}
#define surfaceOpacity(row,a,uv0,t) materialOpacity(uint(PARAM_FOR_SilhouetteId(row)),a,uv0,t)
)glsl";
    }
    else Library += "\n#define surfacePosition(r,p,uv,t) (p)\n#define surfaceOpacity(r,a,uv,t) (a)\n";
    Asset.SetCodeBlock("Silhouette", std::move(Library));
    if (Inputs.OpticalOpacity)
        Asset.SetCodeBlock("OpticalOpacity", R"glsl(
#define MAHO_OPTICAL_OPACITY
float mahoOpticalOpacity = 1.0;
void SetOpticalOpacity(float value) { mahoOpticalOpacity = clamp(value, 0.0, 1.0); }
)glsl");
    if (!Program.Body.empty())
    {
        Asset.SetCodeBlock("SurfaceBody", Program.Body);
        std::string Dispatch = "    float originalCoverage = surf.Opacity;\n"
            "    evaluateProgram(mp, uv, dx, dy, MahoCustomData(mp.InstanceId,0u), "
            "MahoCustomData(mp.InstanceId,1u), surf, ao);\n    surf.Opacity = originalCoverage;\n";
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
    AppendMaterialVaryings(Asset,Program);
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
        if (!LandscapeDetail::ValidPaint(Surface)) return false;
        if (!Surface.Material.IsValid() || !Seen.insert(Surface.Material).second || !Surface.Color.IsFinite()
            || !(Surface.Color.W >= 0 && Surface.Color.W <= 1)
            || !Surface.Custom0.IsFinite() || !Surface.Custom1.IsFinite()
            || !(Surface.Roughness >= 0 && Surface.Roughness <= 1 && Surface.Metallic >= 0 && Surface.Metallic <= 1)
            || Surface.Blend > ESurfaceBlend::Translucent
            || !Surface.UVScaleOffset.IsFinite() || !(Surface.AlphaCutoff >= 0 && Surface.AlphaCutoff <= 1)
            || !std::ranges::all_of(Surface.Emission, [](float V) { return V >= 0 && V <= 65504; })
            || !std::ranges::all_of(Surface.ShadowTint, [](float V) { return V >= 0 && V <= 1; })
            || !ValidImage(Surface.ORM) || !ValidImage(Surface.EmissionMap)
            || !ValidImage(Surface.Albedo) || !ValidImage(Surface.NormalMap)
            || (Surface.Blend == ESurfaceBlend::Opaque && !Surface.Program.Silhouette.Coverage.empty())) return false;
        if (Surface.Samples.size() != Surface.Program.TextureCount
            || Surface.Values.size() != Surface.Program.Inputs().Values) return false;
        for (const auto& Value : Surface.Values)
            if (!std::ranges::all_of(Value, [](float V){ return std::isfinite(V); })) return false;
        for (std::size_t I=0; I<Surface.Samples.size(); ++I)
            if (!ValidImage(Surface.Samples[I])
                || Surface.Samples[I].Texture.IsValid() != (I < Surface.Program.TextureCount)) return false;
    }
    return true;
}
} // namespace

bool FPrograms::Initialize(const FRenderContext& Context, std::span<const FSurface> Surfaces, std::string& Error,
                          const Translucency::FPass* TranslucentPass, bool Resolve, bool Velocity,
                           MaterialLighting::FModels Models)
{
    if (Material || !Context.Material || !Context.Material->IsGpuReady() || !Context.Caps
        || !ValidSurfaces(Surfaces)) return false;
    Attributes = MaterialLighting::PayloadCount(Models);
    if (Attributes > FGBuffer::MaxAttributes - static_cast<unsigned>(Velocity))
    {
        Error = "Invalid model name, expression, or GBuffer attribute count";
        return false;
    }
    Signature = MaterialLighting::Signature(Models);
    if (TranslucentPass && (!TranslucentPass->Shader || !TranslucentPass->ColorTargets
        || TranslucentPass->ColorTargets > KMaxRHIColorAttachments)) return false;
    std::uint64_t MinBytes=0;
    for (const auto& Surface : Surfaces)
    {
        const auto Usage=Surface.Program.Inputs();
        MinBytes+=16ull*Usage.Values+4ull*Usage.Textures;
        if (MinBytes>Context.Caps->Raw.MaxStorageBufferRange)
        {
            Error="Material parameters exceed the storage buffer budget for this device";
            return false;
        }
    }
    bVelocity = Velocity;
    BlendPass = TranslucentPass;
    Material = Context.Material;
    // The feature owns the one rollback path, including partial registration.
    if (!Register(Surfaces, Error, Resolve, Models)) return false;
    if (Resolve)
    {
        FMaterialSilhouettes Table;
        std::vector<FVisibilityMaterialRow> Selection;
        Selection.reserve(Rows.size());
        std::vector<std::vector<std::uint32_t>> Slots(Rows.size());
        for (std::size_t I = 0; I < Rows.size(); ++I)
        {
            const auto& S = Surfaces[I];
            const auto Id = S.Blend == ESurfaceBlend::Opaque && !S.Program.Silhouette.Empty()
                ? Table.Add(S.Program.Silhouette) : 0u;
            const auto Inputs = S.Program.Silhouette.Inputs();
            if (Id)
                for (std::uint32_t J=0; J<Inputs.Textures; ++J) Slots[I].push_back(S.Samples[J].BindlessIndex);
            Selection.push_back({Rows[I], Id, Slots[I],
                std::span(S.Values).first(Id ? Inputs.Values : 0),
                S.Blend == ESurfaceBlend::Opaque ? Compiled[RowPrograms[I]].ResolveIndex : UINT32_MAX});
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

bool FPrograms::Register(std::span<const FSurface> Surfaces, std::string& Error, bool Resolve, MaterialLighting::FModels Models)
{
    // Deterministic source irrespective of scene ordering. Material slots
    // and parameter values do not contribute to permutation cardinality.
    MaterialLighting::FIndex Index;
    if (!MaterialLighting::Validate(Models,&Index))
    {
        Error = "Invalid or duplicate surface model declaration";
        return false;
    }
    const auto ModelIndex = [&](const FSurface& Surface) -> std::uint32_t
    {
        if (const auto* Builtin = std::get_if<ESurfaceModel>(&Surface.Model))
            return *Builtin <= ESurfaceModel::WaterOptical ? static_cast<std::uint32_t>(*Builtin) : UINT32_MAX;
        if (const auto* Name = std::get_if<std::string>(&Surface.Model))
            if (const auto It = Index.find(*Name); It != Index.end()) return It->second;
        return UINT32_MAX;
    };
    std::unordered_map<std::string,std::uint32_t> Ids;
    std::vector<const FMaterialSurfaceProgram*> Sources;
    RowPrograms.reserve(Surfaces.size());
    for (const auto& S : Surfaces)
    {
        const auto Inputs = S.Program.Inputs();
        if (Inputs.OpticalOpacity && (S.Blend != ESurfaceBlend::Translucent || !BlendPass))
        {
            Error = "SetOpticalOpacity requires a translucent material and pass at surface "
                + std::to_string(&S - Surfaces.data()) + " " + S.Program.Name;
            return false;
        }
        if (Inputs.Payloads > Attributes || ModelIndex(S) == UINT32_MAX)
        {
            Error = "Undeclared model or payload at surface " + std::to_string(&S - Surfaces.data());
            return false;
        }
        if (!S.Program.IsValid())
        {
            Error = "Surface expression violates coverage, derivative or pass independence at material "
                + std::to_string(&S - Surfaces.data());
            return false;
        }
        const auto [It, New] = Ids.try_emplace(ProgramKey(S.Program),static_cast<std::uint32_t>(Sources.size()));
        if (New)
        {
            Sources.push_back(&S.Program);
            Compiled.emplace_back();
        }
        const auto Id=It->second;
        RowPrograms.push_back(Id);
        auto& P=Compiled[Id];
        P.InstanceWord = Inputs.InstanceWord;
        P.Opaque |= S.Blend==ESurfaceBlend::Opaque;
        P.Masked |= S.Blend==ESurfaceBlend::Masked;
        P.Blended |= S.Blend==ESurfaceBlend::Translucent;
        P.Displaced |= S.Blend==ESurfaceBlend::Opaque && !S.Program.Silhouette.WorldPositionOffset.empty();
        bOpaqueWPO |= P.Displaced;
        // The position-only shader reads no surface parameters. Compile
        // just one per vertex factory, even for thousands of pixel programs.
        if (PositionProgram==UINT32_MAX && P.Opaque && !P.Displaced)
        {
            PositionProgram=Id;
            P.Position=true;
        }
    }
    const bool Masked=std::ranges::any_of(Compiled,&FCompiled::Masked);
    const auto Count = Factories.size() * ((Masked || bOpaqueWPO) ? 3u : 2u);
    for (std::size_t I = 0; I < Count; ++I)
    {
        if (!Material->RegisterVertexFactory(FactoryAt(I))) return false;
        ++RegisteredFactories;
    }
    RegisteredShading = Material->RegisterShadingModel(&PolicyModel);
    if (!RegisteredShading) return false;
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
    for (std::size_t Id=0; Id<Compiled.size(); ++Id)
    {
        auto& P=Compiled[Id];
        const auto& Program=*Sources[Id];
        auto Asset=MakeMaster(Resolve && P.Opaque,Program);
        // Resolve access once per lowered program. One sample can feed both
        // position and coverage, even with sparse, unnamed legacy slots.
        using E = ESurfaceOutput;
        bool PositionUV = false;
        P.TextureStages.resize(Program.TextureCount);
        for (const auto Stage : {E::Position, E::Coverage, E::Surface})
        {
            if ((Stage == E::Position && Program.Silhouette.WorldPositionOffset.empty())
                || (Stage == E::Coverage && Program.Silhouette.Coverage.empty())
                || (Stage == E::Surface && (!Program.TextureCount || Program.Body.empty()))) continue;
            const auto Requested = static_cast<E>(unsigned(Program.Outputs) & unsigned(Stage));
            const auto Use = GetMaterialSurfaceDependencies(Program, Requested);
            if (!Use || Use->Textures.size() > P.TextureStages.size())
            {
                Error = "Invalid surface stage dependencies for " + Program.Name;
                return false;
            }
            if (Stage == E::Position) PositionUV = Use->BaseUV;
            for (std::size_t I=0; I<Use->Textures.size(); ++I)
                if (Use->Textures[I]) P.TextureStages[I] = P.TextureStages[I] | Stage;
        }
        if (P.Displaced && !P.InstanceWord)
        {
            // Opaque depth only evaluates WPO. UV0 used by the colour or
            // coverage program does not imply a vertex input for this pass.
            if (!PositionUV)
            {
                if (!SkinChannelLayout)
                {
                    auto Layout = std::make_unique<FMaterialPassBindingLayout>(
                        DisplacedDepth.GetBindingLayout(Asset,SkinChannels,true));
                    if (!Layout->IsValid(true) || !Material->RegisterVertexFactory(&SkinChannels)) return false;
                    SkinChannelLayout=std::move(Layout);
                }
                P.SkinChannelsOnly=true;
                Asset.UsageTags.emplace_back(SkinChannels.GetUsageTag());
            }
        }
        if (!AppendMaterialResources(Asset,Program))
        {
            Error="Invalid material graph resource declaration for "+Program.Name;
            return false;
        }
        if (!Models.empty()) Asset.SetCodeBlock("SurfaceShading", MaterialLighting::Library(Models, MaterialLighting::EStage::Material));
        if (bVelocity) Asset.SetCodeBlock("Velocity","// Stable object motion");
        if (P.Opaque || P.Masked) Asset.UsageTags.emplace_back(Pass.GetName());
        if (P.Position) Asset.UsageTags.emplace_back(DepthPass.GetName());
        if (P.Displaced) Asset.UsageTags.emplace_back(DisplacedDepth.GetName());
        if (P.Masked) Asset.UsageTags.emplace_back(DepthClip.GetName());
        if (P.Blended && BlendPass) Asset.UsageTags.emplace_back(BlendPass->Shader->GetName());
        for (std::size_t I=0; I<Count; ++I)
        {
            auto& Layout = P.Layouts[I];
            const auto* Factory = FactoryAt(I);
            Layout = I < 4 ? Pass.GetBindingLayout(Asset, *Factory, true)
                           : DepthPass.GetBindingLayout(Asset, *Factory, true);
            if (I < 4 && BlendPass)
            {
                // Blended draws use the same indirection as opaque draws, without motion.
                // A valid material layout alone does not guarantee this recorder's ABI.
                auto& Expected = P.BlendedLayouts[I];
                Expected = FMaterialPassBindingLayout::FromParameters<FOpaqueParameters>(*Factory, true, {}, &Asset);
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
                || Fields.size() != ((bVelocity && I < 4) ? 6u : 5u) || Fields[0].Offset != 0
                || Fields[1].Offset != offsetof(FPassParameters, Sun)) return false;
        }
        if (Resolve && P.Opaque)
        {
            P.ResolveIndex=static_cast<std::uint32_t>(ResolveTable.size());
            auto Layout=VisibilityTemplate().GetBindingLayout(Asset,VisibilityFactory(),true);
            if (!Layout.IsValid(true)) { Error="Invalid resolve layout for "+Program.Name; return false; }
            ResolveTable.push_back({{},std::move(Layout)});
        }
        P.Master=Material->RegisterMaterial(Asset,&Diagnostic);
        if (!P.Master.IsValid())
        {
            Error=Program.Name+" "+Diagnostic.Message;
            return false;
        }
    }
    Instances.reserve(Surfaces.size());
    Rows.reserve(Surfaces.size());
    for (const auto& S : Surfaces)
    {
        FMaterialInstanceAsset Instance;
        Instance.Name = "GPUDriven.Surface." + std::to_string(Instances.size());
        auto& P=Compiled[RowPrograms[Instances.size()]];
        Instance.ParentMaterial=P.Master;
        if (!S.Program.Silhouette.Empty())
            Instance.Ints.push_back({"SilhouetteId", 1});
        for (std::size_t I=0; I<S.Values.size(); ++I)
        {
            const auto& V = S.Values[I];
            Instance.Vectors.push_back({"Value"+std::to_string(I), {V[0],V[1],V[2],V[3]}});
        }
        for (std::uint32_t I=0; I<S.Program.TextureCount; ++I)
            Instance.Textures.push_back({"Sample"+std::to_string(I), {}, FMaterialTextureRef::Make(S.Samples[I].BindlessIndex).Packed});
        if (!S.Program.Body.empty())
        {
            Instance.CustomData0 = S.Custom0;
            Instance.CustomData1 = S.Custom1;
        }
        Instance.Vectors.push_back({"BaseColor", S.Color});
        Instance.Vectors.push_back({"UVScaleOffset", S.UVScaleOffset});
        const auto Model = ModelIndex(S);
        Instance.Vectors.push_back({"EmissionModel", {S.Emission[0], S.Emission[1], S.Emission[2], float(Model)}});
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
        if (!S.Program.Body.empty()) Authored.emplace(S.Material, FAuthored{
            Handle, S.Program.Silhouette.Inputs().Values, static_cast<std::uint32_t>(S.Values.size()), &S.Program});
        if (!P.Instance.IsValid()) P.Instance=Handle;
        if (P.ResolveIndex!=UINT32_MAX && S.Blend==ESurfaceBlend::Opaque)
            ResolveTable[P.ResolveIndex].Instance=Handle;
        const auto Row = Material->GetInstanceIndex(Handle,P.Master);
        if (Row == KMaterialInvalidSlot) return false;
        Rows.push_back(Row);
    }
    return true;
}

bool FPrograms::SetSurfaceData(FAssetGuid Id, FVec4 Custom0, FVec4 Custom1)
{
    if (!Material || !Custom0.IsFinite() || !Custom1.IsFinite()) return false;
    const auto It = Authored.find(Id);
    return It != Authored.end() && Material->SetInstanceCustomData(It->second.Instance, Custom0, Custom1, {}, {});
}

bool FPrograms::SetSurfaceValue(FAssetGuid Id, std::string_view Name, FVec4 Value)
{
    const auto It = Authored.find(Id);
    if (It == Authored.end()) return false;
    const auto* Field = It->second.Definition->Find(Name);
    return Field && Field->IsEditable() && SetSurfaceValue(Id, Field->Index, Value);
}

bool FPrograms::SetSurfaceValue(FAssetGuid Id, std::uint32_t Index, FVec4 Value)
{
    if (!Material || !Value.IsFinite()) return false;
    const auto It = Authored.find(Id);
    if (It == Authored.end() || Index < It->second.FirstEditable || Index >= It->second.Count) return false;
    return Material->SetInstanceVector(It->second.Instance, "Value"+std::to_string(Index), Value);
}

EMaterialPermutationState FPrograms::GetState(FMaterialCompileDiagnostic* Diagnostic) const
{
    using E = EMaterialPermutationState;
    if (Diagnostic) *Diagnostic = {};
    if (!Material || Instances.empty()) return E::Unavailable;
    E Result = E::Ready;
    // Examine one representative per executable, including all relevant
    // vertex factories. A failed job takes precedence over pending siblings.
    for (const auto& P : Compiled)
    {
        const auto Check=[&](const IMaterialVertexFactory& VF, const IMaterialPassTemplate& Shader)
        {
            if (Result==E::Failed || Result==E::Unavailable) return;
            const auto Current=Material->GetPermutationState(P.Instance,VF.GetName(),Shader.GetName(),Diagnostic);
            if (Current!=E::Ready) Result=Current;
        };
        for (std::size_t I=0; I<Factories.size(); ++I)
        {
            if (P.Position) Check(*DepthFactories<false>[I],DepthPass);
            if (P.InstanceWord && I != 0) continue;
            if (P.Opaque || P.Masked) Check(*Factories[I],Pass);
            if (P.Displaced) Check(I==1 && P.SkinChannelsOnly ? static_cast<const IMaterialVertexFactory&>(SkinChannels)
                : *DepthFactories<true>[I],DisplacedDepth);
            if (P.Masked) Check(*DepthFactories<true>[I],DepthClip);
            if (P.Blended && RegisteredTranslucent) Check(*Factories[I],*BlendPass->Shader);
        }
        if (P.ResolveIndex!=UINT32_MAX) Check(VisibilityFactory(),VisibilityTemplate());
    }
    return Result;
}

FRHIPipelineHandle FPrograms::Pipeline(std::uint32_t Program, EGeometry Geometry, const FRHIRenderTargetLayout& Targets,
                                       ERHICompareOp Compare, EDepthPath Path, bool Translucent) const
{
    const auto Index = static_cast<std::size_t>(Geometry);
    const bool Depth = !Targets.ColorAttachmentCount;
    if (!Material || Instances.empty() || Index >= Factories.size() || !Targets.IsValid()
        || (Translucent && (!RegisteredTranslucent || Targets.ColorAttachmentCount != BlendPass->ColorTargets))
        || (!Depth && !Translucent && Targets.ColorAttachmentCount != (bVelocity ? 4u : 3u) + Attributes) || Targets.DepthFormat == ERHIFormat::Unknown) return {};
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
    if (Depth && Path==EDepthPath::Position) Program=PositionProgram;
    if (Program>=Compiled.size()) return {};
    const auto Name = Depth && SkinWithoutUV(Program,Geometry,Path) ? SkinChannels.GetName() : Inputs[Index]->GetName();
    return Material->GetGraphicsPipeline(Compiled[Program].Instance, Name,
        Depth ? DepthName : Translucent ? BlendPass->Shader->GetName() : Pass.GetName(),
        Target, EMaterialPipelinePolicy::Exact);
}

bool FPrograms::Release(const FRenderContext& Context) noexcept
{
    if (!Material) return true;
    if (Context.Material != Material) return false;
    Authored.clear();
    // Commit each release before moving to the next ownership layer. A
    // rejected operation leaves its handle and dependencies intact for a
    // second detach. No callbacks into a removed template are permitted.
    try
    {
        while (!Instances.empty())
        {
            if (!Material->DestroyInstance(Instances.back())) return false;
            Instances.pop_back();
        }
        while (!Compiled.empty())
        {
            auto& P=Compiled.back();
            if (P.Master.IsValid() && !Material->UnregisterMaterial(P.Master)) return false;
            Compiled.pop_back();
        }
        const auto RemovePass=[&](bool& Registered, const IMaterialPassTemplate& Shader)
        {
            if (Registered && !Material->UnregisterPassTemplate(Shader.GetName())) return false;
            Registered=false;
            return true;
        };
        if (!RemovePass(RegisteredResolve,VisibilityTemplate())) return false;
        if (RegisteredPulling && !Material->UnregisterVertexFactory(VisibilityFactory().GetName())) return false;
        RegisteredPulling=false;
        if (RegisteredTranslucent && !RemovePass(RegisteredTranslucent,*BlendPass->Shader)) return false;
        if (!RemovePass(RegisteredDisplaced,DisplacedDepth) || !RemovePass(RegisteredDepthClip,DepthClip)
            || !RemovePass(RegisteredDepth,DepthPass) || !RemovePass(RegisteredPass,Pass)) return false;
        if (RegisteredShading && !Material->UnregisterShadingModel(PolicyModel.GetName())) return false;
        RegisteredShading=false;
        if (SkinChannelLayout && !Material->UnregisterVertexFactory(SkinChannels.GetName())) return false;
        SkinChannelLayout.reset();
        while (RegisteredFactories)
        {
            if (!Material->UnregisterVertexFactory(FactoryAt(RegisteredFactories-1)->GetName())) return false;
            --RegisteredFactories;
        }
    }
    catch (...) { return false; }
    OnDeviceFault();
    return true;
}

void FPrograms::OnDeviceFault() noexcept
{
    Raster.reset();
    bOpaqueWPO = false;
    Instances.clear();
    Authored.clear();
    Rows.clear();
    RegisteredFactories = 0;
    SkinChannelLayout.reset();
    RegisteredShading = RegisteredResolve = RegisteredPulling = false;
    RegisteredPass = RegisteredTranslucent = RegisteredDepth = RegisteredDepthClip = RegisteredDisplaced = false;
    Compiled.clear();
    RowPrograms.clear();
    ResolveTable.clear();
    PositionProgram=UINT32_MAX;
    BlendPass = nullptr;
    Material = nullptr;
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
