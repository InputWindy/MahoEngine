// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Asset/AssetTypes.h>

namespace Maho
{

/// Requests are sampled at tick boundaries. Multiple edits collapse to one final request.
/// Use FAudioFeature::PlayOneShot for separate actions. Increment Request to replay, including when
/// removing and re-adding the same component between ticks. Loop and attenuation are
/// creation settings. World position for spatial sources comes from FWorldTransform2DComponent.
struct FAudioSourceComponent
{
    FAssetGuid Clip{};
    std::uint32_t Request = 0;
    float Volume = 1.0f;
    float Pitch = 1.0f;
    float Pan = 0.0f;
    float MinDistance = 8.0f;
    float MaxDistance = 64.0f;
    std::uint8_t Priority = 128;
    bool bPlay = true;
    bool bLoop = false;
    bool bSpatial2D = false;
};

/// Exactly one active listener with a world transform is required for spatial playback.
struct FAudioListenerComponent
{
    bool bEnabled = true;
};

static_assert(std::is_trivially_copyable_v<FAudioSourceComponent>);
static_assert(std::is_trivially_copyable_v<FAudioListenerComponent>);

} // namespace Maho
