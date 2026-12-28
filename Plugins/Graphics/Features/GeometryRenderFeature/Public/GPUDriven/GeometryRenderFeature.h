// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include <GPUDriven/View.h>
#include <tuple>
#include <type_traits>
#include <utility>

namespace Maho::Translucency { struct FPass; struct FOutput; }

namespace Maho::GPUDriven
{
class FGeometryBackend;
struct FSelectionInputs;
struct FRasterSource;
struct FResolvedViews;
// The slot owner publishes per-view draw inputs. A disabled material
// permutation is not registered with IMaterial, even on a capable GPU.
template<class TTransparency = void, bool Resolve = true, bool Velocity = false, class TShading = FStandardShading>
struct TGeometryTraits
{
    using FShading = TShading;
    static constexpr auto PayloadCount = MaterialLighting::PayloadCount(TShading::Models);
    static_assert(PayloadCount <= FGBuffer::MaxAttributes - static_cast<unsigned>(Velocity),
        "GBuffer payload exceeds the RHI attachment limit");
    using FInput = FView;
    using FOutput = FSelectionInputs;
    using FBackend = FGeometryBackend;
    using FCompletion = std::conditional_t<std::is_void_v<TTransparency>, std::tuple<FResolvedViews>,
        std::tuple<FResolvedViews, Translucency::FOutput>>;
    using FProduces = std::conditional_t<std::is_void_v<TTransparency>, std::tuple<FOutput, FRasterSource, TResolveMode<Resolve>, TShadingMode<TShading>>,
        std::tuple<FOutput, FRasterSource, TResolveMode<Resolve>, TShadingMode<TShading>, TTransparency>>;
    static constexpr bool bResolve = Resolve;
    // Velocity precedes any optional attributes. Its projection is graph-local.
    static constexpr bool bVelocity = Velocity;
    static const Translucency::FPass* Pass()
    {
        if constexpr (std::is_void_v<TTransparency>) return nullptr;
        else return TTransparency::MaterialPass();
    }
    static constexpr std::string_view Name = "Geometry.GPUResident";
    static constexpr std::int32_t Order = 0;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements = []
    {
        FRenderRequirements R{};
        R.Material = true;
        R.ShaderCompiler = true;
        R.Bindless = true;
        R.MultiDrawIndirect = true;
        R.DrawIndirectCount = true;
        R.DrawIndirectFirstInstance = true;
        R.ReverseZ = true;
        R.DepthFormat = ERHIFormat::D32_SFloat;
        R.SampleCount = ERHISampleCount::Count1;
        R.ShaderFormat = ERHIShaderFormat::SpirV;
        R.MinIndirectDrawCount = 1;
        R.MinColorAttachments = (Velocity ? 4 : 3) + PayloadCount;
        R.MinPushConstantBytes = Resolve ? 128 : 112;
        R.MinBindlessTextures = 1;
        R.MinComputeWorkGroupInvocations = 64;
        R.MinComputeWorkGroupSize = {64, 1, 1};
        R.MinComputeWorkGroupCount = {1, 1, 1};
        R.MinUniformBufferRange = Velocity ? 2*sizeof(FShaderMatrix4) + sizeof(FShaderFloat4) : sizeof(FMaterialGlobalConstants);
        R.MinStorageBufferRange = sizeof(FCandidate);
        return R;
    }();
};

// One attachment per material service. Calls are serialized on the render
// framework driver. The implementing code must outlive the registration.
class FGeometryBackend : public IRenderFeature
{
protected:
    FGeometryBackend(std::vector<FSurface>, FRenderRequirements, const Translucency::FPass*, bool, bool, MaterialLighting::FModels);
public:
    ~FGeometryBackend() override;
    FGeometryBackend(const FGeometryBackend&) = delete;
    FGeometryBackend& operator=(const FGeometryBackend&) = delete;
    [[nodiscard]] FRenderRequirements GetRequirements() const noexcept override;
    [[nodiscard]] EMaterialPermutationState GetProgramState(FMaterialCompileDiagnostic* Diagnostic = nullptr) const;
    [[nodiscard]] bool IsReady() const { return GetProgramState() == EMaterialPermutationState::Ready; }
    // Render driver only. Call between graph declarations. One atomic
    // instance-data edit, no recompilation, texture or pipeline replacement.
    [[nodiscard]] bool SetSurfaceData(FAssetGuid Material, FVec4 Custom0, FVec4 Custom1);
    // Surface-only inputs can change between declarations. Displacement and
    // coverage share immutable rows with visibility, history and shadow caches.
    [[nodiscard]] bool SetSurfaceValue(FAssetGuid Id, std::uint32_t Index, FVec4 Value);
    [[nodiscard]] bool SetSurfaceValue(FAssetGuid Id, std::string_view Name, FVec4 Value);
    // Driver-only. Valid until the next attach attempt or destruction.
    [[nodiscard]] std::string_view GetAttachError() const noexcept;
    [[nodiscard]] bool WasReleased() const noexcept;
    bool OnAttach(const FRenderContext& Context) override;
    void OnRecord(const FRenderFrameContext& Context) override;
    // On the driver, pass each successful RenderFrame result immediately,
    // before the next declaration. No wait. Unconfirmed uploads are
    // repeated since the graph may have failed after admission.
    void Observe(const FRDGExecution& Execution) noexcept;
    void OnDetach(const FRenderContext& Context) noexcept override;
    void OnDeviceFault() noexcept override;
private:
    struct FState;
    std::unique_ptr<FState> State;
};

template<class TTraits>
class TGeometryRenderFeature final : public TTraits::FBackend
{
    using FBackend = typename TTraits::FBackend;
public:
    using FFeatureTraits = TTraits;
    explicit TGeometryRenderFeature(std::vector<FSurface> Surfaces)
        : FBackend(std::move(Surfaces), TTraits::Requirements, TTraits::Pass(), TTraits::bResolve, TTraits::bVelocity,
                   TTraits::FShading::Models) {}
    std::string_view GetName() const noexcept override { return TTraits::Name; }
    std::int32_t GetOrder() const noexcept override { return TTraits::Order; }
    bool IsRequired() const noexcept override { return TTraits::Required; }
};
} // namespace Maho::GPUDriven
