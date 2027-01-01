// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeFieldRDG/Water.h>
#include <memory>

namespace Maho::ComputeTest
{
using namespace ComputeField;
using namespace ComputeRDG;
using namespace ComputeFieldRDG;

struct FWaterPlan
{
    Compute::FGraph Plan;
    Compute::TResourceRef<FRecording> Input = Plan.Input<FRecording>("Device");
    Compute::TResourceRef<std::vector<FImpulse>> Log = Plan.Input<std::vector<FImpulse>>("Impulses");
    Compute::FPort Result = AddWater(Plan, "Water", Input, Log);
    Compute::FInstance Local;

    bool Record(const FRecording& Recording, const std::vector<FImpulse>& Events)
    {
        return RecordShared(Recording, std::make_shared<const std::vector<FImpulse>>(Events));
    }

    bool RecordShared(const FRecording& Recording, const std::shared_ptr<const std::vector<FImpulse>>& Events)
    {
        Compute::FRun Run(Plan, Local);
        const auto Version = Recording.Graph.GetGraphId();
        if (!Run.Bind(Input, Version, Recording) || !Run.BindShared(Log, Version, Events)
            || !Run.Require(Result) || !Run.Execute()) return false;
        const auto Written = Run.Get<FRDGBufferHandle>(Result);
        return Written && *Written == Recording.State.Candidate && Run.Stats().Executed == 1 && !Run.Stats().Reused;
    }
};
}
