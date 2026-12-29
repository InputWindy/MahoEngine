// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <AnimationFeature/AnimationFeature.h>
#include <RenderFeature/RenderFeature.h>

namespace Maho::Gameplay
{
/// Pass to the render feature constructor. Animation must be attached to the
/// same world and live through render detachment. Allocation may throw.
/// Use the same entity's FAnimationComponent and the mesh's AnimationSkeleton.
[[nodiscard]] std::unique_ptr<ISkeletalPoseSource> MakeAnimationSkin(const FAnimationFeature& Animation);
} // namespace Maho::Gameplay
