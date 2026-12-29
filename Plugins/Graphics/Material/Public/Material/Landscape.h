// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Material/SurfaceCompiler.h>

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

// Pure authoring step. One ordinary program covers all painted tiles with
// the same computation. Layer bodies share named resources declared in
// Source.Inputs. TerrainWeightN and TerrainCoord are generated field names.
// EmptyLayer is an explicit policy for an unpainted (all-zero) pixel.
[[nodiscard]] inline std::optional<FLandscapeProgram> CompileLandscapeMaterial(
    FMaterialSource Source, std::span<const FLandscapeLayer> Layers,
    std::size_t EmptyLayer, FMaterialSourceError& Error)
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
        Source.Inputs.push_back({Name, EMaterialInput::Texture2D});
        Code += "vec4 landWeights" + N + " = clamp(SampleGrad(" + Name + ", GetUV(" + Coord
            + "), GetUVDx(" + Coord + "), GetUVDy(" + Coord + ")), vec4(0), vec4(1));\n";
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
} // namespace Maho
