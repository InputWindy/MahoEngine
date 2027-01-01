#pragma once

#include <ComputeGraph/Graph.h>
#include <ComputeSnow/Snow.h>

namespace Maho::ComputeSnow
{
// Declare once and compile Plan before using it with each independent
// world's FInstance. Only Projection reads a view-scoped input.
struct FSnowGraph
{
    Compute::FGraph Plan;
    Compute::TResourceRef<FField> Previous;
    Compute::TResourceRef<FTracks> Tracks;
    Compute::TResourceRef<FParticles> Particles;
    Compute::TResourceRef<FProbe> Point;
    Compute::TResourceRef<FView> Camera;
    Compute::TResourceRef<FHits> Hits;
    Compute::TResourceRef<FField> Next;
    Compute::TResourceRef<FCell> Sample;
    Compute::TResourceRef<FSurface> Surface;
    Compute::TResourceRef<FMaterial> Material;
    Compute::TResourceRef<FProjection> Projection;
    FSnowGraph();
};
}
