// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Maho::WorldPartitionDetail
{

/// @brief Delegate-free bounded ring buffer for LWC origin rebase events.
///        Multiple consumers track independent monotonic `uint64_t` cursors.
class COriginRebaseEventRing
{
public:
    static constexpr std::size_t KCapacity = 64;

    void ClearRetainingSequence() noexcept
    {
        Count = 0;
        Head  = 0;
    }

    std::uint64_t Push(const FVec3d& OldOrigin, const FVec3d& NewOrigin,
        const FVec3d& Focus, std::uint64_t RebaseCount) noexcept
    {
        ++Sequence;
        FWorldOriginRebaseEvent Event{};
        Event.Sequence    = Sequence;
        Event.OldOrigin   = OldOrigin;
        Event.NewOrigin   = NewOrigin;
        Event.Delta       = NewOrigin - OldOrigin;
        Event.Focus       = Focus;
        Event.RebaseCount = RebaseCount;

        if (Count < KCapacity)
        {
            const std::size_t Slot = (Head + Count) % KCapacity;
            Ring[Slot] = Event;
            ++Count;
        }
        else
        {
            Ring[Head] = Event;
            Head       = (Head + 1) % KCapacity;
        }
        return Sequence;
    }

    [[nodiscard]] std::size_t ReadSince(std::uint64_t& InOutCursor,
        std::vector<FWorldOriginRebaseEvent>& OutEvents) const
    {
        OutEvents.clear();
        for (std::size_t Index = 0; Index < Count; ++Index)
        {
            const FWorldOriginRebaseEvent& Ev = Ring[(Head + Index) % KCapacity];
            if (Ev.Sequence > InOutCursor)
            {
                OutEvents.push_back(Ev);
                InOutCursor = Ev.Sequence;
            }
        }
        return OutEvents.size();
    }

    [[nodiscard]] std::uint64_t GetLatestSequence() const noexcept { return Sequence; }
    [[nodiscard]] std::uint32_t GetEventCount() const noexcept { return static_cast<std::uint32_t>(Count); }

private:
    std::array<FWorldOriginRebaseEvent, KCapacity> Ring{};
    std::size_t   Head     = 0;
    std::size_t   Count    = 0;
    std::uint64_t Sequence = 0;
};

} // namespace Maho::WorldPartitionDetail
