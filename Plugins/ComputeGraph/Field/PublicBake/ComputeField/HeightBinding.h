// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeField/Height.h>
#include <ComputeGraph/Graph.h>

namespace Maho::ComputeField
{
// Domain bridge to a graph. Prepare once per immutable delivery, then reuse
// the returned sample across views. Asset lookup uses the recipe digest.
// A threshold or another exact consumer depends on the actual float bits.
[[nodiscard]] inline Compute::TSample<FHeight> HeightBinding(const FSnapshot& Height)
{
    const auto Revision = SampleRevision(Height);
    if (!Revision) return {};
    return {Height, Revision, Height->Key.Step};
}
}
