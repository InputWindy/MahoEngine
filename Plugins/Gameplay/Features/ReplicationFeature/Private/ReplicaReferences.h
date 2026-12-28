// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include "ReplicationModelInternal.h"

namespace Maho::Gameplay::Replica
{
// An object with no parent component needs an explicit root marker. Absence
// of its parent domain alone could instead mean that domain has not arrived.
inline constexpr std::uint32_t Root = Control - 1;

inline bool HasReferences(const FReplicationDomain& Domain)
{
    return std::ranges::any_of(Domain.Fields, [](const auto& Field)
    { return Field.Reference != EReplicationReference::None; });
}

// Keep incomplete dependencies in the stream image. Only the subset with a
// complete parent chain is eligible for installation in the registry.
bool SelectReplicas(const FReplicationSchema& Schema, FReplicationView View,
    std::vector<FReplicationRow>& Out);
} // namespace Maho::Gameplay::Replica
