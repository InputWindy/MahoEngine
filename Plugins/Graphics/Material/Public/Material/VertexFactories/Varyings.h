// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Material/MaterialIR.h>
#include <Material/VertexFactories/Usage.h>

#include <span>

namespace Maho
{
// Names are author metadata. Only types, layout and lowered computation
// affect the generated vertex program and its material permutation key.
[[nodiscard]] inline std::string MaterialVaryingKey(const FMaterialSurfaceProgram& Program)
{
    std::string Key;
    for (const auto& V : Program.Varyings)
    {
        Key += std::to_string(unsigned(V.Type)) + ":" + std::to_string(V.Expression.size()) + ":";
        Key += V.Expression;
    }
    return Key;
}

namespace VertexChannels
{
// GPUDriven specializes per program. Forward selects its program per
// instance. Only the largest individual layout consumes varying locations.
// In Resolve the same evaluator runs at each deformed triangle corner.
[[nodiscard]] inline std::string VaryingLibrary(std::span<const FMaterialSurfaceProgram> Programs,
                                               bool Dispatch)
{
    std::string Body;
    std::uint32_t Packs = 0;
    for (std::size_t I=0; I<Programs.size(); ++I)
    {
        if (Programs[I].Varyings.empty()) continue;
        MaterialExpressionDetail::FVaryingLayout Layout;
        if (Dispatch) Body += "    case " + std::to_string(I+1) + "u: {\n";
        for (const auto& V : Programs[I].Varyings)
        {
            const auto Location = Layout.Add(V.Type);
            Body += "        mahoOut[" + std::to_string(Location.Pack) + "].";
            Body += Location.Mask;
            // Assignment enforces the declared component count. Wrapping
            // the expression avoids comma precedence and trailing comments.
            Body += " = (\n" + V.Expression + "\n        );\n";
        }
        Packs = std::max(Packs,Layout.Packs);
        if (Dispatch) Body += "        break;\n    }\n";
    }
    if (!Packs) return {};

    std::string Library = "\n#define MAHO_VARYING_PACKS " + std::to_string(Packs) + R"glsl(
vec4 mahoVarying[MAHO_VARYING_PACKS];
vec4 mahoVaryingDx[MAHO_VARYING_PACKS], mahoVaryingDy[MAHO_VARYING_PACKS];
#define GetVarying(i) vec4(mahoVarying[i])
#define GetVaryingDx(i) vec4(mahoVaryingDx[i])
#define GetVaryingDy(i) vec4(mahoVaryingDy[i])
#ifdef MAHO_EVALUATE_VERTEX
void mahoEvaluateVertex(uint mahoProgram, const vec3 world, const vec3 normal,
                        const vec2 uv0, const float time, out vec4 mahoOut[MAHO_VARYING_PACKS]) {
    for (int i=0; i<MAHO_VARYING_PACKS; ++i) mahoOut[i] = vec4(0);
)glsl";
    if (Dispatch) Library += "    switch (mahoProgram) {\n";
    Library += Body;
    if (Dispatch) Library += "    default: break;\n    }\n";
    Library += "}\n#endif\n";
    return Library;
}
} // namespace VertexChannels

inline void AppendMaterialVaryings(FMaterialAsset& Asset, const FMaterialSurfaceProgram& Program)
{
    if (!Program.Varyings.empty())
        Asset.SetCodeBlock("Varyings",VertexChannels::VaryingLibrary({&Program,1},false));
}
} // namespace Maho
