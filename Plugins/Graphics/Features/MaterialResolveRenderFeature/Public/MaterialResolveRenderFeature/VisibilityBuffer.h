// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <GPUDriven/View.h>
#include <GPUDriven/Visibility.h>
#include <Material/MaterialTemplates.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace Maho::GPUDriven
{
// One entry per scene material in selection order. Slot is the untagged
// material-service slot. Program is one-based, or zero for static raster.
// Masked surfaces use direct draws and must supply zero here. Slots with
// resources are unique. Textures are device slots for opaque displacement.
// ResolveProgram is independent of the displacement program. Use a dense,
// zero-based program index for opaque rows, UINT32_MAX for direct-only rows.
struct FVisibilityMaterialRow
{
    std::uint32_t Slot{}, Program{};
    std::span<const std::uint32_t> Textures{};
    std::span<const FShaderFloat4> Values{};
    std::uint32_t ResolveProgram{};
};

// The driver supplies these immutable rows once at attachment. Compilation
// consumes the table and rows synchronously and owns the sparse mapping.
struct FVisibilityMaterials;
[[nodiscard]] std::shared_ptr<const FVisibilityMaterials> CompileVisibilityMaterials(
    const FRenderContext&, const FMaterialSilhouettes&, std::span<const FVisibilityMaterialRow>, std::string& Error);

// The provider uploads MaterialCount tagged slots followed by ProgramRemap
// verbatim. The first words must identify the slots passed to compilation,
// with only bits 30 and 31 reserved for selection. Remap is borrowed from
// the attachment. It contains the optional opaque displacement table,
// then a program-ordered slot list and its group boundaries for split draws.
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

// One representative material instance and its exact layout per compiled
// surface program. Draws reference physical instance slots within the shared
// material table, so parameter-only variation never selects another PSO.
struct FVisibilityProgram
{
    FMaterialInstanceHandle Instance;
    FMaterialPassBindingLayout Layout;
};

struct FVisibilityInputs
{
    IMaterialService& Material;
    std::span<const FVisibilityProgram> ResolvePrograms;
    FRDGBufferHandle Globals, Table, Objects, Vertices, Indices;
    std::span<const FRDGTextureHandle> Textures;
    bool Load = false;
    std::uint32_t MaxRigidCorners = 0;
    FRDGRenderTargetBindingSlots Targets{};
    FRDGBufferHandle Motion{};
    const FVisibilityMaterials* Programs{};
    FRDGBufferHandle SelectionRows{};
    // Unique indices into Textures covering every active opaque displacement
    // sample. The caller owns the slot-to-image mapping and lifetime.
    std::span<const std::size_t> DisplacementImageIndices{};
    // Ascending unique indices into ResolvePrograms for this scene's rigid
    // opaque candidates, before GPU culling. An empty list has no draws.
    // The provider retains this set with its validated candidate buffer.
    std::span<const std::uint32_t> ActiveResolvePrograms{};
    float PreviousMaterialTime{}; // Supplied by geometry from the accepted scene.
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
