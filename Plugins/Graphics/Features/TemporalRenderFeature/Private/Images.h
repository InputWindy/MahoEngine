// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RHI/IRHI.h>

namespace Maho::Temporal::Detail
{
inline constexpr auto ColorFormat = ERHIFormat::R16G16B16A16_SFloat;

[[nodiscard]] inline FRHITextureDesc ColorImage(FRHIExtent2D Grid) noexcept
{
    using U = ERHITextureUsage;
    return {Grid.Width, Grid.Height, 1, ColorFormat,
        U::ColorAttachment | U::Sampled | U::TransferSrc, "Temporal.Color"};
}

[[nodiscard]] inline FRHITextureDesc DepthImage(FRHIExtent2D Grid) noexcept
{
    using U = ERHITextureUsage;
    return {Grid.Width, Grid.Height, 1, ERHIFormat::R32_SFloat,
        U::ColorAttachment | U::Sampled, "Temporal.Depth"};
}
} // namespace Maho::Temporal::Detail
