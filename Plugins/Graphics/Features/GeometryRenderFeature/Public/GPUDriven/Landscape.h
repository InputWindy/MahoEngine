// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/Surface.h>
#include <Material/Landscape.h>

namespace Maho::GPUDriven
{
namespace LandscapeDetail
{
[[nodiscard]] constexpr unsigned LinearMask(ERHIFormat Format) noexcept
{
    switch (Format)
    {
    case ERHIFormat::R8_UNorm:
    case ERHIFormat::R16_SFloat:
    case ERHIFormat::R32_SFloat: return 1;
    case ERHIFormat::R16G16_SFloat:
    case ERHIFormat::BC5_UNorm: return 3;
    case ERHIFormat::BC1_UNorm: return 7;
    case ERHIFormat::R8G8B8A8_UNorm:
    case ERHIFormat::B8G8R8A8_UNorm:
    case ERHIFormat::R16G16B16A16_SFloat:
    case ERHIFormat::BC7_UNorm:
    case ERHIFormat::ETC2_R8G8B8A8_UNorm:
    case ERHIFormat::ASTC_4x4_UNorm:
    case ERHIFormat::ASTC_6x6_UNorm: return 15;
    default: return 0;
    }
}
// Validate again on attachment. A surface can be copied, edited or loaded
// from a file after construction, including through its public Samples array.
[[nodiscard]] inline bool ValidPaint(const FSurface& S)
{
    if (S.LandscapeMasks.empty()) return S.Landscape == FLandscapeKey{};
    if (!S.Landscape.IsValid() || S.LandscapeMasks.size() > S.Program.TextureCount) return false;
    for (std::size_t I = 0; I < S.LandscapeMasks.size(); ++I)
    {
        const auto* Field = S.Program.Find("TerrainWeight" + std::to_string(I));
        if (!Field || Field->Type != EMaterialInput::Texture2D || !Field->Surface
            || Field->Coverage || Field->Position || Field->Vertex || Field->Index >= S.Samples.size()) return false;
        const auto& Image = S.Samples[Field->Index];
        if (!S.LandscapeMasks[I] || (S.LandscapeMasks[I] & ~LinearMask(Image.Desc.Format))
            || !Image.Texture.IsValid() || Image.BindlessIndex == KInvalidBindlessIndex
            || !Image.Desc.Width || !Image.Desc.Height || !HasFlag(Image.Desc.Usage, ERHITextureUsage::Sampled))
            return false;
    }
    return !S.Program.Find("TerrainWeight" + std::to_string(S.LandscapeMasks.size()));
}
} // namespace LandscapeDetail

// Build once per immutable (material, weightmap) pair. Supply finite linear
// weights with a clamp sampler. No texture ownership transfers. Bind the
// authored values and detail images on the returned surface before attaching.
[[nodiscard]] inline std::optional<FSurface> MakeLandscapeSurface(
    const FLandscapeProgram& Source, FLandscapeKey Key, FAssetGuid Instance,
    std::span<const FSurfaceImage> Controls, std::string& Error)
{
    Error.clear();
    if (!Instance.IsValid() || !Key.IsValid() || Controls.empty()
        || Controls.size() != Source.Controls.size() || !Source.Program.IsValid())
    {
        Error = "Invalid landscape identity, program or weightmap count";
        return {};
    }
    FSurface Surface;
    Surface.Material = Instance;
    Surface.Landscape = Key;
    Surface.Program = Source.Program;
    Surface.Samples.resize(Source.Program.TextureCount);
    for (std::size_t I = 0; I < Controls.size(); ++I)
    {
        const auto& Slot = Source.Controls[I];
        const auto* Field = Source.Program.Find("TerrainWeight" + std::to_string(I));
        if (!Field || Field->Type != EMaterialInput::Texture2D || Field->Index != Slot.TextureSlot
            || Slot.TextureSlot >= Surface.Samples.size())
        {
            Error = "Invalid landscape weight slot at image " + std::to_string(I);
            return {};
        }
        Surface.LandscapeMasks.push_back(Slot.Mask);
        Surface.Samples[Slot.TextureSlot] = Controls[I];
    }
    if (!LandscapeDetail::ValidPaint(Surface))
    {
        Error = "Invalid landscape weight texture or absent linear channels";
        return {};
    }
    return Surface;
}
} // namespace Maho::GPUDriven
