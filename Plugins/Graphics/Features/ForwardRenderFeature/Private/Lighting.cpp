// Copyright (c) 2026 Maho Engine contributors.
// GGX lighting adapted from Samples/GraphicsPC/Forward3D.
#include <ForwardRenderFeature/ForwardRenderFeature.h>

#include "Scene.h"
#include <Material/VertexFactories/Varyings.h>
#include <bit>

namespace Maho::Forward
{
bool FAtlasMaps::Bind(const FRenderFrameContext& Context, std::span<const FObject> Objects,
                      FRDGBufferHandle Tangents, FParameters& Out)
{
    static_assert(sizeof(FAtlasRegion)==32 && offsetof(FAtlasRegion,UVScaleOffset)==16);
    if (!Context.Blackboard || !Context.Caps || !Tangents.IsValid()) return false;
    const auto* Atlas = Context.Blackboard->Find<FMaterialAtlas>();
    if (!Atlas || Atlas->Regions.empty() || Atlas->Regions.size()>32768u
        || Atlas->Regions.size_bytes()>Context.Caps->Raw.MaxStorageBufferRange) return false;
    const auto& Graph = Context.Builder;
    const auto Ref = Graph.GetTextureDesc(Atlas->Albedo);
    if (!Ref || !Ref->Width || !Ref->Height || !Ref->MipLevels
        || Ref->MipLevels>static_cast<unsigned>(std::bit_width(std::min(Ref->Width,Ref->Height)))
        || std::max(Ref->Width,Ref->Height)>Context.Caps->Raw.MaxTextureDimension2D) return false;
    const auto Valid = [&](FRDGTextureHandle T, bool Color)
    {
        const auto D = Graph.GetTextureDesc(T);
        return D && D->Width==Ref->Width && D->Height==Ref->Height && D->MipLevels==Ref->MipLevels
            && D->Dimension==ERHITextureDimension::Texture2D && D->ArrayLayers==1 && D->Depth==1
            && D->SampleCount==ERHISampleCount::Count1 && D->HasValidUsage()
            && HasFlag(D->Usage,ERHITextureUsage::Sampled)
            && ((Color && D->Format==ERHIFormat::R8G8B8A8_SRGB)
                || D->Format==ERHIFormat::R8G8B8A8_UNorm || D->Format==ERHIFormat::R16G16B16A16_SFloat);
    };
    if (!Valid(Atlas->Albedo,true) || !Valid(Atlas->ORM,false)
        || !Valid(Atlas->Normal,false) || !Valid(Atlas->Emission,true)) return false;
    const auto Mask = (1u<<(Ref->MipLevels-1u))-1u;
    if ((Ref->Width|Ref->Height)&Mask) return false;
    for (const auto& R : Atlas->Regions)
        if (!R.Width || !R.Height || R.Width>Ref->Width || R.Height>Ref->Height
            || R.X>Ref->Width-R.Width || R.Y>Ref->Height-R.Height
            || ((R.X|R.Y|R.Width|R.Height)&Mask) || !Detail::Finite(R.UVScaleOffset)) return false;
    for (const auto& O : Objects) if (O.AtlasRegion>=Atlas->Regions.size()) return false;
    const auto Regions = Detail::Upload(Context.Builder,Atlas->Regions,ERHIBufferUsage::Storage,"Forward.Regions");
    if (!Regions.IsValid()) return false;
    Out = {Tangents, Regions, Atlas->Albedo, Atlas->ORM, Atlas->Normal, Atlas->Emission};
    return true;
}
} // namespace Maho::Forward

namespace Maho::Forward::Detail
{
bool ValidTextures(const FRenderFrameContext& Context, const FMaterialTextures& T, FSurfaceLayout L)
{
    if (!Context.Caps || !Context.Blackboard || !L.TextureCount || L.TextureCount!=T.Images.size()) return false;
    const auto* Atlas = Context.Blackboard->Find<FMaterialAtlas>();
    for (std::size_t I=0; I<T.Images.size(); ++I)
    {
        const auto D = Context.Builder.GetTextureDesc(T.Images[I]);
        if (!D || !D->Width || !D->Height || !D->MipLevels
            || std::max(D->Width,D->Height)>Context.Caps->Raw.MaxTextureDimension2D
            || D->Dimension!=ERHITextureDimension::Texture2D || D->ArrayLayers!=1 || D->Depth!=1
            || D->SampleCount!=ERHISampleCount::Count1 || !D->HasValidUsage()
            || !HasFlag(D->Usage,ERHITextureUsage::Sampled)
            || (D->Format!=ERHIFormat::R8G8B8A8_SRGB && D->Format!=ERHIFormat::R8G8B8A8_UNorm
                && D->Format!=ERHIFormat::R16G16B16A16_SFloat)) return false;
        if (L.Atlas)
        {
            if (!Atlas) return false;
            const auto Base = Context.Builder.GetTextureDesc(Atlas->Albedo);
            if (!Base || Base->Width!=D->Width || Base->Height!=D->Height || Base->MipLevels!=D->MipLevels) return false;
        }
    }
    return true;
}

namespace
{
// Only a row index is flat-interpolated. Reuse the object storage buffer
// in the fragment stage and pack pairs of extra UVs per interpolator.
constexpr char ChannelInterpolants[] = R"glsl(
#ifdef FORWARD_ATLAS
#define MAHO_FIRST_CHANNEL 8
#else
#define MAHO_FIRST_CHANNEL 5
#endif
vec4 objectData(uint i) {
    return uintBitsToFloat(uvec4(ForwardObjects[i],ForwardObjects[i+1u],ForwardObjects[i+2u],ForwardObjects[i+3u]));
}
)glsl";
constexpr char ChannelVertex[] = R"glsl(
#ifdef FORWARD_CHANNELS
#define VF_CHANNEL_BUFFER ForwardChannels
uint VFChannelStart() { return 0u; }
bool VFChannelPresent() { return true; }
)glsl"
#include <Material/VertexFactories/ChannelRead.inl>
R"glsl(
#else
vec2 VFReadUV(uint vertex, uint channel, vec2 uv0) { return channel == 0u ? uv0 : vec2(0); }
vec4 VFReadColor(uint vertex, uint channel) { return vec4(1); }
vec4 VFReadData(uint vertex, uint channel) { return vec4(0); }
#endif
)glsl";

std::string ProgramHeader(std::span<const FMaterialSurfaceProgram> Programs, FSurfaceLayout L)
{
    std::string Source = "#version 450\n";
    if (L.Atlas) Source += "#define FORWARD_ATLAS\n";
    if (L.Masked) Source += "#define FORWARD_MASKED\n";
    if (L.VertexChannels) Source += "#define FORWARD_CHANNELS\n";
    Source += "#include <Maho/Parameters.glsl>\n";
    FMaterialSilhouettes Table;
    FMaterialInputUsage Use{};
    std::string Cases;
    for (std::size_t I=0; I<Programs.size(); ++I)
    {
        Use.Include(Programs[I].Inputs());
        const auto Id = Table.Add(Programs[I].Silhouette);
        if (Id == UINT32_MAX) return {};
        if (Id) Cases += "    case " + std::to_string(I+1) + "u: return " + std::to_string(Id) + "u;\n";
    }
    if (Use.Textures)
    {
        // Tile coordinates are read from the object before both displacement
        // and coverage. Explicit LOD must obey the same half-texel guard.
        Source += R"glsl(
vec4 mahoRegion;
vec4 forwardLevel(uint slot, vec2 uv, float lod) {
#ifdef FORWARD_ATLAS
    lod = clamp(lod,0.0,float(textureQueryLevels(ForwardBase)-1));
    vec2 inset = vec2(0.5*exp2(ceil(lod)));
    vec2 pixel = mahoRegion.xy + clamp(uv*mahoRegion.zw,inset,mahoRegion.zw-inset);
    uv = pixel/vec2(textureSize(ForwardBase,0));
#endif
    switch(slot) {
)glsl";
        for (unsigned I=0; I<Use.Textures; ++I)
        {
            const auto Id = std::to_string(I);
            Source += "    case "+Id+"u: return textureLod(ForwardExtra"+Id+",uv,lod);\n";
        }
        Source += R"glsl(
    default: return vec4(0);
    }
}
#define MAHO_SAMPLE_LEVEL(slot,coord,lod) forwardLevel(slot,coord,lod)
#define MAHO_SAMPLE_GRAD(slot,coord,gx,gy) forwardGrad(slot,coord,gx,gy)
)glsl";
    }
    FMaterialVertexUsage VertexUsage;
    VertexUsage.Include(Table);
    for (const auto& Program : Programs) VertexUsage.Include(Program);
    if (!VertexUsage.IsValid()) return {};
    Source += Table.Glsl(Use,VertexUsage.Glsl());
    Source += "\n#define FORWARD_INPUT_STRIDE " + std::to_string(4*Use.Values + unsigned(L.Masked)) + "u\n";
    Source += R"glsl(
void loadForwardInputs(uint row) {
#if MAHO_MATERIAL_TEXTURES
    for (uint i=0u; i<MAHO_MATERIAL_TEXTURES; ++i) mahoTexture[i]=i;
#ifdef FORWARD_ATLAS
    uint index=((ForwardObjects[row*28u+19u]>>16u)&32767u)*8u;
    mahoRegion = vec4(ForwardRegions[index],ForwardRegions[index+1u],ForwardRegions[index+2u],ForwardRegions[index+3u]);
#endif
#endif
#if MAHO_MATERIAL_VALUES
    uint first = row*FORWARD_INPUT_STRIDE;
#ifdef FORWARD_MASKED
    ++first;
#endif
    for (uint j=0u; j<MAHO_MATERIAL_VALUES; ++j) {
        uint i=first+4u*j;
        mahoValue[j]=uintBitsToFloat(uvec4(ForwardCutoffs[i],ForwardCutoffs[i+1u],ForwardCutoffs[i+2u],ForwardCutoffs[i+3u]));
    }
#endif
}
)glsl";
    if (!Cases.empty())
        Source += std::string("#define FORWARD_SILHOUETTES\n")
            + "uint silhouetteId(uint program) { switch(program & 65535u) {\n" + Cases
            + "    default: return 0u;\n} }\n";
    return Source;
}
} // namespace

std::string VertexProgram(const char* Instance, std::span<const FMaterialSurfaceProgram> Programs, FSurfaceLayout L)
{
    return ProgramHeader(Programs,L) + "\n#define MAHO_DIRECTION out\n#define MAHO_EVALUATE_VERTEX\n"
        + VertexChannels::VaryingLibrary(Programs,true) + ChannelInterpolants
        + VertexChannels::Interpolants + ChannelVertex + VertexChannels::Vertex + R"glsl(
#ifdef FORWARD_ATLAS
layout(location=4) in vec4 LocalTangent;
layout(location=5) out vec4 WorldTangent;
layout(location=6) flat out vec4 Tile;
layout(location=7) flat out vec4 UVTransform;
#endif
layout(location=0) in vec3 Position;
layout(location=1) in vec3 Normal;
layout(location=2) in vec3 Irradiance;
layout(location=3) in vec2 UV0;
layout(location=0) out vec3 World;
layout(location=1) out vec3 N;
layout(location=2) out vec3 Baked;
layout(location=3) out vec2 UV;
layout(location=4) flat out uint ObjectRow;
vec3 rotateBy(vec3 p, vec4 q) { return p + 2.0 * cross(q.xyz, cross(q.xyz, p) + q.w * p); }
)glsl" + Instance + R"glsl(
void main() {
    uint row = instanceRow();
    loadForwardInputs(row);
    uint base = row*28u;
    ObjectRow = row;
    mahoVertexInputs(uint(gl_VertexIndex),UV0);
    UV = UV0;
    uint SurfaceId = ForwardObjects[base+19u];
    vec4 transform = objectData(base), rotation = objectData(base+4u);
    World = transform.xyz + rotateBy(Position*transform.w, rotation);
#ifdef FORWARD_SILHOUETTES
    if ((ForwardObjects[base+18u]&2u)!=0u)
        World = materialPosition(silhouetteId(SurfaceId),World,UV0,Params.SunRadianceTime.w);
#endif
    N = rotateBy(Normal, rotation);
#ifdef MAHO_VARYING_PACKS
    mahoEvaluateVertex(SurfaceId&65535u,World,N,UV,Params.SunRadianceTime.w,mahoPassVarying);
#endif
#ifdef FORWARD_ATLAS
    WorldTangent = vec4(rotateBy(LocalTangent.xyz, rotation), LocalTangent.w);
    uint i = ((SurfaceId>>16u)&32767u)*8u;
    Tile = vec4(ForwardRegions[i],ForwardRegions[i+1u],ForwardRegions[i+2u],ForwardRegions[i+3u]);
    UVTransform = uintBitsToFloat(uvec4(ForwardRegions[i+4u],ForwardRegions[i+5u],ForwardRegions[i+6u],ForwardRegions[i+7u]));
#endif
    Baked = Irradiance;
    gl_Position = Params.ViewProjection * vec4(World, 1.0);
}
)glsl";
}

std::string FragmentProgram(const char* Lights, const char* GI, const char* Shadow,
                            std::span<const FMaterialSurfaceProgram> Programs, FSurfaceLayout L,
                            MaterialLighting::FModels Models)
{
    if (!MaterialLighting::Validate(Models)) return {};
    std::string Library{MaterialSurfaceABI}, Dispatch;
    if (!Models.empty()) Library += MaterialLighting::Library(Models, MaterialLighting::EStage::Material);
    if (L.Atlas || L.Masked) Library += MaterialCoverage;
    if (L.Atlas)
    {
        Library += MaterialSurfaceMaps;
        Library += R"glsl(
layout(location=5) in vec4 WorldTangent;
layout(location=6) flat in vec4 Tile;
layout(location=7) flat in vec4 UVTransform;
)glsl";
        // The tile must align at every mip. Compute LOD before the clamp
        // from transformed gradients in local texels. At integer LOD, the
        // last safe tap is half a texel inside the edge. At fractional LOD
        // use the footprint of the coarser of the two contributing levels.
        Library += R"glsl(
vec3 tileSample(vec2 uv, vec2 dx, vec2 dy) {
    vec2 tx = dx * Tile.zw, ty = dy * Tile.zw;
    float lod = min(0.5*log2(max(1.0,max(dot(tx,tx),dot(ty,ty)))),float(textureQueryLevels(ForwardBase)-1));
    vec2 inset = vec2(0.5*exp2(ceil(lod)));
    vec2 pixel = Tile.xy + clamp(uv*Tile.zw,inset,Tile.zw-inset);
    return vec3(pixel/vec2(textureSize(ForwardBase,0)),lod);
}
)glsl";
        Dispatch += R"glsl(
    uv = materialUV(UV,UVTransform);
    dx *= UVTransform.xy;
    dy *= UVTransform.xy;
    vec3 tex = tileSample(uv,dx,dy);
    vec2 st = tex.xy;
    float lod = tex.z;
    materialMaps(surf,ao,WorldTangent,textureLod(ForwardBase,st,lod),
        textureLod(ForwardORM,st,lod).rgb,textureLod(ForwardNormal,st,lod).rgb,
        textureLod(ForwardEmission,st,lod).rgb,true,true);
)glsl";
    }
    if (L.TextureCount)
    {
        Library += "vec4 forwardGrad(uint slot, vec2 uv, vec2 dx, vec2 dy) {\n";
        if (L.Atlas) Library += "    vec3 tex = tileSample(uv,dx,dy);\n";
        Library += "    switch(slot) {\n";
        for (unsigned I=0; I<L.TextureCount; ++I)
        {
            const auto Id = std::to_string(I);
            Library += "    case "+Id+"u: return ";
            Library += L.Atlas ? "textureLod(ForwardExtra"+Id+",tex.xy,tex.z);\n"
                               : "textureGrad(ForwardExtra"+Id+",uv,dx,dy);\n";
        }
        Library += "    default: return vec4(0);\n    }\n}\n";
    }
    Dispatch += R"glsl(
#ifdef FORWARD_SILHOUETTES
    surf.Opacity = materialOpacity(silhouetteId(SurfaceId),surf.Opacity,UV,mp.Time);
#endif
#ifdef FORWARD_MASKED
    if (Cutoff >= 0.0 && !materialCovered(surf.Opacity,Cutoff)) discard;
#endif
)glsl";
    if (!Programs.empty())
        Dispatch += "    vec4 custom0 = Custom0, custom1 = Custom1;\n    switch (SurfaceId & 65535u) {\n";
    for (std::size_t I = 0; I < Programs.size(); ++I)
    {
        const auto Id = std::to_string(I+1);
        const auto Name = "Variant" + Id;
        if (Programs[I].Inputs().Payloads > MaterialLighting::PayloadCount(Models)) return {};
        if (Programs[I].Body.empty()) continue;
        AppendMaterialVariant(Library, Name, Programs[I].Body);
        AppendMaterialCase(Dispatch, Id + "u", Name);
    }
    if (!Programs.empty()) Dispatch += "    }\n";
    if (L.Atlas || !Programs.empty()) Dispatch += MaterialFinishSurface;
    return ProgramHeader(Programs,L) + "\n#define MAHO_DIRECTION in\n"
        + VertexChannels::VaryingLibrary(Programs,true) + ChannelInterpolants
        + VertexChannels::Interpolants + VertexChannels::Pixel + R"glsl(
layout(location=0) in vec3 World;
layout(location=1) in vec3 N;
layout(location=2) in vec3 Baked;
layout(location=3) in vec2 UV;
layout(location=4) flat in uint ObjectRow;
layout(location=0) out vec4 Color;

)glsl" + Library + R"glsl(
FMaterialSurfaceOut surf;
vec3 safeUnit(vec3 p) { return p * inversesqrt(max(dot(p,p), 1.e-16)); }
#ifdef MAHO_PROJECT_MODELS
SurfacePoint point;
#endif
vec3 directLight(vec3 n, vec3 v, vec3 l, vec3 radiance) {
#ifdef MAHO_PROJECT_MODELS
    if (MahoSurfaceModel>=8u) return ProjectDirect(point,l,radiance);
#endif
    const float pi = 3.14159265;
    float nv = max(dot(n,v), .0001), nl = max(dot(n,l), 0.0);
    if (nl <= 0.0) return vec3(0);
    vec3 h = safeUnit(v+l);
    float nh = clamp(dot(n,h), 0.0, 1.0), vh = clamp(dot(v,h), 0.0, 1.0);
    float rough = max(surf.Roughness, .06), a = rough * rough;
    float d = nh*nh*(a*a-1.0)+1.0;
    float distribution = a*a/(pi*d*d);
    float k = (rough+1.0)*(rough+1.0)*.125;
    float visibility = .25/((nv*(1.0-k)+k)*(nl*(1.0-k)+k));
    vec3 f0 = mix(vec3(.04), surf.BaseColor, surf.Metallic);
    vec3 f = f0+(1.0-f0)*pow(1.0-vh,5.0);
    vec3 diffuse = (1.0-f)*(1.0-surf.Metallic)*surf.BaseColor/pi;
    return nl*(diffuse+distribution*visibility*f)*radiance;
}
vec3 pointLight(vec3 n, vec3 v, vec4 centre, vec3 radiance) {
    vec3 delta = centre.xyz-World;
    float d2 = dot(delta,delta);
    if (d2 >= centre.w*centre.w || d2 <= 0.0) return vec3(0);
    float falloff = max(1.0 - d2/(centre.w*centre.w), 0.0);
    return directLight(n, v, safeUnit(delta), radiance*(falloff*falloff/(1.0+d2)));
}
)glsl" + Lights + GI + Shadow + R"glsl(
void main() {
    uint row = ObjectRow, base = row*28u;
    loadForwardInputs(row);
    uint SurfaceId = ForwardObjects[base+19u];
    vec4 Custom0 = objectData(base+20u), Custom1 = objectData(base+24u);
    vec4 AlbedoOpacity = objectData(base+8u), EmissionRoughness = objectData(base+12u);
    float Metallic = uintBitsToFloat(ForwardObjects[base+16u]);
#ifdef FORWARD_MASKED
    float Cutoff = uintBitsToFloat(ForwardCutoffs[row*FORWARD_INPUT_STRIDE]);
#endif
    mahoPixelInputs(UV);
    FMaterialPixelParams mp = FMaterialPixelParams(World,N,UV,row,Params.SunRadianceTime.w,
#ifdef FORWARD_ATLAS
        WorldTangent,
#else
        vec4(0),
#endif
        Params.EyeWidth.xyz,gl_FragCoord.xy/vec2(Params.EyeWidth.w,Params.SunHeight.w));
    surf = FMaterialSurfaceOut(AlbedoOpacity.rgb,EmissionRoughness.rgb,safeUnit(N),
                               EmissionRoughness.w, Metallic, AlbedoOpacity.a);
    float ao = 1.0;
#ifdef MAHO_PROJECT_MODELS
    beginSurface(0u);
#endif
    vec2 uv = UV, dx = dFdx(UV), dy = dFdy(UV);
)glsl" + Dispatch + R"glsl(
    vec3 n = safeUnit(surf.Normal), v = safeUnit(Params.EyeWidth.xyz-World);
    float shadow = (ForwardObjects[base+18u]&1u)!=0u
        ? SampleDirectionalShadow(World, n, gl_FragCoord.xy) : 1.0;
    vec3 indirect;
#ifdef MAHO_PROJECT_MODELS
    if (MahoSurfaceModel>=8u) {
        point = SurfacePoint(World,n,v,surf.BaseColor,surf.Roughness,surf.Metallic,
            1./gl_FragCoord.w,MahoSurfaceModel,surf.Emissive,vec3(0.),ao);
        indirect = ProjectIndirect(point,indirectLight(vec3(1.),0.)*ao,vec3(0.));
    } else
#endif
    indirect = indirectLight(surf.BaseColor, surf.Metallic) * ao;
    vec3 sun = directLight(n, v, Params.SunHeight.xyz, Params.SunRadianceTime.xyz);
    vec3 light = surf.Emissive + indirect + sun*shadow + localLights(n,v);
    // Saturate only at the finite limit of the half-float target.
    Color = vec4(min(light, vec3(65504.0)), (SurfaceId>>31u)!=0u ? clamp(surf.Opacity,0.0,1.0) : 1.0);
}
)glsl";
}

FRHIGraphicsPipelineState RasterState(bool Transparent, FSurfaceLayout L) noexcept
{
    static constexpr FRHIVertexBinding Base{0,sizeof(FVertex),false};
    static constexpr FRHIVertexBinding Tangent{1,sizeof(FShaderFloat4),false};
    static constexpr std::array Bindings{Base,Tangent};
    static constexpr std::array Attributes{
        FRHIVertexAttribute{0,0,ERHIVertexFormat::Float3,offsetof(FVertex,Position)},
        FRHIVertexAttribute{1,0,ERHIVertexFormat::Float3,offsetof(FVertex,Normal)},
        FRHIVertexAttribute{2,0,ERHIVertexFormat::Float3,offsetof(FVertex,Baked)},
        FRHIVertexAttribute{3,0,ERHIVertexFormat::Float2,offsetof(FVertex,UV)},
        FRHIVertexAttribute{4,1,ERHIVertexFormat::Float4,0}};
    FRHIGraphicsPipelineState State{};
    State.VertexBindings = std::span(Bindings).first(L.Atlas ? 2u : 1u);
    State.VertexAttributes = std::span(Attributes).first(L.Atlas ? 5u : 4u);
    State.CullMode = ERHICullMode::None;
    State.bDepthTest = true;
    State.bDepthWrite = !Transparent;
    State.DepthCompareOp = ERHICompareOp::Greater;
    if (Transparent) State.ColorBlendModes[0] = ERHIBlendModeType::AlphaBlend;
    State.DebugName = Transparent ? "Forward.Alpha" : "Forward.Opaque";
    return State;
}

bool CreateTargets(const FRenderFrameContext& Context, FRDGRenderTargetBindingSlots& Targets)
{
    const auto Size = Context.TargetExtent;
    if (!Context.Caps || !Size.Width || !Size.Height
        || Size.Width > Context.Caps->Raw.MaxTextureDimension2D || Size.Height > Context.Caps->Raw.MaxTextureDimension2D)
        return false;
    auto& Graph = Context.Builder;
    using U = ERHITextureUsage;
    const auto Color = Graph.CreateTransientTexture({Size.Width, Size.Height, 1, ERHIFormat::R16G16B16A16_SFloat,
        U::ColorAttachment | U::Sampled, "Forward.SceneColor"});
    const auto Depth = Graph.CreateTransientTexture({Size.Width, Size.Height, 1, ERHIFormat::D32_SFloat,
        U::DepthStencilAttachment | U::Sampled, "Forward.Depth"});
    if (!Color.IsValid() || !Depth.IsValid()) return false;
    Targets[0] = {Color, ERHILoadOp::Clear, ERHIStoreOp::Store, {0,0,0,1}};
    Targets.DepthStencil = {Depth, ERHILoadOp::Clear, ERHIStoreOp::Store, 0.f};
    return true;
}
} // namespace Maho::Forward::Detail
