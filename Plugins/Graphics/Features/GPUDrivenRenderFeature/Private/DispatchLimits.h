// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderFramework/RenderRequirements.h>

namespace Maho::GPUDriven
{
// Only the selected view knows whether the kernel is needed and its extent.
// Match RDG Dispatch2D using the shader declaration, including partial groups.
template<class S>
[[nodiscard]] bool FitsDispatch2D(const FResolvedRenderCaps& Caps, FRHIExtent2D Extent)
{
    constexpr auto Group = S::GroupSize;
    static_assert(Group.X && Group.Y && Group.Z == 1);
    if (!Extent.Width || !Extent.Height) return false;
    FRenderRequirements R{};
    R.MinComputeWorkGroupSize = {Group.X, Group.Y, 1};
    R.MinComputeWorkGroupInvocations = Group.X * Group.Y;
    R.MinComputeWorkGroupCount = {1 + (Extent.Width - 1) / Group.X, 1 + (Extent.Height - 1) / Group.Y, 1};
    return CheckRenderRequirements(R, Caps);
}
} // namespace Maho::GPUDriven
