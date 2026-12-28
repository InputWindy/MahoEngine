// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Material/VertexFactories/Usage.h>
#include <RHI/IRHI.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>

namespace Maho::Shadow
{
// Word layout shared by both shadow producers and consumers. UV0 stays
// in the base vertex. The optional columns use the program table's own
// extents, with no reserved texture slots, color sets or material constants.
struct FSilhouetteLayout
{
    FMaterialVertexUsage Usage;
    FMaterialVertexUsage::FChannels Vertex;
    FMaterialInputUsage Inputs{}, Fragment{};

    FSilhouetteLayout() = default;
    explicit FSilhouetteLayout(const FMaterialSilhouettes& Programs)
    {
        Usage.Include(Programs);
        Vertex = Usage.Channels();
        Inputs = Programs.Inputs();
        for (const auto& P : Programs.Programs)
            Fragment.Include(FMaterialSilhouette{{},P.Coverage,0.f}.Inputs());
    }
    [[nodiscard]] std::uint64_t VertexWords() const noexcept
    {
        return Vertex.UVs.size() * 2ull + Vertex.Colors.size() * 4ull + Vertex.Data.size() * 4ull;
    }
    [[nodiscard]] std::uint64_t MaterialWords() const noexcept
    {
        return Inputs.Textures + Inputs.Values * 4ull;
    }
    [[nodiscard]] bool Extended() const noexcept { return VertexWords() || MaterialWords(); }
    [[nodiscard]] bool Fits(std::uint64_t Vertices, std::uint64_t Rows, std::uint64_t WordLimit) const noexcept
    {
        const auto Limit = std::min<std::uint64_t>(WordLimit, UINT32_MAX);
        if (MaterialWords() && Rows > Limit / MaterialWords()) return false;
        return !VertexWords() || Vertices <= (Limit - Rows * MaterialWords()) / VertexWords();
    }
};

namespace Detail
{
[[nodiscard]] inline bool IsSilhouetteImage(const FRHITextureDesc& D) noexcept
{
    return D.Width && D.Height && D.MipLevels && D.Depth == 1 && D.ArrayLayers == 1 && D.HasValidUsage()
        && D.Dimension == ERHITextureDimension::Texture2D && D.SampleCount == ERHISampleCount::Count1
        && HasFlag(D.Usage, ERHITextureUsage::Sampled) && D.Format != ERHIFormat::Unknown
        && !IsDepthFormat(D.Format) && !IsIntegerColorFormat(D.Format);
}

// Shader library appended *after* the shared material functions. Interpolate
// only attributes requested by coverage. WPO alone consumes no extra varyings.
inline std::string SilhouetteStage(const FSilhouetteLayout& Layout, bool Vertex,
                                  std::string_view Buffer, unsigned Location)
{
    const auto& Stage = Vertex ? Layout.Inputs : Layout.Fragment;
    std::string Src = "\n#define MAHO_FIRST_CHANNEL " + std::to_string(Location)
        + "\n#define MAHO_DIRECTION " + (Vertex ? "out" : "in")
        + "\n#define SHADOW_WORDS " + std::string(Buffer) + "\n";
    Src += VertexChannels::Interpolants;
    if (Vertex)
    {
        // The two adapters expose the same vertex factory interface as
        // the camera. Sparse semantic numbers resolve to compact local
        // slots. UV0 has its own base attribute and occupies no SSBO words.
        Src += R"glsl(
#if MAHO_VERTEX_UV_COUNT
vec2 VFReadUV(uint base, uint channel, vec2 uv0) {
    uint at = base + 2u * (uint(MAHO_UV_SLOT(channel)) - uint(MAHO_VERTEX_UV0));
    return uintBitsToFloat(uvec2(SHADOW_WORDS[at], SHADOW_WORDS[at+1u]));
}
#endif
#if MAHO_VERTEX_COLOR_COUNT || MAHO_VERTEX_DATA_COUNT
vec4 shadowVector(uint at) {
    return uintBitsToFloat(uvec4(SHADOW_WORDS[at], SHADOW_WORDS[at+1u],
                                 SHADOW_WORDS[at+2u], SHADOW_WORDS[at+3u]));
}
#endif
#if MAHO_VERTEX_COLOR_COUNT
vec4 VFReadColor(uint base, uint channel) {
    return shadowVector(base + 2u*MAHO_VERTEX_UV_COUNT + 4u*uint(MAHO_COLOR_SLOT(channel)));
}
#endif
#if MAHO_VERTEX_DATA_COUNT
vec4 VFReadData(uint base, uint channel) {
    return shadowVector(base + 2u*MAHO_VERTEX_UV_COUNT + 4u*MAHO_VERTEX_COLOR_COUNT
                        + 4u*uint(MAHO_DATA_SLOT(channel)));
}
#endif
)glsl";
        Src += VertexChannels::Vertex;
    }
    else Src += VertexChannels::Pixel;

    Src += "\nvoid shadowInputs(vec2 baseUV, uint vertexBase, uint rowBase) {\n";
    Src += Vertex ? "mahoVertexInputs(vertexBase,baseUV);\n" : "mahoPixelInputs(baseUV);\n";
    if (Stage.Textures)
        Src += "for (uint k=0u;k<" + std::to_string(Stage.Textures) + "u;++k)"
               " mahoTexture[k]=SHADOW_WORDS[rowBase+k];\n";
    if (Stage.Values)
        Src += "rowBase += " + std::to_string(Layout.Inputs.Textures) + "u;\n"
               "for (uint k=0u;k<" + std::to_string(Stage.Values) + "u;++k) { uint p=rowBase+4u*k;"
               " mahoValue[k]=uintBitsToFloat(uvec4(SHADOW_WORDS[p],SHADOW_WORDS[p+1u],"
               "SHADOW_WORDS[p+2u],SHADOW_WORDS[p+3u])); }\n";
    Src += "}\n#undef SHADOW_WORDS\n";
    return Src;
}
} // namespace Detail
} // namespace Maho::Shadow
