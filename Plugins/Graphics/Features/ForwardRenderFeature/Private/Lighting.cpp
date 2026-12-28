// Copyright (c) 2026 Maho Engine contributors.
// GGX lighting adapted from Samples/GraphicsPC/Forward3D.
#include <ForwardRenderFeature/ForwardRenderFeature.h>

#include "Scene.h"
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
std::string VertexProgram(const char* Instance, bool Atlas)
{
    return std::string("#version 450\n") + (Atlas ? "#define FORWARD_ATLAS\n" : "") + R"glsl(
#include <Maho/Parameters.glsl>
#ifdef FORWARD_ATLAS
layout(location=4) in vec4 LocalTangent;
layout(location=10) out vec4 WorldTangent;
layout(location=11) flat out vec4 Tile;
layout(location=12) flat out vec4 UVTransform;
#endif
layout(location=0) in vec3 Position;
layout(location=1) in vec3 Normal;
layout(location=2) in vec3 Irradiance;
layout(location=3) in vec2 UV0;
layout(location=0) out vec3 World;
layout(location=1) out vec3 N;
layout(location=2) out vec3 Baked;
layout(location=3) flat out vec4 AlbedoOpacity;
layout(location=4) flat out vec4 EmissionRoughness;
layout(location=5) flat out float Metallic;
layout(location=6) out vec2 UV;
layout(location=7) flat out uint SurfaceId;
layout(location=8) flat out vec4 Custom0;
layout(location=9) flat out vec4 Custom1;
vec4 objectData(uint i) {
    return uintBitsToFloat(uvec4(ForwardObjects[i],ForwardObjects[i+1u],ForwardObjects[i+2u],ForwardObjects[i+3u]));
}
vec3 rotateBy(vec3 p, vec4 q) { return p + 2.0 * cross(q.xyz, cross(q.xyz, p) + q.w * p); }
)glsl" + Instance + R"glsl(
void main() {
    uint base = instanceRow()*28u;
    UV = UV0;
    SurfaceId = ForwardObjects[base+19u];
    Custom0 = objectData(base+20u);
    Custom1 = objectData(base+24u);
    vec4 transform = objectData(base), rotation = objectData(base+4u);
    World = transform.xyz + rotateBy(Position*transform.w, rotation);
    N = rotateBy(Normal, rotation);
#ifdef FORWARD_ATLAS
    WorldTangent = vec4(rotateBy(LocalTangent.xyz, rotation), LocalTangent.w);
    uint i = ((SurfaceId>>16u)&32767u)*8u;
    Tile = vec4(ForwardRegions[i],ForwardRegions[i+1u],ForwardRegions[i+2u],ForwardRegions[i+3u]);
    UVTransform = uintBitsToFloat(uvec4(ForwardRegions[i+4u],ForwardRegions[i+5u],ForwardRegions[i+6u],ForwardRegions[i+7u]));
#endif
    Baked = Irradiance;
    AlbedoOpacity = objectData(base+8u);
    EmissionRoughness = objectData(base+12u);
    Metallic = uintBitsToFloat(ForwardObjects[base+16u]);
    gl_Position = Params.ViewProjection * vec4(World, 1.0);
}
)glsl";
}

std::string FragmentProgram(const char* Lights, const char* GI, const char* Shadow,
                            std::span<const std::string_view> Programs, bool Atlas)
{
    std::string Library{MaterialSurfaceABI}, Dispatch;
    if (Atlas)
    {
        Library += MaterialCoverage;
        Library += MaterialSurfaceMaps;
        Library += R"glsl(
layout(location=10) in vec4 WorldTangent;
layout(location=11) flat in vec4 Tile;
layout(location=12) flat in vec4 UVTransform;
)glsl";
        // The tile must align at every mip. Compute LOD before the clamp
        // from transformed gradients in local texels. At integer LOD, the
        // last safe tap is half a texel inside the edge. At fractional LOD
        // use the footprint of the coarser of the two contributing levels.
        Dispatch += R"glsl(
    uv = materialUV(UV,UVTransform);
    dx *= UVTransform.xy;
    dy *= UVTransform.xy;
    vec2 tx = dx * Tile.zw, ty = dy * Tile.zw;
    float lod = min(0.5*log2(max(1.0,max(dot(tx,tx),dot(ty,ty)))),float(textureQueryLevels(ForwardBase)-1));
    vec2 inset = vec2(0.5*exp2(ceil(lod)));
    vec2 pixel = Tile.xy + clamp(uv*Tile.zw,inset,Tile.zw-inset);
    vec2 st = pixel/vec2(textureSize(ForwardBase,0));
    materialMaps(surf,ao,WorldTangent,textureLod(ForwardBase,st,lod),
        textureLod(ForwardORM,st,lod).rgb,textureLod(ForwardNormal,st,lod).rgb,
        textureLod(ForwardEmission,st,lod).rgb,true,true);
)glsl";
    }
    if (!Programs.empty())
        Dispatch += "    vec4 custom0 = Custom0, custom1 = Custom1;\n    switch (SurfaceId & 65535u) {\n";
    for (std::size_t I = 0; I < Programs.size(); ++I)
    {
        const auto Id = std::to_string(I+1);
        const auto Name = "Variant" + Id;
        AppendMaterialVariant(Library, Name, Programs[I]);
        AppendMaterialCase(Dispatch, Id + "u", Name);
    }
    if (!Programs.empty()) Dispatch += "    }\n";
    if (Atlas || !Programs.empty()) Dispatch += MaterialFinishSurface;
    return std::string(R"glsl(#version 450
#include <Maho/Parameters.glsl>
layout(location=0) in vec3 World;
layout(location=1) in vec3 N;
layout(location=2) in vec3 Baked;
layout(location=3) flat in vec4 AlbedoOpacity;
layout(location=4) flat in vec4 EmissionRoughness;
layout(location=5) flat in float Metallic;
layout(location=6) in vec2 UV;
layout(location=7) flat in uint SurfaceId;
layout(location=8) flat in vec4 Custom0;
layout(location=9) flat in vec4 Custom1;
layout(location=0) out vec4 Color;

)glsl") + Library + R"glsl(
FMaterialSurfaceOut surf;
vec3 safeUnit(vec3 p) { return p * inversesqrt(max(dot(p,p), 1.e-16)); }
vec3 directLight(vec3 n, vec3 v, vec3 l) {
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
    return nl*(diffuse+distribution*visibility*f);
}
vec3 pointLight(vec3 n, vec3 v, vec4 centre, vec3 radiance) {
    vec3 delta = centre.xyz-World;
    float d2 = dot(delta,delta);
    if (d2 >= centre.w*centre.w || d2 <= 0.0) return vec3(0);
    float falloff = max(1.0 - d2/(centre.w*centre.w), 0.0);
    return directLight(n, v, safeUnit(delta))*radiance*(falloff*falloff/(1.0+d2));
}
)glsl" + Lights + GI + Shadow + R"glsl(
void main() {
    FMaterialPixelParams mp = FMaterialPixelParams(World,N,UV,vec4(1.0),0u);
    surf = FMaterialSurfaceOut(AlbedoOpacity.rgb,EmissionRoughness.rgb,safeUnit(N),
                               EmissionRoughness.w, Metallic, AlbedoOpacity.a);
    float ao = 1.0;
    vec2 uv = UV, dx = dFdx(UV), dy = dFdy(UV);
)glsl" + Dispatch + R"glsl(
    vec3 n = safeUnit(surf.Normal), v = safeUnit(Params.EyeWidth.xyz-World);
    float shadow = SampleDirectionalShadow(World, n, gl_FragCoord.xy);
    vec3 sun = directLight(n, v, Params.SunHeight.xyz)*Params.SunRadiance.xyz;
    vec3 indirect = indirectLight(surf.BaseColor, surf.Metallic);
    vec3 light = surf.Emissive + indirect * ao + sun*shadow + localLights(n,v);
    // Saturate only at the finite limit of the half-float target.
    Color = vec4(min(light, vec3(65504.0)), (SurfaceId>>31u)!=0u ? clamp(surf.Opacity,0.0,1.0) : 1.0);
}
)glsl";
}

FRHIGraphicsPipelineState RasterState(bool Transparent, bool Atlas) noexcept
{
    static constexpr std::array Bindings{FRHIVertexBinding{0, sizeof(FVertex), false},
                                         FRHIVertexBinding{1, sizeof(FShaderFloat4), false}};
    static constexpr std::array Attributes{
        FRHIVertexAttribute{0,0,ERHIVertexFormat::Float3,offsetof(FVertex,Position)},
        FRHIVertexAttribute{1,0,ERHIVertexFormat::Float3,offsetof(FVertex,Normal)},
        FRHIVertexAttribute{2,0,ERHIVertexFormat::Float3,offsetof(FVertex,Baked)},
        FRHIVertexAttribute{3,0,ERHIVertexFormat::Float2,offsetof(FVertex,UV)},
        FRHIVertexAttribute{4,1,ERHIVertexFormat::Float4,0}};
    FRHIGraphicsPipelineState State{};
    State.VertexBindings = std::span(Bindings).first(Atlas ? 2u : 1u);
    State.VertexAttributes = std::span(Attributes).first(Atlas ? 5u : 4u);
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
