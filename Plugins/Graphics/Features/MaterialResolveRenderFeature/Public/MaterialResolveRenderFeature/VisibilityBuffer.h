// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <GPUDriven/View.h>
#include <GPUDriven/Visibility.h>

#include <memory>
#include <string>

namespace Maho::GPUDriven
{
struct FVisibilityInputs
{
    IMaterialService& Material;
    FMaterialInstanceHandle Instance;
    FRDGBufferHandle Globals, Table, Objects, Vertices, Indices;
    std::span<const FRDGTextureHandle> Textures;
    bool Load = false;
    std::span<const std::uint32_t> MaterialRows{};
    std::uint32_t MaxRigidCorners = 0;
    FRDGRenderTargetBindingSlots Targets{};
    FRDGBufferHandle Motion{};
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
