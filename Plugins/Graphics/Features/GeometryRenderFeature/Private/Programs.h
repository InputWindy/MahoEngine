// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/View.h>
#include <Material/VertexFactories.h>
#include <TranslucencyRenderFeature/TranslucencyRenderFeature.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <unordered_map>
#include <vector>

namespace Maho::GPUDriven
{
struct FVisibilityMaterials;

// A single visibility indirection maps compacted draws to stable object and material rows.
MAHO_BEGIN_SHADER_PARAMETERS(FPassParameters)
    MAHO_SHADER_VALUE(FShaderMatrix4, ViewProjection)
    MAHO_SHADER_VALUE(FShaderFloat4, Sun)
    MAHO_SHADER_VALUE(FShaderFloat2, MaterialTimes)
MAHO_END_SHADER_PARAMETERS()

MAHO_BEGIN_SHADER_PARAMETERS(FOpaqueParameters)
    MAHO_INCLUDE_SHADER_PARAMETERS(FPassParameters, View)
    MAHO_READ_BUFFER(VisibleRows)
MAHO_END_SHADER_PARAMETERS()

MAHO_BEGIN_SHADER_PARAMETERS(FVelocityOpaqueParameters)
    MAHO_INCLUDE_SHADER_PARAMETERS(FOpaqueParameters, Base)
    MAHO_UNIFORM_BUFFER(MotionView, 8)
MAHO_END_SHADER_PARAMETERS()

static_assert(sizeof(FPassParameters) == 88 && offsetof(FPassParameters, Sun) == 64);
static_assert(GetShaderFields<FPassParameters>().size() == 3 && GetShaderFields<FOpaqueParameters>().size() == 4);

template<bool Clip>
inline constexpr auto DepthFetch = Clip ? EQuantizedFetch::PositionUV : EQuantizedFetch::Position;

enum class EDepthPath { Position, Displaced, Masked };

// Driver-only. The framework owns the material lease for the entire attachment.
// One master per attachment. The permutation count is independent of the number of instances.
class FPrograms final
{
public:
    FPrograms() = default;
    FPrograms(const FPrograms&) = delete;
    FPrograms& operator=(const FPrograms&) = delete;

    [[nodiscard]] bool Initialize(const FRenderContext& Context, std::span<const FSurface> Surfaces, std::string& Error,
        const Translucency::FPass* TranslucentPass, bool Resolve, bool Velocity);
    [[nodiscard]] const Translucency::FPass* Transparency() const noexcept { return BlendPass; }
    [[nodiscard]] EMaterialPermutationState GetState(FMaterialCompileDiagnostic* Diagnostic) const;
    [[nodiscard]] bool SetSurfaceData(FAssetGuid Id, FVec4 Custom0, FVec4 Custom1);
    [[nodiscard]] FRHIPipelineHandle Pipeline(EGeometry Geometry, const FRHIRenderTargetLayout& Targets,
        ERHICompareOp Compare, EDepthPath Path, bool Translucent) const;
    [[nodiscard]] const FMaterialPassBindingLayout& Bindings(EGeometry Geometry, bool Depth, bool Clip, bool Blended) const
    {
        if (Blended) return BlendedLayouts.at(static_cast<std::size_t>(Geometry));
        return Layouts.at(static_cast<std::size_t>(Geometry) + (Depth ? (Clip ? 8u : 4u) : 0u));
    }
    [[nodiscard]] std::span<const std::uint32_t> Slots() const noexcept { return Rows; }
    [[nodiscard]] const FVisibilityMaterials* Visibility() const { return Raster.get(); }
    [[nodiscard]] std::span<const std::uint32_t> SilhouetteRemap() const noexcept;
    [[nodiscard]] IMaterialService& Service() const { return *Material; }
    [[nodiscard]] FMaterialInstanceHandle Instance() const { return Instances.front(); }
    [[nodiscard]] bool Release(const FRenderContext& Context) noexcept;
    void OnDeviceFault() noexcept;

private:
    bool Register(std::span<const FSurface> Surfaces, std::string& Error, bool Resolve);

    IMaterialService* Material = nullptr;
    const Translucency::FPass* BlendPass = nullptr;
    FMaterialHandle Master{};
    std::array<FMaterialPassBindingLayout, 12> Layouts{};
    std::array<FMaterialPassBindingLayout, 4> BlendedLayouts{};
    bool bVelocity = false, bOpaqueWPO = false;
    std::shared_ptr<const FVisibilityMaterials> Raster;
    std::vector<FMaterialInstanceHandle> Instances;
    std::unordered_map<FAssetGuid, FMaterialInstanceHandle, FAssetGuidHasher> Authored;
    std::vector<std::uint32_t> Rows;
    std::size_t RegisteredFactories = 0;
    bool RegisteredPass = false, RegisteredTranslucent = false;
    bool RegisteredDepth = false, RegisteredDepthClip = false, RegisteredDisplaced = false;
    bool RegisteredResolve = false, RegisteredPulling = false;
};
} // namespace Maho::GPUDriven
