// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include <ComputeGraph/Graph.h>

namespace Maho { class FTaskSystem; }

namespace Maho::Compute
{
// Called on the submission thread with an open host frame. Joins only work from this run.
// Drivers that require a GPU declaration use the serial path for the transient stage.
[[nodiscard]] bool ScheduleCPU(FRun& Run, FTaskSystem& Tasks);

// Complete the CPU producers, then declare transient work on this driver.
// The owning RDG builder still decides whether to execute or discard its graph.
[[nodiscard]] bool ScheduleMixed(FRun& Run, FTaskSystem& Tasks);
} // namespace Maho::Compute
