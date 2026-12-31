// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <AnimationFeature/IKFeature.h>
#include <GPUDriven/Backend.h>
#include <RenderFeature/RenderFeature.h>

namespace Maho::Gameplay
{
/// Capture at a completed gameplay tick, on the driver. Owns the exact pose
/// objects behind the scene's IK keys. Keep alive through GPUDriven::Build.
/// External pose sources are the caller's responsibility.
class FIKRenderSnapshot
{
public:
    template<class TGame>
    [[nodiscard]] static std::shared_ptr<const FIKRenderSnapshot> Capture(
        const TGame& Game, const FIKFeature& IK, const TRenderFeatureFor<TGame>& Render)
    {
        if (!Game.IsInitialized() || !Game.IsAtRest() || Game.GetLastTickResult() != EGameplayTickResult::Success
            || !Game.IsAttached(IK, &Game.GetRegistry()) || !Game.IsAttached(Render, &Game.GetRegistry())) return {};
        auto Scene = Render.Snapshot();
        if (!Scene) return {};
        auto Out = std::make_shared<FIKRenderSnapshot>();
        Out->Packet = Scene;
        for (const auto& Page : Scene->Pages)
        {
            for (const auto& Row : Page->Proxies)
            {
                const auto* Mesh = std::get_if<FSkeletalMeshProxy>(&Row.Payload);
                if (!Mesh || Mesh->Pose.High != FIKFeature::PoseNamespace) continue;
                const auto P = IK.GetPose(FEntity::Unpack(Row.Object));
                if (!P || P->Pose != Mesh->Pose || P->Revision != Mesh->PoseRevision
                    || P->Target.Mesh != Mesh->Mesh || P->Skin.empty()) return {};
                Out->Poses.push_back(P);
                Out->Sources.push_back({P->Pose, P->Revision, P->Target.Skeleton, P->Skin});
            }
        }
        return Out;
    }

    [[nodiscard]] FRenderSceneSnapshot Snapshot() const noexcept { return Packet; }
    [[nodiscard]] std::span<const GPUDriven::FPoseSource> PoseSources() const noexcept { return Sources; }

private:
    FRenderSceneSnapshot Packet;
    std::vector<FIKSnapshot> Poses;
    std::vector<GPUDriven::FPoseSource> Sources;
};
} // namespace Maho::Gameplay
