#include "Plan.h"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace Maho::AIScheduler
{
namespace
{
std::string_view Trim(std::string_view value)
{
    constexpr std::string_view Space = " \t\r";
    const auto first = value.find_first_not_of(Space);
    if (first == value.npos)
        return {};
    return value.substr(first, value.find_last_not_of(Space) - first + 1);
}

std::string TakeWord(std::string_view& line)
{
    const auto word = line.substr(0, line.find_first_of(" \t"));
    line = Trim(line.substr(word.size()));
    return std::string(word);
}

std::string Id(std::string_view value)
{
    const auto stem = value.substr(0, value.find('.'));
    const bool device = stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" ||
        (stem.size() == 4 && (stem.starts_with("com") || stem.starts_with("lpt")) &&
         stem.back() >= '1' && stem.back() <= '9');
    if (value.empty() || value.front() < 'a' || value.front() > 'z' || value.back() == '.' ||
        value.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789._-") != value.npos || device)
        throw std::runtime_error("Invalid or reserved id '" + std::string(value) + "'");
    return std::string(value);
}

std::vector<std::string> IdList(std::string_view value)
{
    std::vector<std::string> result;
    std::set<std::string> seen;
    while (!value.empty())
    {
        auto id = Id(TakeWord(value));
        if (!seen.insert(id).second)
            throw std::runtime_error("Duplicate id '" + id + "'");
        result.push_back(std::move(id));
    }
    return result;
}

int Number(std::string_view value, int minimum, int maximum)
{
    int n = 0;
    const auto end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, n);
    if (parsed.ec != std::errc{} || parsed.ptr != end || n < minimum || n > maximum)
        throw std::runtime_error("Expected an integer in " + std::to_string(minimum) +
                                 ".." + std::to_string(maximum));
    return n;
}

// Visit only the source text. Substituted paths and agent output are opaque.
template <typename FVisitor>
void VisitKeys(std::string_view text, FVisitor visit)
{
    std::size_t pos = 0;
    while ((pos = text.find_first_of("{}", pos)) != text.npos)
    {
        const auto end = text.find_first_of("{}", pos + 1);
        if (text[pos] != '{' || end == text.npos || text[end] != '}' || end == pos + 1)
            throw std::runtime_error("Malformed placeholder");
        visit(text.substr(pos + 1, end - pos - 1), pos, end + 1);
        pos = end + 1;
    }
}

void ValidateValue(const FStep& step, std::string_view value, bool argument)
{
    VisitKeys(value, [&](std::string_view key, std::size_t, std::size_t)
    {
        const bool dependency = key.starts_with("result:") || key.starts_with("text:");
        if (!argument && (dependency || key == "work" || key == "out"))
            throw std::runtime_error(step.Id + ": runtime placeholder {" + std::string(key) +
                                     "} is only valid in arg");
        if (dependency)
        {
            const auto name = key.substr(key.find(':') + 1);
            if (std::find(step.Needs.begin(), step.Needs.end(), name) == step.Needs.end())
                throw std::runtime_error(step.Id + ": undeclared dependency '" + std::string(name) + "'");
        }
    });
}

void ParseField(FStep& step, const std::string& field, std::string_view value)
{
    if (field == "exec")
        step.Executable = value;
    else if (field == "arg")
        step.Args.emplace_back(value);
    else if (field == "input")
        step.Inputs.emplace_back(value);
    else if (field == "needs")
        step.Needs = IdList(value);
    else if (field == "resources")
        step.Resources = IdList(value);
    else if (field == "timeout")
        step.Timeout = Number(value, 1, 86400);
    else if (field == "attempts")
        step.Attempts = Number(value, 1, 10);
    else if (field == "priority")
        step.Priority = Number(value, 0, 999);
    else if (field == "review" && (value == "yes" || value == "no"))
        step.Review = value == "yes";
    else if (field == "review")
        throw std::runtime_error("Expected review yes or no");
    else
        throw std::runtime_error("Unknown field '" + field + "'");
}

void OrderSteps(FPlan& plan, const std::map<std::string, std::size_t>& index)
{
    std::vector<std::vector<std::size_t>> successors(plan.Steps.size());
    std::vector<std::size_t> remaining, ready;
    for (std::size_t i = 0; i < plan.Steps.size(); ++i)
    {
        const auto& step = plan.Steps[i];
        if (step.Executable.empty())
            throw std::runtime_error(step.Id + ": missing exec");
        ValidateValue(step, step.Executable, false);
        for (const auto& input : step.Inputs)
            ValidateValue(step, input, false);
        for (const auto& arg : step.Args)
            ValidateValue(step, arg, true);

        for (const auto& name : step.Needs)
        {
            const auto dep = index.find(name);
            if (dep == index.end())
                throw std::runtime_error(step.Id + ": unknown dependency '" + name + "'");
            successors[dep->second].push_back(i);
        }
        remaining.push_back(step.Needs.size());
        if (step.Needs.empty())
            ready.push_back(i);
    }

    for (std::size_t cursor = 0; cursor < ready.size(); ++cursor)
        for (const auto next : successors[ready[cursor]])
            if (--remaining[next] == 0)
                ready.push_back(next);
    if (ready.size() != plan.Steps.size())
        throw std::runtime_error("Dependency cycle in pipeline '" + plan.Id + "'");

    std::vector<FStep> ordered;
    ordered.reserve(ready.size());
    for (auto i : ready)
        ordered.push_back(std::move(plan.Steps[i]));
    plan.Steps = std::move(ordered);
}
} // namespace

FPlan ParsePlan(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        throw std::runtime_error("Cannot open flow file");
    FPlan plan;
    std::map<std::string, std::size_t> index;
    std::set<std::string> fields;
    std::size_t lineNumber = 0;
    for (std::string buffer; std::getline(file, buffer);)
    {
        ++lineNumber;
        std::string_view line = buffer;
        if (lineNumber == 1 && line.starts_with("\xEF\xBB\xBF"))
            line.remove_prefix(3);
        line = Trim(line);
        if (line.empty() || line.front() == '#')
            continue;

        const auto field = TakeWord(line);
        try
        {
            if (line.empty() || line.find_first_of("\r\0", 0, 2) != line.npos)
                throw std::runtime_error("Missing or invalid value");
            if (plan.Id.empty())
            {
                if (field != "pipeline")
                    throw std::runtime_error("Expected pipeline <id> first");
                plan.Id = Id(line);
            }
            else if (field == "step")
            {
                auto id = Id(TakeWord(line));
                if (line != "job" && line != "check" && line != "agent")
                    throw std::runtime_error("Expected step <id> job|check|agent");
                if (!index.emplace(id, plan.Steps.size()).second)
                    throw std::runtime_error("Duplicate step '" + id + "'");
                auto& step = plan.Steps.emplace_back();
                step.Id = std::move(id);
                step.Kind = line;
                fields.clear();
            }
            else
            {
                if (plan.Steps.empty())
                    throw std::runtime_error("Expected a step declaration");
                if (field != "arg" && field != "input" && !fields.insert(field).second)
                    throw std::runtime_error("Duplicate field");
                ParseField(plan.Steps.back(), field, line);
            }
        }
        catch (const std::runtime_error& ex)
        {
            throw std::runtime_error("Flow line " + std::to_string(lineNumber) +
                                     " (" + field + "): " + ex.what());
        }
    }
    if (file.bad() || !file.eof())
        throw std::runtime_error("Error reading flow file");
    if (plan.Steps.empty())
        throw std::runtime_error("Expected a pipeline with at least one step");
    OrderSteps(plan, index);
    return plan;
}

std::string ExpandValue(const std::string& text, const FBindings& bindings)
{
    std::string result;
    std::size_t previous = 0;
    VisitKeys(text, [&](std::string_view key, std::size_t begin, std::size_t end)
    {
        const auto found = bindings.find(std::string(key));
        if (found == bindings.end())
            throw std::runtime_error("Unbound placeholder {" + std::string(key) + "}");
        result.append(text, previous, begin - previous);
        result += found->second;
        previous = end;
    });
    result.append(text, previous);
    return result;
}
} // namespace Maho::AIScheduler
