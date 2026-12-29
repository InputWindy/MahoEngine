#pragma once
#include "Plan.h"

namespace Maho { class FTaskSystem; }
namespace Maho::AIScheduler
{
struct FOptions
{
    std::string Command, Until, Step, Reviewer, Note, RequireDone;
    std::filesystem::path Flow, State;
    FBindings Bindings;
    int Jobs = 1, Attempt = 0, MaxAgentCalls = 4;
    bool EnableAI = false;
};

// Immutable from the scheduler's perspective. No locks, leases or worker
// commands are created while obtaining this view.
struct FStepView
{
    std::string Id, Kind, State, Message, Output, Decision;
    int Attempt = 0, Failures = 0;
    std::filesystem::path Result;
    bool CompleteText = false;
    bool operator==(const FStepView&) const = default;
};

struct FPlanView
{
    std::string Id;
    std::vector<FStepView> Steps;
    bool Occupied = false;
    bool operator==(const FPlanView&) const = default;
};

[[nodiscard]] FPlanView InspectPlan(const FOptions& options);

inline std::string Utf8(const std::filesystem::path& path)
{
    auto text = path.generic_u8string();
    return std::string(text.begin(), text.end());
}
inline std::filesystem::path PathOf(std::string_view text)
{
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
}
int ExecutePlan(const FOptions& options, FTaskSystem& tasks);
}
