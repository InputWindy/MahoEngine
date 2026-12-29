// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Asset/AssetTypes.h>

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace Maho
{

/// A clip or loop-mode change plays from StartSeconds. Changing only StartSeconds seeks.
/// BlendSeconds applies when switching clips. Rate and pause can be changed during playback.
/// Increment Request to restart explicitly, including a remove/add between two ticks.
struct FAnimationComponent
{
    FAssetGuid Clip{};
    double StartSeconds = 0;
    double BlendSeconds = 0;
    float Rate = 1;
    std::uint32_t Request = 0;
    bool bLoop = true;
    bool bPaused = false;

    // Read after the feature tick. Bone pose data is copied separately on request.
    bool bFinished = false;
    bool bHasSprite = false;
    double TimeSeconds = 0;
    std::size_t BoneCount = 0;
    std::uint32_t SpriteFrame = 0;
    float BlendAlpha = 1;
    std::uint64_t PoseRevision = 0; // Readback only, scoped to a live instance.
};

static_assert(std::is_trivially_copyable_v<FAnimationComponent>);
} // namespace Maho
