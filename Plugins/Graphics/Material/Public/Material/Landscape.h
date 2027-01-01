// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Material/SurfaceCompiler.h>

#include <algorithm>
#include <array>
#include <span>

namespace Maho
{
// Channel 4*i+c consumes component c of control image i. The layer body
// starts from the same incoming surface and AO as every other layer. It
// writes surf and ao and must fall through. Use the shared material source
// for model selection, payloads, silhouette and final surface operations.
struct FLandscapeLayer
{
    std::uint32_t WeightChannel{};
    std::string Body;
};

struct FLandscapeProgram
{
    struct FControl
    {
        std::uint32_t TextureSlot{};
        std::uint8_t Mask{};
    };
    FMaterialSurfaceProgram Program;
    std::vector<FControl> Controls;
};

// Half-open rectangle in the base level of a linear weight atlas. The tile
// endpoints are samples, so map them to texel centres, not rectangle edges.
struct FLandscapeWeightRegion
{
    std::uint32_t X{}, Y{}, Width{}, Height{};

    [[nodiscard]] constexpr std::optional<std::array<float,4>> ScaleBias(
        std::uint32_t AtlasWidth, std::uint32_t AtlasHeight) const noexcept
    {
        // Above 2^23 a float can no longer represent every half-texel.
        if (!Width || !Height || AtlasWidth > (1u << 23) || AtlasHeight > (1u << 23)
            || X >= AtlasWidth || Y >= AtlasHeight || Width > AtlasWidth-X || Height > AtlasHeight-Y)
            return {};
        const float W = static_cast<float>(AtlasWidth), H = static_cast<float>(AtlasHeight);
        return std::array{static_cast<float>(Width-1)/W, static_cast<float>(Height-1)/H,
                          (static_cast<float>(X)+.5f)/W, (static_cast<float>(Y)+.5f)/H};
    }
};

// Pure authoring step. One ordinary program covers all painted tiles with
// the same computation. Layer bodies share named resources declared in
// Source.Inputs. TerrainWeightN and TerrainCoord are generated field names.
// EmptyLayer is an explicit policy for an unpainted (all-zero) pixel.
// ControlWindows is empty or indexed by control image. A nonempty entry
// names a Float4 input holding UV scale.xy and bias.zw for that image.
// Empty entries retain unmodified tile UVs. Supply isolated mip levels
// with sufficient padding when using mipmapped atlases.
[[nodiscard]] inline std::optional<FLandscapeProgram> CompileLandscapeMaterial(
    FMaterialSource Source, std::span<const FLandscapeLayer> Layers,
    std::size_t EmptyLayer, std::span<const std::string_view> ControlWindows, FMaterialSourceError& Error)
{
    const auto Fail = [&](std::string Reason) -> std::optional<FLandscapeProgram>
    {
        Error = {Source.Name, "Landscape", {}, std::move(Reason)};
        return {};
    };
    if (EmptyLayer >= Layers.size()) return Fail("Specify a valid layer for unpainted pixels");

    FLandscapeProgram Out;
    for (const auto& Layer : Layers)
    {
        const auto Image = Layer.WeightChannel / 4u;
        if (Image >= UINT16_MAX || Image >= Layers.size() || Layer.Body.empty())
            return Fail("Missing layer expression or non-contiguous control images");
        if (Image >= Out.Controls.size()) Out.Controls.resize(Image + 1u);
        auto& Mask = Out.Controls[Image].Mask;
        const auto Bit = static_cast<std::uint8_t>(1u << (Layer.WeightChannel % 4u));
        if (Mask & Bit) return Fail("Duplicate landscape weight channel");
        Mask |= Bit;
        unsigned Depth = 0;
        for (std::size_t Cursor = 0; Cursor < Layer.Body.size();)
        {
            const auto Token = MaterialExpressionDetail::NextToken(Layer.Body, Cursor);
            if (Cursor == std::string::npos) return Fail("Unterminated landscape layer comment");
            if (Token == "{") ++Depth;
            if (Token == "}")
            {
                if (!Depth) return Fail("Unbalanced landscape layer");
                --Depth;
            }
            if (Token == "return" || Token == "SetShadingModel" || Token == "SetPayload")
                return Fail("Layer bodies must fall through. Set shared model and payload after mixing");
        }
        if (Depth) return Fail("Unbalanced landscape layer");
    }
    if (!ControlWindows.empty() && ControlWindows.size() != Out.Controls.size())
        return Fail("Specify one window entry per landscape control image");
    std::string Coord;
    for (const auto& Field : Source.Inputs)
    {
        if (Field.Name.starts_with("TerrainWeight")) return Fail("Reserved landscape control name");
        if (Field.Type == EMaterialInput::UV && !Field.Channel) Coord = Field.Name;
    }
    if (Coord.empty())
    {
        Coord = "TerrainCoord";
        Source.Inputs.push_back({Coord, EMaterialInput::UV, 0});
    }

    // Explicit gradients keep brush samples stable at LOD boundaries and
    // inside non-uniform layer branches. The tile UV is independent of
    // the UV scale of the detail textures.
    std::string Code = "{\n";
    for (std::size_t I = 0; I < Out.Controls.size(); ++I)
    {
        if (!Out.Controls[I].Mask) return Fail("Unused control image between layers");
        const auto N = std::to_string(I);
        const auto Name = "TerrainWeight" + N;
        std::string UV = "GetUV(" + Coord + ")";
        std::string Dx = "GetUVDx(" + Coord + ")", Dy = "GetUVDy(" + Coord + ")";
        if (!ControlWindows.empty() && !ControlWindows[I].empty())
        {
            const auto Field = std::ranges::find(Source.Inputs, ControlWindows[I], &FMaterialInput::Name);
            if (Field == Source.Inputs.end() || Field->Type != EMaterialInput::Float4)
                return Fail("Expected a Float4 landscape window for control image " + N);
            const auto Window = "landWindow" + N;
            Code += "vec4 " + Window + " = GetValue(" + Field->Name + ");\n";
            UV = "clamp(" + UV + ", vec2(0), vec2(1)) * " + Window + ".xy + " + Window + ".zw";
            Dx += " * " + Window + ".xy";
            Dy += " * " + Window + ".xy";
        }
        Source.Inputs.push_back({Name, EMaterialInput::Texture2D});
        Code += "vec4 landWeights" + N + " = clamp(SampleGrad(" + Name + ", " + UV
            + ", " + Dx + ", " + Dy + "), vec4(0), vec4(1));\n";
    }
    const auto Weight = [](const FLandscapeLayer& Layer)
    {
        return "landWeights" + std::to_string(Layer.WeightChannel / 4u) + "." + "rgba"[Layer.WeightChannel % 4u];
    };
    Code += "float landTotal = 0.0;\n";
    for (const auto& Layer : Layers) Code += "landTotal += " + Weight(Layer) + ";\n";
    Code += "if (!(landTotal > 0.0)) { " + Weight(Layers[EmptyLayer]) + " = 1.0; landTotal = 1.0; }\n";
    Code += R"glsl(
FMaterialSurfaceOut landBase = surf;
float landAO = ao;
vec3 landColor = vec3(0), landEmission = vec3(0), landNormal = vec3(0), landORM = vec3(0);
)glsl";
    for (const auto& Layer : Layers)
    {
        Code += "if (" + Weight(Layer) + " > 0.0) {\n"
                "  float layerWeight = " + Weight(Layer) + " / landTotal;\n"
                "  surf = landBase; ao = landAO;\n  {\n" + Layer.Body + "\n  }\n";
        Code += R"glsl(
    landColor += layerWeight * surf.BaseColor;
    landEmission += layerWeight * surf.Emissive;
    landNormal += layerWeight * surf.Normal;
    landORM += layerWeight * vec3(ao, surf.Roughness, surf.Metallic);
}
)glsl";
    }
    Code += R"glsl(
surf.BaseColor = landColor;
surf.Emissive = landEmission;
surf.Normal = dot(landNormal, landNormal) > 1e-16 ? normalize(landNormal) : landBase.Normal;
ao = landORM.x;
surf.Roughness = landORM.y;
surf.Metallic = landORM.z;
}
)glsl";
    Code += Source.Surface;
    Source.Surface = std::move(Code);
    auto Compiled = CompileMaterialSurface(Source, Error);
    if (!Compiled) return {};
    if (!Compiled->IsValid()) return Fail("Invalid layered surface program");
    for (std::size_t I = 0; I < Out.Controls.size(); ++I)
    {
        const auto* Field = Compiled->Find("TerrainWeight" + std::to_string(I));
        if (!Field || !Field->Surface || Field->Coverage || Field->Position || Field->Vertex)
            return Fail("Painted weights are only available in the surface stage");
        Out.Controls[I].TextureSlot = Field->Index;
    }
    Out.Program = std::move(*Compiled);
    return Out;
}

[[nodiscard]] inline std::optional<FLandscapeProgram> CompileLandscapeMaterial(
    FMaterialSource Source, std::span<const FLandscapeLayer> Layers,
    std::size_t EmptyLayer, FMaterialSourceError& Error)
{
    return CompileLandscapeMaterial(std::move(Source), Layers, EmptyLayer, {}, Error);
}
} // namespace Maho
