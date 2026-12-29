#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace Maho::AIScheduler
{
using FBindings = std::map<std::string, std::string>;

struct FStep
{
    std::string Id, Kind, Executable;
    std::vector<std::string> Args, Inputs, Needs, Resources;
    int Timeout = 300;
    int Attempts = 1;
    int Priority = 0;
    bool Review = false;
};

struct FPlan
{
    std::string Id;
    std::vector<FStep> Steps; // Topological order.
};

FPlan ParsePlan(const std::filesystem::path& path);
std::string ExpandValue(const std::string& text, const FBindings& bindings);
} // namespace Maho::AIScheduler
