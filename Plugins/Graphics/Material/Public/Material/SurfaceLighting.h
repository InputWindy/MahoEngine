// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Material/Detail/SurfaceBRDF.h>
#include <Material/MaterialShaderABI.h>
#include <Material/SurfaceProgram.h>

#include <array>
#include <span>
#include <unordered_map>

namespace Maho
{
// A project supplies an immutable constexpr array in its shading policy.
// Direct is the body of vec3(SurfacePoint s, vec3 L, vec3 radiance).
// Include N.L and the response to the incident radiance, but not shadows.
// Indirect returns vec3(SurfacePoint s, vec3 incident, vec3 reflected).
// incident is diffuse irradiance after AO, reflected is the unweighted
// environment sample. Emission, fog and display conversion are later steps.
// Both bodies are pure, trusted GLSL also valid in a compute shader.
// PayloadCount is a count of vec4s. Models share the same slots per pixel.
struct FMaterialShadingModel
{
    std::string_view Name;
    std::uint32_t PayloadCount;
    std::string_view Direct;
    std::string_view Indirect;
    // Deferred-only options. With specular probes enabled and no cube,
    // sample reflected radiance from the volume. No new attachments.
    bool ProbeReflection = false;
    // float(SurfacePoint s): fraction of incident diffuse from the reverse
    // hemisphere for a thin sheet. Does not flip the specular normal.
    std::string_view BackWeight{};
    // vec4(SurfacePoint s): RGB diffusion lengths in world units and weight.
    // Applies to a Lambertian sun term with the visibility filter enabled.
    std::string_view SunDiffusion{};
};

struct FStandardShading
{
    static constexpr std::array<FMaterialShadingModel, 0> Models{};
};

namespace MaterialLighting
{
using FModels = std::span<const FMaterialShadingModel>;

// IDs 0..4 are the standard GPUDriven surfaces. Tag 7 in SurfaceData
// redirects to the low 24 bits of its second word. Keep the exact integer
// range of an instance's FP32 model index on every path.
inline constexpr std::uint32_t FirstProjectModel = 8;

[[nodiscard]] constexpr std::uint32_t PayloadCount(FModels Models) noexcept
{
    std::uint32_t Count = 0;
    for (const auto& M : Models) Count = std::max(Count,M.PayloadCount);
    return Count;
}

using FIndex = std::unordered_map<std::string_view,std::uint32_t>;

// Built on attachment. Each name resolves without a linear scan per row.
[[nodiscard]] inline bool Validate(FModels Models, FIndex* Result = nullptr)
{
    if (Models.size() > (1u<<24u) - FirstProjectModel) return false;
    FIndex Index;
    if (!Models.empty()) Index.reserve(Models.size());
    for (std::size_t I=0; I<Models.size(); ++I)
    {
        const auto& M = Models[I];
        FMaterialInputUsage Used{};
        if (M.Name.empty() || M.Name.front() == '_' || M.Name.find("__") != M.Name.npos
            || !std::ranges::all_of(M.Name, [](char C)
            {
                return (C >= 'A' && C <= 'Z') || (C >= 'a' && C <= 'z') || (C >= '0' && C <= '9') || C == '_';
            })
            || !Index.emplace(M.Name, FirstProjectModel + static_cast<std::uint32_t>(I)).second
            || M.Direct.empty() || M.Indirect.empty()
            || !MaterialExpressionDetail::Check(M.Direct, false, false, Used)
            || !MaterialExpressionDetail::Check(M.Indirect, false, false, Used)
            || (!M.BackWeight.empty() && !MaterialExpressionDetail::Check(M.BackWeight, false, false, Used))
            || (!M.SunDiffusion.empty() && !MaterialExpressionDetail::Check(M.SunDiffusion, false, false, Used))
            || Used.Payloads > M.PayloadCount) return false;
        Used.Payloads = 0;
        if (Used != FMaterialInputUsage{}) return false;
    }
    if (Result) *Result = std::move(Index);
    return true;
}

// A graph containing two policies with equal attachment counts but distinct
// declarations must be rejected before any producer data can be decoded.
[[nodiscard]] inline FMaterialHash128 Signature(FModels Models) noexcept
{
    if (Models.empty()) return {};
    FMaterialHasher H;
    H.AppendText("Maho.SurfaceLighting.3");
    for (const auto& M : Models)
    {
        H.AppendText(M.Name);
        H.AppendU32(M.PayloadCount);
        H.AppendText(M.Direct);
        H.AppendText(M.Indirect);
        H.AppendU32(M.ProbeReflection ? 1u : 0u);
        H.AppendText(M.BackWeight);
        H.AppendText(M.SunDiffusion);
    }
    return H.Finalize128();
}

// Material graph code and lighting share these definitions. GetPayload and
// SetPayload take a constant slot index. GLSL rejects out-of-range constants.
// No stage reads an uninitialized lane. No resource or storage declarations
// enter the standard no-payload shader.
enum class EStage { Material, Deferred, Reservoir };

[[nodiscard]] inline std::string Library(FModels Models, EStage Stage)
{
    std::string Out{Point};
    Out += UnifiedBrdf;
    if (Models.empty()) return Out;
    Out += "\n#define MAHO_PROJECT_MODELS\n";
    const auto Count = PayloadCount(Models);
    if (Count)
    {
        Out += "#define MAHO_PAYLOAD_COUNT " + std::to_string(Count) + "\n";
        Out += R"glsl(
vec4 MahoPayload[MAHO_PAYLOAD_COUNT];
// Read by value. Shading one light must never alter the next light.
vec4 GetPayload(int slot) { return MahoPayload[slot]; }
)glsl";
    }
    // A typed model token avoids accidentally using a slot or instance ID.
    Out += "struct FSurfaceModel { uint id; };\n";
    std::string Definitions, Direct, Indirect;
    std::uint32_t Id = FirstProjectModel;
    // Named pure functions keep the individual scopes separate and allow
    // layers to call one another independently of table order. Mutual recursion
    // and missing returns are GLSL errors, never a fall-through to another lobe.
    for (const auto& M : Models)
    {
        const auto Number = std::to_string(Id++);
        const std::string Name(M.Name);
        Out += "const FSurfaceModel Model_" + Name + " = FSurfaceModel(" + Number + "u);\n";
        const auto Light = "vec3 Direct_" + Name + "(SurfacePoint s, vec3 L, vec3 radiance)";
        Out += Light + ";\n";
        Definitions += Light + " {\n" + std::string(M.Direct) + "\n}\n";
        Direct += "case " + Number + "u: return Direct_" + Name + "(s,L,radiance);\n";
        if (Stage == EStage::Reservoir) continue;
        const auto Env = "vec3 Indirect_" + Name + "(SurfacePoint s, vec3 incident, vec3 reflected)";
        Out += Env + ";\n";
        Definitions += Env + " {\n" + std::string(M.Indirect) + "\n}\n";
        Indirect += "case " + Number + "u: return Indirect_" + Name + "(s,incident,reflected);\n";
    }
    Out += Definitions;
    Out += "vec3 ProjectDirect(SurfacePoint s, vec3 L, vec3 radiance) {\n"
           "    switch(s.model) {\n" + Direct + "    }\n    return vec3(0);\n}\n";
    if (Stage != EStage::Reservoir)
        Out += "vec3 ProjectIndirect(SurfacePoint s, vec3 incident, vec3 reflected) {\n"
               "    switch(s.model) {\n" + Indirect + "    }\n    return vec3(0);\n}\n";
    if (Stage == EStage::Material)
    {
        Out += R"glsl(
uint MahoSurfaceModel;
void SetShadingModel(FSurfaceModel selected) { MahoSurfaceModel = selected.id; }
void beginSurface(uint model) {
    MahoSurfaceModel = model;
#ifdef MAHO_PAYLOAD_COUNT
    for (int i=0; i<MAHO_PAYLOAD_COUNT; ++i) MahoPayload[i] = vec4(0);
#endif
}
#ifdef MAHO_PAYLOAD_COUNT
void SetPayload(int slot, vec4 value) { MahoPayload[slot] = value; }
#endif
)glsl";
    }
    return Out;
}
} // namespace MaterialLighting

// Clear coat uses the first two lanes for coverage and perceptual roughness.
// A dielectric GGX top lobe reflects part of the incoming and outgoing flux.
// The base can itself be metallic. Its normal may differ from the coat's.
// SetPayload(1, vec4(coatWorldNormal,0)) is optional, zero selects the base.
inline constexpr FMaterialShadingModel ClearCoatModel{
    "ClearCoat",2,R"glsl(
    vec2 coat = clamp(GetPayload(0).xy,0.,1.);
    vec3 n = GetPayload(1).xyz;
    n = dot(n,n)>1e-12 ? normalize(n) : s.n;
    vec3 base = KDEvaluateUnifiedBrdf(s.base,s.rough,s.metal,s.n,s.v,L,radiance);
    float nl = clamp(dot(n,L),0.,1.), nv = clamp(dot(n,s.v),0.,1.);
    if (nl <= 0. || nv <= 0. || coat.x <= 0.) return base;
    vec3 h = normalize(s.v+L);
    float nh = clamp(dot(n,h),0.,1.);
    float a2 = pow(max(coat.y,0.04),4.);
    float F = .04+.96*KDBrdfPow5(clamp(dot(s.v,h),0.,1.));
    float through = (1.-(.04+.96*KDBrdfPow5(nl))) * (1.-(.04+.96*KDBrdfPow5(nv)));
    float spec = nl*F*KDBrdfGgxDistribution(a2,nh)*KDBrdfSmithJoint(a2,nv,nl);
    return mix(base,base*through + radiance*spec,coat.x);
)glsl",R"glsl(
    vec3 n = GetPayload(1).xyz;
    n = dot(n,n)>1e-12 ? normalize(n) : s.n;
    float nv = clamp(dot(n,s.v),0.,1.);
    float coat = clamp(GetPayload(0).x,0.,1.) * (.04+.96*KDBrdfPow5(nv));
    vec3 base = incident*s.base*(1.-s.metal) + reflected*mix(vec3(.04),s.base,s.metal);
    return base * (1.-coat)*(1.-coat) + reflected*coat;
)glsl"};

// Signed anisotropy stretches the GGX distribution along the authored
// tangent or bitangent. Payload xyz is the tangent in world coordinates.
// Height-correlated Smith visibility uses both directional roughnesses.
inline constexpr FMaterialShadingModel AnisotropicModel{
    "Anisotropic",1,R"glsl(
    vec4 data = GetPayload(0);
    vec3 t = data.xyz-s.n*dot(s.n,data.xyz);
    float nl=clamp(dot(s.n,L),0.,1.), nv=clamp(dot(s.n,s.v),0.,1.);
    if (nl<=0. || nv<=0.) return vec3(0);
    if (dot(t,t)<1e-10 || data.w==0.)
        return KDEvaluateUnifiedBrdf(s.base,s.rough,s.metal,s.n,s.v,L,radiance);
    t=normalize(t);
    vec3 b=cross(s.n,t), h=normalize(s.v+L);
    float a=max(s.rough*s.rough,.0016);
    float aspect=sqrt(1.-.9*clamp(abs(data.w),0.,1.));
    vec2 ab=max(vec2(.0016),a*vec2(1./aspect,aspect));
    if (data.w<0.) ab=ab.yx;
    vec3 q=vec3(vec2(dot(t,h),dot(b,h))/ab,dot(s.n,h));
    float D=1./(KD_BRDF_PI*ab.x*ab.y*dot(q,q)*dot(q,q));
    float gv=length(vec3(ab*vec2(dot(t,s.v),dot(b,s.v)),nv));
    float gl=length(vec3(ab*vec2(dot(t,L),dot(b,L)),nl));
    float vis=.5/max(nl*gv+nv*gl,1.e-7);
    vec3 F=KDBrdfSchlick(mix(vec3(.04),s.base,s.metal),clamp(dot(s.v,h),0.,1.));
    vec3 diffuse=(1.-F)*s.base*(1.-s.metal)/KD_BRDF_PI;
    return radiance*nl*(diffuse+D*vis*F);
)glsl",R"glsl(
    float nv=clamp(dot(s.n,s.v),0.,1.);
    vec3 F=KDBrdfSchlick(mix(vec3(.04),s.base,s.metal),nv);
    return incident*s.base*(1.-s.metal)*(1.-F) + reflected*F;
)glsl"};
} // namespace Maho
