// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <GPUDriven/View.h>
#include <GPUDriven/Visibility.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace Maho::GPUDriven
{
// One entry per scene material in selection order. Slot is the untagged
// material-service slot. Program is one-based, or zero for static raster.
// Masked surfaces use direct draws and must supply zero here.
struct FVisibilityMaterialRow
{
    std::uint32_t Slot{}, Program{};
};

// The driver supplies these immutable rows once at attachment. Compilation
// consumes the table and rows synchronously and owns the sparse mapping.
struct FVisibilityMaterials;
[[nodiscard]] std::shared_ptr<const FVisibilityMaterials> CompileVisibilityMaterials(
    const FRenderContext&, const FMaterialSilhouettes&, std::span<const FVisibilityMaterialRow>, std::string& Error);

// The provider uploads MaterialCount tagged slots followed by ProgramRemap
// verbatim. The first words must identify the slots passed to compilation,
// with only bits 30 and 31 reserved for selection. Remap is borrowed from
// the attachment and is empty when no opaque vertex displacement is used.
struct FVisibilityRowLayout
{
    std::uint32_t MaterialCount{}, SlotCount{};
    std::span<const std::uint32_t> ProgramRemap{};

    [[nodiscard]] constexpr bool Fits(std::size_t Materials, std::uint64_t SelectionBytes,
                                      std::uint32_t InstanceCapacity) const noexcept
    {
        return MaterialCount && MaterialCount == Materials && SlotCount && SlotCount <= InstanceCapacity
            && SelectionBytes >= (std::uint64_t{MaterialCount} + ProgramRemap.size()) * sizeof(std::uint32_t);
    }
};
[[nodiscard]] FVisibilityRowLayout VisibilityRowLayout(const FVisibilityMaterials&) noexcept;

struct FVisibilityInputs
{
    IMaterialService& Material;
    FMaterialInstanceHandle Instance;
    FRDGBufferHandle Globals, Table, Objects, Vertices, Indices;
    std::span<const FRDGTextureHandle> Textures;
    bool Load = false;
    std::uint32_t MaxRigidCorners = 0;
    FRDGRenderTargetBindingSlots Targets{};
    FRDGBufferHandle Motion{};
    const FVisibilityMaterials* Programs{};
    FRDGBufferHandle SelectionRows{};
};

[[nodiscard]] const IMaterialVertexFactory& VisibilityFactory() noexcept;
[[nodiscard]] const IMaterialPassTemplate& VisibilityTemplate() noexcept;

class FVisibilityPasses
{
    struct FShaders;
    std::shared_ptr<const FShaders> Shaders;
public:
    [[nodiscard]] bool Initialize(const FRenderContext& Context, std::string& Error);
    [[nodiscard]] bool Record(const FRenderFrameContext& Context, const FView& View,
                              FOutput& Output, const FVisibilityInputs& Inputs) const;
};
} // namespace Maho::GPUDriven
