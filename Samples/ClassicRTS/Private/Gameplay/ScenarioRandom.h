#pragma once
#include <array>
#include <cstdint>

namespace Maho::Skirmish
{
// One stream per match, also used by the offline Web decision comparisons.
class FScenarioRandom
{
  public:
    void Seed(unsigned Value);
    int Draw(int Count);
    int Magnitude(int Count);

  private:
    std::array<std::uint32_t, 250> ResourceStream{};
    std::size_t ResourceCursor{};
    std::uint32_t Word();
};
} // namespace Maho::Skirmish
