// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/View.h>
#include <MaterialResolveRenderFeature/VisibilityBuffer.h>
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
    MAHO_SHADER_VALUE(FShaderFloat4, MaterialTimes)
    MAHO_SHADER_VALUE(FShaderFloat4, MaterialEye)
MAHO_END_SHADER_PARAMETERS()

MAHO_BEGIN_SHADER_PARAMETERS(FOpaqueParameters)
    MAHO_INCLUDE_SHADER_PARAMETERS(FPassParameters, View)
    MAHO_READ_BUFFER(VisibleRows)
MAHO_END_SHADER_PARAMETERS()

MAHO_BEGIN_SHADER_PARAMETERS(FVelocityOpaqueParameters)
    MAHO_INCLUDE_SHADER_PARAMETERS(FOpaqueParameters, Base)
    MAHO_UNIFORM_BUFFER(MotionView, 9)
MAHO_END_SHADER_PARAMETERS()

static_assert(sizeof(FPassParameters) == 112 && offsetof(FPassParameters, Sun) == 64);
static_assert(GetShaderFields<FPassParameters>().size() == 4 && GetShaderFields<FOpaqueParameters>().size() == 5);

template<bool Clip>
inline constexpr auto DepthFetch = Clip ? EQuantizedFetch::PositionUV : EQuantizedFetch::Position;

enum class EDepthPath { Position, Displaced, Masked };

// Driver-only. The framework owns the material lease for the entire attachment.
// Material rows map to programs. Each distinct shader has its own layouts and jobs.
class FPrograms final
{
public:
    FPrograms() = default;
    FPrograms(const FPrograms&) = delete;
    FPrograms& operator=(const FPrograms&) = delete;

    [[nodiscard]] bool Initialize(const FRenderContext& Context, std::span<const FSurface> Surfaces, std::string& Error,
        const Translucency::FPass* TranslucentPass, bool Resolve, bool Velocity, MaterialLighting::FModels Models);
    [[nodiscard]] const Translucency::FPass* Transparency() const noexcept { return BlendPass; }
    [[nodiscard]] auto PayloadCount() const noexcept { return Attributes; }
    [[nodiscard]] auto ShadingSignature() const noexcept { return Signature; }
    [[nodiscard]] EMaterialPermutationState GetState(FMaterialCompileDiagnostic* Diagnostic) const;
    [[nodiscard]] bool SetSurfaceData(FAssetGuid Id, FVec4 Custom0, FVec4 Custom1);
    // Surface-only inputs can change between declarations. Displacement and
    // coverage share immutable rows with visibility, history and shadow caches.
    [[nodiscard]] bool SetSurfaceValue(FAssetGuid Id, std::uint32_t Index, FVec4 Value);
    [[nodiscard]] bool SetSurfaceValue(FAssetGuid Id, std::string_view Name, FVec4 Value);
    [[nodiscard]] FRHIPipelineHandle Pipeline(std::uint32_t Program, EGeometry Geometry, const FRHIRenderTargetLayout& Targets,
        ERHICompareOp Compare, EDepthPath Path, bool Translucent) const;
    [[nodiscard]] const FMaterialPassBindingLayout& Bindings(std::uint32_t Program, EGeometry Geometry,
        bool Depth, EDepthPath Path, bool Blended) const
    {
        const auto& P = Compiled.at(Program);
        if (Blended) return P.BlendedLayouts.at(static_cast<std::size_t>(Geometry));
        if (Depth && SkinWithoutUV(Program, Geometry, Path)) return *SkinChannelLayout;
        return P.Layouts.at(static_cast<std::size_t>(Geometry) + (Depth ? (Path != EDepthPath::Position ? 8u : 4u) : 0u));
    }
    [[nodiscard]] bool SkinWithoutUV(std::uint32_t Program, EGeometry Geometry, EDepthPath Path) const
    {
        return Geometry == EGeometry::Skin && Path == EDepthPath::Displaced && Compiled.at(Program).SkinChannelsOnly;
    }
    [[nodiscard]] std::span<const std::uint32_t> ProgramIds() const noexcept { return RowPrograms; }
    [[nodiscard]] std::span<const FVisibilityProgram> ResolvePrograms() const noexcept { return ResolveTable; }
    [[nodiscard]] std::uint32_t ResolveIndex(std::uint32_t Program) const { return Compiled.at(Program).ResolveIndex; }
    [[nodiscard]] std::size_t ProgramCount() const noexcept { return Compiled.size(); }
    [[nodiscard]] bool Displaced(std::uint32_t Program) const { return Compiled.at(Program).Displaced; }
    [[nodiscard]] bool UsesInstanceWord(std::uint32_t Program) const { return Compiled.at(Program).InstanceWord; }
    [[nodiscard]] std::span<const ESurfaceOutput> TextureStages(std::uint32_t Program) const
    {
        return Compiled.at(Program).TextureStages;
    }
    [[nodiscard]] std::span<const std::uint32_t> Slots() const noexcept { return Rows; }
    [[nodiscard]] const FVisibilityMaterials* Visibility() const { return Raster.get(); }
    [[nodiscard]] std::span<const std::uint32_t> SilhouetteRemap() const noexcept;
    [[nodiscard]] IMaterialService& Service() const { return *Material; }
    [[nodiscard]] bool Release(const FRenderContext& Context) noexcept;
    void OnDeviceFault() noexcept;

private:
    bool Register(std::span<const FSurface> Surfaces, std::string& Error, bool Resolve, MaterialLighting::FModels Models);
    std::uint32_t Attributes = 0;
    FMaterialHash128 Signature{};

    IMaterialService* Material = nullptr;
    const Translucency::FPass* BlendPass = nullptr;
    struct FCompiled
    {
        FMaterialHandle Master{};
        FMaterialInstanceHandle Instance{};
        std::array<FMaterialPassBindingLayout,12> Layouts{};
        std::array<FMaterialPassBindingLayout,4> BlendedLayouts{};
        std::vector<ESurfaceOutput> TextureStages;
        std::uint32_t ResolveIndex=UINT32_MAX;
        bool Opaque{}, Masked{}, Blended{}, Displaced{}, Position{}, SkinChannelsOnly{}, InstanceWord{};
    };
    std::vector<FCompiled> Compiled;
    std::vector<std::uint32_t> RowPrograms;
    std::vector<FVisibilityProgram> ResolveTable;
    std::uint32_t PositionProgram=UINT32_MAX;
    bool bVelocity = false, bOpaqueWPO = false;
    std::shared_ptr<const FVisibilityMaterials> Raster;
    std::vector<FMaterialInstanceHandle> Instances;
    struct FAuthored
    {
        FMaterialInstanceHandle Instance{};
        std::uint32_t FirstEditable{}, Count{};
        // Backed by the owning attachment's immutable surface vector.
        const FMaterialSurfaceProgram* Definition{};
    };
    std::unordered_map<FAssetGuid, FAuthored, FAssetGuidHasher> Authored;
    std::vector<std::uint32_t> Rows;
    std::size_t RegisteredFactories = 0;
    std::unique_ptr<FMaterialPassBindingLayout> SkinChannelLayout;
    bool RegisteredShading = false, RegisteredPass = false, RegisteredTranslucent = false;
    bool RegisteredDepth = false, RegisteredDepthClip = false, RegisteredDisplaced = false;
    bool RegisteredResolve = false, RegisteredPulling = false;
};
} // namespace Maho::GPUDriven
