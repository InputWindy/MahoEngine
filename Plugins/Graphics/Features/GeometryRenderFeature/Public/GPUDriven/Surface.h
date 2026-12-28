// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/Backend.h>
#include <Material/SurfaceProgram.h>
#include <Material/SurfaceLighting.h>
#include <RHI/IRHI.h>
#include <variant>
#include <vector>

namespace Maho::GPUDriven
{
// GUIDs, programs, images and constants other than Custom0/1 are fixed
// for an attachment. SetSurfaceData edits the attached material row.
// The owner retains all external
// images and registrations until the framework drains and detaches the feature.
// Each slot must name the supplied texture. External images enter in ShaderRead
// state. The owner passes their actual descriptions, including dimensions.
struct FSurfaceImage
{
    FRHITextureHandle Texture{};
    FRHITextureDesc Desc{};
    std::uint32_t BindlessIndex = KInvalidBindlessIndex;
};

enum class ESurfaceModel : std::uint8_t { DefaultLit, StylizedToon, SubsurfaceFoliage, Unlit, WaterOptical };
enum class ESurfaceBlend : std::uint8_t { Opaque, Masked, Translucent };

struct FSurface
{
    FAssetGuid Material{};
    FVec4 Color{1,1,1,1};
    FSurfaceImage Albedo{};
    FSurfaceImage NormalMap{}; // RGB tangent-space normal, sampled in linear space.
    float Roughness = .5f, Metallic = 0;
    // A policy model name or one of the compact built-ins. Program.Body
    // can additionally select a declared model at each covered pixel.
    std::variant<ESurfaceModel, std::string> Model = ESurfaceModel::DefaultLit;
    ESurfaceBlend Blend = ESurfaceBlend::Opaque;
    float AlphaCutoff = .5f; // Masked uses Color.a times the base texture alpha
    FVec4 UVScaleOffset{1,1,0,0};
    FShaderFloat3 Emission{};
    FShaderFloat3 ShadowTint{.25f,.25f,.35f};
    FSurfaceImage ORM{}, EmissionMap{}; // linear multipliers on AO/roughness/metal and emission
    FMaterialSurfaceProgram Program{};
    FVec4 Custom0{}, Custom1{};
    // Ordered by the shader's SampleGrad/SampleLevel and GetValue indices.
    std::vector<FSurfaceImage> Samples{};
    std::vector<FShaderFloat4> Values{};
    FLandscapeKey Landscape{}; // Empty for ordinary surfaces and unpainted terrain.
    // Per-control component requirements are rechecked after author bindings.
    std::vector<std::uint8_t> LandscapeMasks{};

    // Named assignment for a compiled source. The definition is frozen
    // before attachment. Missing fields are rejected by program validation.
    [[nodiscard]] bool Bind(std::string_view Name, FSurfaceImage Image)
    {
        if (Landscape.IsValid() && Name.starts_with("TerrainWeight")) return false;
        const auto* Field = Program.Find(Name);
        if (!Field || Field->Type != EMaterialInput::Texture2D || Field->Index >= Program.TextureCount
            || !Image.Texture.IsValid()) return false;
        Samples.resize(Program.TextureCount);
        Samples[Field->Index] = Image;
        return true;
    }
    [[nodiscard]] bool Bind(std::string_view Name, FShaderFloat4 Value)
    {
        const auto* Field = Program.Find(Name);
        if (!Field || !Field->IsValue()) return false;
        const auto Count = Program.Inputs().Values;
        if (Field->Index >= Count) return false;
        Values.resize(Count, FShaderFloat4{NAN,NAN,NAN,NAN});
        Values[Field->Index] = Value;
        return true;
    }
};

[[nodiscard]] inline std::vector<FLandscapeBinding> CollectLandscapeBindings(std::span<const FSurface> Surfaces)
{
    std::vector<FLandscapeBinding> Bindings;
    for (const auto& S : Surfaces)
        if (S.Landscape != FLandscapeKey{}) Bindings.push_back({S.Landscape, S.Material});
    return Bindings;
}

inline FMaterialSilhouettes CollectSilhouettes(std::span<const FSurface> Surfaces)
{
    FMaterialSilhouettes Table;
    for (const auto& S : Surfaces)
        if (Table.Add(S.Program.Silhouette) == UINT32_MAX)
        {
            // Preserve invalid input for callers that validate before compilation.
            Table.Programs.push_back(S.Program.Silhouette);
            break;
        }
    return Table;
}
} // namespace Maho::GPUDriven
