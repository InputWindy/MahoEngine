#pragma once

#include "Model/Match.h"

namespace Maho::Skirmish
{
// Results commit to the two houses in the same tick. Geometry and ECS
// visibility are owned by the battle feature, not the resource catalog.
struct FInfiltration
{
    bool Success{}, ResetFog{};
    std::string Feedback;
};
FInfiltration ApplyInfiltration(const FCatalog& Data, FView& World, FActor& Unit, const FActor& Site);
} // namespace Maho::Skirmish
