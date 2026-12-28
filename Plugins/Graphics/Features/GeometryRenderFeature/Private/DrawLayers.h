// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/View.h>

namespace Maho::GPUDriven::Private
{
// The union of layer masks is valid only within one purpose. Taking the
// union of layer and purpose independently invents matches between items
// in the same batch and can bind resources meant only for other views.
struct FDrawLayers
{
    using E = Gameplay::ERenderParticipation;
    std::uint32_t Main{}, Capture{}, Shadow{}, GI{};

    void Include(const FCandidate& Item) noexcept
    {
        if (Item.Intent.Allows(E::MainView)) Main |= Item.VisibilityMask;
        if (Item.Intent.Allows(E::Capture)) Capture |= Item.VisibilityMask;
        if (Item.Intent.Allows(E::CastShadow)) Shadow |= Item.VisibilityMask;
        if (Item.Intent.Allows(E::ContributeGI)) GI |= Item.VisibilityMask;
    }
    [[nodiscard]] std::uint32_t For(E Purpose) const noexcept
    {
        switch (Purpose)
        {
        case E::MainView: return Main;
        case E::Capture: return Capture;
        case E::CastShadow: return Shadow;
        case E::ContributeGI: return GI;
        default: return 0;
        }
    }
};
} // namespace Maho::GPUDriven::Private
