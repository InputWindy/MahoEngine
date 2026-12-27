// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/Lighting.h>
#include <RenderFramework/IRenderFeature.h>
#include <RenderFramework/RenderResources.h>

#include <memory>
#include <string>

namespace Maho::GPUDriven
{
struct FView;


// Driver-only. The feature owns immutable programs. All graph resources and
// the lifetime of this view are local to Record. No history or pending work
// escapes the graph.
class FLightingPasses final
{
public:
    FLightingPasses() = default;
    [[nodiscard]] bool Initialize(const FRenderContext&, std::string& Error);
    [[nodiscard]] bool Record(const FRenderFrameContext&, const FView&, const FRenderViewResources&,
        FRDGTextureHandle FinalColor, FLightingOutput&) const;
private:
    struct FPrograms;
    std::shared_ptr<const FPrograms> Programs;
};
} // namespace Maho::GPUDriven
