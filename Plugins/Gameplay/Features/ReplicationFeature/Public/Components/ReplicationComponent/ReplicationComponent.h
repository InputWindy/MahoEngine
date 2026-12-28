// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Replication/ReplicationTypes.h>

namespace Maho::Gameplay
{
// The domain assigns the logical object. A connection, an ECS slot and an
// observer are distinct identities. Zero Controller means no delegated input.
struct FReplicationComponent
{
    std::uint64_t Object = 0;
    std::uint32_t Generation = 0;
    std::uint64_t Controller = 0;
    std::uint64_t AuthorityEpoch = 0;

    [[nodiscard]] FReplicationKey Key(std::uint32_t Domain) const noexcept
    { return {Object, Generation, Domain}; }

    // For an already admitted peer. Check the domain, action, timing and
    // values separately. Never derive the caller from an untrusted packet.
    [[nodiscard]] bool MayControl(std::uint64_t Peer, FReplicationKey Target,
                                  std::uint64_t Grant) const noexcept
    {
        return Peer && Peer == Controller && Grant && Grant == AuthorityEpoch &&
            Object && Generation && Target.Domain && Target == Key(Target.Domain);
    }
};
} // namespace Maho::Gameplay
