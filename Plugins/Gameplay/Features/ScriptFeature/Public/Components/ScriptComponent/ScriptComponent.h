// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Asset/AssetTypes.h>

namespace Maho
{

/// Each active component instantiates its registered script. Changing Script, InitialValue or
/// Revision starts a new instance. A remove and re-add between ticks keeps the instance
/// unless its settings change. Multiple edits collapse to the final configuration.
/// Only the script feature publishes Value, the last finite result of a successful call.
struct FScriptComponent
{
    FAssetGuid Script{};
    double InitialValue = 0.0;
    double Value = 0.0;
    std::uint32_t Revision = 0;
    bool bEnabled = true;
};

static_assert(std::is_trivially_copyable_v<FScriptComponent>);

} // namespace Maho
