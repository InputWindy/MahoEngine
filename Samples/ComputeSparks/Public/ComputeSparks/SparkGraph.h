#pragma once

#include <ComputeGraph/Graph.h>
#include <ComputeSparks/Sparks.h>

namespace Maho::ComputeSparks
{
// The world produces one set of columns. Size and per-view inputs only affect consumers.
struct FSparkGraph
{
    Compute::FGraph Plan;
    Compute::TResourceRef<FRecipe> Recipe;
    Compute::TResourceRef<FWindow> Window;
    Compute::TResourceRef<FCamera> Camera;
    Compute::TResourceRef<FSize> DiscSize, RibbonSize;
    Compute::TResourceRef<FDataSet> Rows;
    Compute::TResourceRef<FBatch> Discs, Ribbons;

    FSparkGraph();
};
}
