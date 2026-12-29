#pragma once
#include <string>
#include <vector>
namespace Maho
{
class FTaskSystem;
}
namespace Maho::AIScheduler::Pool
{
int RunPool(const std::vector<std::string> &args, FTaskSystem &tasks);
}
