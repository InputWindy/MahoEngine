// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/Backend.h>

#include <span>
#include <utility>
#include <variant>
#include <vector>

namespace Maho::Gameplay
{
/// Pins the scene for all bone spans. Build once per accepted snapshot and
/// keep alive through GPUDriven::IBackend::Build. External ID-only proxies
/// still need project-supplied pose sources. Construction can allocate.
class FAnimationSkinSources
{
public:
    explicit FAnimationSkinSources(FRenderSceneSnapshot Snapshot) : Scene(std::move(Snapshot))
    {
        if (!Scene) { return; }
        for (const auto& Page : Scene->Pages)
        {
            for (const auto& Proxy : Page->Proxies)
            {
                const auto* Skin = std::get_if<FSkeletalMeshProxy>(&Proxy.Payload);
                if (!Skin || !Skin->Palette) { continue; }
                const auto& P = *Skin->Palette;
                Views.push_back({P.Pose, P.Revision, P.Skeleton, P.Bones});
            }
        }
    }

    [[nodiscard]] FRenderSceneSnapshot Snapshot() const noexcept { return Scene; }
    [[nodiscard]] std::span<const GPUDriven::FPoseSource> Poses() const & noexcept { return Views; }
    std::span<const GPUDriven::FPoseSource> Poses() const && = delete;

private:
    const FRenderSceneSnapshot Scene;
    std::vector<GPUDriven::FPoseSource> Views;
};
} // namespace Maho::Gameplay
