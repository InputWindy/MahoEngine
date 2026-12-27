// Copyright (c) 2026 Maho Engine contributors.
// GGX lighting adapted from Samples/GraphicsPC/Forward3D.
#include <ForwardRenderFeature/ForwardRenderFeature.h>

namespace Maho::Forward::Detail
{
std::string VertexProgram(const char* Instance)
{
    return std::string(R"glsl(#version 450
#include <Maho/Parameters.glsl>
layout(location=0) in vec3 Position;
layout(location=1) in vec3 Normal;
layout(location=2) in vec3 Irradiance;
layout(location=0) out vec3 World;
layout(location=1) out vec3 N;
layout(location=2) out vec3 Baked;
layout(location=3) flat out vec4 AlbedoOpacity;
layout(location=4) flat out vec4 EmissionRoughness;
layout(location=5) flat out float Metallic;
vec4 objectData(uint i) {
    return uintBitsToFloat(uvec4(ForwardObjects[i],ForwardObjects[i+1u],ForwardObjects[i+2u],ForwardObjects[i+3u]));
}
vec3 rotateBy(vec3 p, vec4 q) { return p + 2.0 * cross(q.xyz, cross(q.xyz, p) + q.w * p); }
)glsl") + Instance + R"glsl(
void main() {
    uint base = instanceRow()*20u;
    vec4 transform = objectData(base), rotation = objectData(base+4u);
    World = transform.xyz + rotateBy(Position*transform.w, rotation);
    N = rotateBy(Normal, rotation);
    Baked = Irradiance;
    AlbedoOpacity = objectData(base+8u);
    EmissionRoughness = objectData(base+12u);
    Metallic = uintBitsToFloat(ForwardObjects[base+16u]);
    gl_Position = Params.ViewProjection * vec4(World, 1.0);
}
)glsl";
}

std::string FragmentProgram(const char* Lights, const char* GI, const char* Shadow)
{
    return std::string(R"glsl(#version 450
#include <Maho/Parameters.glsl>
layout(location=0) in vec3 World;
layout(location=1) in vec3 N;
layout(location=2) in vec3 Baked;
layout(location=3) flat in vec4 AlbedoOpacity;
layout(location=4) flat in vec4 EmissionRoughness;
layout(location=5) flat in float Metallic;
layout(location=0) out vec4 Color;

vec3 safeUnit(vec3 p) { return p * inversesqrt(max(dot(p,p), 1.e-16)); }
vec3 directLight(vec3 n, vec3 v, vec3 l) {
    const float pi = 3.14159265;
    float nv = max(dot(n,v), .0001), nl = max(dot(n,l), 0.0);
    if (nl <= 0.0) return vec3(0);
    vec3 h = safeUnit(v+l);
    float nh = clamp(dot(n,h), 0.0, 1.0), vh = clamp(dot(v,h), 0.0, 1.0);
    float rough = max(EmissionRoughness.w, .06), a = rough * rough;
    float d = nh*nh*(a*a-1.0)+1.0;
    float distribution = a*a/(pi*d*d);
    float k = (rough+1.0)*(rough+1.0)*.125;
    float visibility = .25/((nv*(1.0-k)+k)*(nl*(1.0-k)+k));
    vec3 f0 = mix(vec3(.04), AlbedoOpacity.rgb, Metallic);
    vec3 f = f0+(1.0-f0)*pow(1.0-vh,5.0);
    vec3 diffuse = (1.0-f)*(1.0-Metallic)*AlbedoOpacity.rgb/pi;
    return nl*(diffuse+distribution*visibility*f);
}
vec3 pointLight(vec3 n, vec3 v, vec4 centre, vec3 radiance) {
    vec3 delta = centre.xyz-World;
    float d2 = dot(delta,delta);
    if (d2 >= centre.w*centre.w || d2 <= 0.0) return vec3(0);
    float falloff = max(1.0 - d2/(centre.w*centre.w), 0.0);
    return directLight(n, v, safeUnit(delta))*radiance*(falloff*falloff/(1.0+d2));
}
)glsl") + Lights + GI + Shadow + R"glsl(
void main() {
    vec3 n = safeUnit(N), v = safeUnit(Params.EyeWidth.xyz-World);
    float shadow = SampleDirectionalShadow(World, n, gl_FragCoord.xy);
    vec3 sun = directLight(n, v, Params.SunHeight.xyz)*Params.SunRadiance.xyz;
    vec3 indirect = indirectLight(AlbedoOpacity.rgb, Metallic);
    vec3 light = EmissionRoughness.rgb + indirect + sun*shadow + localLights(n,v);
    // Saturate only at the finite limit of the half-float target.
    Color = vec4(min(light, vec3(65504.0)), AlbedoOpacity.a);
}
)glsl";
}

FRHIGraphicsPipelineState RasterState(bool Transparent) noexcept
{
    static constexpr std::array Bindings{FRHIVertexBinding{0, sizeof(FVertex), false}};
    static constexpr std::array Attributes{
        FRHIVertexAttribute{0,0,ERHIVertexFormat::Float3,offsetof(FVertex,Position)},
        FRHIVertexAttribute{1,0,ERHIVertexFormat::Float3,offsetof(FVertex,Normal)},
        FRHIVertexAttribute{2,0,ERHIVertexFormat::Float3,offsetof(FVertex,Baked)}};
    FRHIGraphicsPipelineState State{};
    State.VertexBindings = Bindings;
    State.VertexAttributes = Attributes;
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
