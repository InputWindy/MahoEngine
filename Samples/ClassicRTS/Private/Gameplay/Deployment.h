#pragma once

#include "Model/Match.h"

namespace Maho::Skirmish
{
// Commit only after every validation has passed. A failed conversion must
// leave movement, targeting, and the existing orders intact.
bool TransformArmor(const FCatalog& Data, const FView& View, FActor& A, FOrders& Orders);
} // namespace Maho::Skirmish
