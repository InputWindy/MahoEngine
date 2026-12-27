// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderFramework/IRenderFeature.h>

#include <memory>

namespace Maho::GPUDriven
{
// Independent declaration steps. The project chooses the set. Each step
// consumes this graph's FView / FCaptures and the matching FRenderViews.
// No stage takes ownership of the external providers or of a display target.
class FShadowRenderFeature final : public IRenderFeature
{
public:
    std::string_view GetName() const noexcept override { return "GPUDriven.Shadow"; }
    std::int32_t GetOrder() const noexcept override { return 100; }
    bool IsRequired() const noexcept override { return true; }
    void OnRecord(const FRenderFrameContext&) override;
};

// Only deferred views request this step. The unlit / direct path already
// produced scene light. No tonemapping is performed here.
class FDeferredLightingRenderFeature final : public IRenderFeature
{
public:
    FDeferredLightingRenderFeature();
    ~FDeferredLightingRenderFeature() override;
    std::string_view GetName() const noexcept override { return "GPUDriven.DeferredLighting"; }
    std::int32_t GetOrder() const noexcept override { return 200; }
    bool IsRequired() const noexcept override { return true; }
    bool OnAttach(const FRenderContext&) override;
    void OnRecord(const FRenderFrameContext&) override;
    void OnDetach(const FRenderContext&) noexcept override;
    void OnDeviceFault() noexcept override;
private:
    std::unique_ptr<class FLightingPasses> Passes;
};

// Loads the most recently published scene colour and read-only scene depth.
// The project can insert sky and other scene effects before this step.
class FTranslucencyRenderFeature final : public IRenderFeature
{
public:
    std::string_view GetName() const noexcept override { return "GPUDriven.Translucency"; }
    std::int32_t GetOrder() const noexcept override { return 400; }
    bool IsRequired() const noexcept override { return true; }
    void OnRecord(const FRenderFrameContext&) override;
};
} // namespace Maho::GPUDriven
