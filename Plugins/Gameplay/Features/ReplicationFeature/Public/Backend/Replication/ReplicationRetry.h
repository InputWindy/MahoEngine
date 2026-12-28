// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Replication/IReplication.h>

namespace Maho::Gameplay
{
// One cursor per independent delivery path. Keep only sequence numbers,
// never packet views across projection, acknowledgement or reconnection.
class FReplicationRetryCursor
{
public:
    struct FChoice
    {
        std::uint64_t Head = 0;
        std::span<const std::byte> Packet;
        std::span<const std::byte> SmallerHead{};
    };

    // Call only after the current projection permits retry. Return an
    // oversized head intact so the caller can report the required budget.
    [[nodiscard]] FChoice Select(const IReplicationStream& Stream, std::size_t Budget) const noexcept
    {
        const auto Count = Stream.Outstanding();
        if (!Count) { return {}; }
        const auto Head = Stream.Staged().Sequence - (Count - 1);
        const auto First = Stream.Retry();
        if (Head == LastHead && !TriedNext && Count > 1 && First.size() <= Budget)
        {
            const auto Next = Stream.Retry(1);
            if (Next.size() <= Budget)
            {
                if (First.size() < Next.size()) { return {Head, Next, First}; }
                return {Head, Next};
            }
        }
        return {Head, First};
    }

    // Only a successful local enqueue counts. Without progress send
    // H, H+1, H, H, ... so periodic loss cannot starve the missing head.
    void Accepted(std::uint64_t Head) noexcept
    {
        TriedNext = Head == LastHead;
        LastHead = Head;
    }

private:
    std::uint64_t LastHead = 0;
    bool TriedNext = false;
};
} // namespace Maho::Gameplay
