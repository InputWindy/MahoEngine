// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include <VisibilityRenderFeature/VisibilityRenderFeature.h>
#include "SpatialCull.h"
#include "VirtualGeometry.h"

namespace Maho::GPUDriven
{
struct FSelectionBackend::FState
{
    TCompiledShader<FClearCounts> Clear;
    FCullPasses Cull;
    TCompiledShader<FBvhCull> Hierarchy;
    FVirtualGeometryPasses VirtualGeometry;
    bool BVH{}, Nano{}, History{};
};
} // namespace Maho::GPUDriven
