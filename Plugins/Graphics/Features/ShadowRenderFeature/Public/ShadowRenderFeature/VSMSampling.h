// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderFramework/RenderRequirements.h>
#include <ShadowRenderFeature/Sampling.h>
#include <VirtualShadowMap/Sampling.h>

#include <array>
#include <cstdint>
#include <memory>

namespace Maho { struct FRenderFrameContext; }

namespace Maho::Shadow
{
// The page table and physical depth pool stay in the virtual sampling
// contract. Consumers copy the parameter block during pass declaration.
class FVSMSampling final
{
public:
    using FParameters = VirtualShadow::FSamplingInputs;

    static constexpr FRenderRequirements Requirements = []
    {
        FRenderRequirements R{};
        R.MinTextureDimension2D = VirtualShadow::PageSize;
        R.MinUniformBufferRange = VirtualShadow::SamplingRows * sizeof(FShaderFloat4);
        R.MinStorageBufferRange = VirtualShadow::TableStride * sizeof(std::uint32_t);
        return R;
    }();

    [[nodiscard]] static const char* Source();
    [[nodiscard]] const FParameters& GetParameters() const noexcept { return Inputs; }
    [[nodiscard]] bool IsEnabled() const noexcept { return GraphId != 0; }
    [[nodiscard]] bool IsValidFor(const FRDGGraphView&) const noexcept;
    [[nodiscard]] bool MatchesLocalLight(std::uint32_t FirstProjection, ELocal Kind,
        const FShaderFloat3& Position, float Radius) const noexcept;

private:
    friend bool BindSampling(const FRenderFrameContext&, const VirtualShadow::FVirtualShadows&, FVSMSampling&);
    struct FLocalKey
    {
        FShaderFloat4 Params{};
        ELocal Kind{};
    };
    using FLocalTable = std::array<FLocalKey, VirtualShadow::MaxSamplingProjections>;

    FParameters Inputs{};
    std::uint64_t GraphId = 0;
    // Only local emitters need validation keys. Never retain the producer's
    // spans or duplicate the matrices, page tables or atlas.
    std::shared_ptr<const FLocalTable> Locals;
};

// Driver thread, once per packet. The source spans are borrowed during this
// call only. External resources must survive GPU retirement. On failure or
// allocation exception the caller must abandon the graph. Out remains unchanged.
[[nodiscard]] bool BindSampling(const FRenderFrameContext&, const VirtualShadow::FVirtualShadows&, FVSMSampling& Out);
} // namespace Maho::Shadow
