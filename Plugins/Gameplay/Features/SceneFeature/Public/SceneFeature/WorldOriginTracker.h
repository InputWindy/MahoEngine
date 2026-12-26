// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <SceneComponent/WorldOrigin.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Maho
{

/// @brief Multi-consumer ring buffer for LWC origin rebase events with explicit overflow detection.
class FOriginRebaseEventRing
{
public:
    static constexpr std::size_t KCapacity = 64;

    void Clear() noexcept
    {
        NextSequence = 1;
        Count        = 0;
    }

    std::uint64_t Push(const FVec3d& OldOrigin, const FVec3d& NewOrigin,
        const FVec3d& Focus, std::uint64_t RebaseCount) noexcept
    {
        FWorldOriginRebaseEvent Ev{};
        Ev.Sequence    = NextSequence++;
        Ev.OldOrigin   = OldOrigin;
        Ev.NewOrigin   = NewOrigin;
        Ev.Delta       = NewOrigin - OldOrigin;
        Ev.Focus       = Focus;
        Ev.RebaseCount = RebaseCount;

        const std::size_t Slot = static_cast<std::size_t>((Ev.Sequence - 1u) % KCapacity);
        Buffer[Slot] = Ev;
        if (Count < KCapacity)
        {
            ++Count;
        }
        return Ev.Sequence;
    }

    /// @brief Reads unread events after `InOutCursor`. Sets `OutOverflowed = true` if events were lost
    ///        (caller should do a full absolute->relative refresh instead of incremental delta shift).
    std::size_t ReadSince(std::uint64_t& InOutCursor,
        std::vector<FWorldOriginRebaseEvent>& OutEvents,
        bool* OutOverflowed = nullptr) const
    {
        OutEvents.clear();
        if (OutOverflowed != nullptr) { *OutOverflowed = false; }

        if (Count == 0)
        {
            return 0;
        }

        const std::uint64_t LatestSeq = NextSequence - 1u;
        const std::uint64_t OldestSeq = LatestSeq - static_cast<std::uint64_t>(Count) + 1u;

        if (InOutCursor >= LatestSeq)
        {
            return 0;
        }

        if (InOutCursor + 1u < OldestSeq)
        {
            if (OutOverflowed != nullptr) { *OutOverflowed = true; }
        }

        const std::uint64_t StartSeq = (InOutCursor + 1u < OldestSeq) ? OldestSeq : (InOutCursor + 1u);
        OutEvents.reserve(static_cast<std::size_t>(LatestSeq - StartSeq + 1u));
        for (std::uint64_t Seq = StartSeq; Seq <= LatestSeq; ++Seq)
        {
            const std::size_t Slot = static_cast<std::size_t>((Seq - 1u) % KCapacity);
            OutEvents.push_back(Buffer[Slot]);
        }
        InOutCursor = LatestSeq;
        return OutEvents.size();
    }

    [[nodiscard]] std::uint64_t GetLatestSequence() const noexcept
    {
        return (Count == 0) ? 0u : (NextSequence - 1u);
    }

    [[nodiscard]] std::uint64_t GetOldestSequence() const noexcept
    {
        return (Count == 0) ? 0u : (NextSequence - static_cast<std::uint64_t>(Count));
    }

    [[nodiscard]] std::uint32_t GetStoredCount() const noexcept
    {
        return static_cast<std::uint32_t>(Count);
    }

private:
    std::array<FWorldOriginRebaseEvent, KCapacity> Buffer{};
    std::uint64_t                                  NextSequence = 1;
    std::size_t                                    Count        = 0;
};

/// @brief Standalone LWC world-origin tracker: symmetric round-snap, per-axis rebasing,
///        ping-pong prevention (`RebaseThreshold >= SnapCellSize`), and explicit rebase events
///        on `Reset` / `Configure(Disabled)`.
class FWorldOriginTracker
{
public:
    void Configure(ELwcPolicyType Policy, ERebaseAxisMaskType RebaseAxes,
        double TileSize = KDefaultLwcTileSize,
        double RebaseThreshold = KDefaultLwcMaxRelativeOffset * 0.5,
        double SnapCellSize = 256.0) noexcept
    {
        const FVec3d OldOrigin = State.Origin;
        State.Policy           = Policy;
        State.RebaseAxes       = RebaseAxes;
        State.TileSize         = (std::isfinite(TileSize) && TileSize > 0.0) ? TileSize : KDefaultLwcTileSize;
        State.SnapCellSize     = (std::isfinite(SnapCellSize) && SnapCellSize > 0.0) ? SnapCellSize : 256.0;

        // Prevent ping-pong rebasing: threshold must be strictly greater than half-snap + margin (>= SnapCellSize).
        const double MinThreshold = State.SnapCellSize;
        if (std::isfinite(RebaseThreshold) && RebaseThreshold >= MinThreshold)
        {
            State.RebaseThreshold = RebaseThreshold;
        }
        else
        {
            State.RebaseThreshold = MinThreshold;
        }

        if (Policy == ELwcPolicyType::Disabled && OldOrigin != FVec3d{})
        {
            State.Origin = {};
            ++State.RebaseCount;
            (void)Ring.Push(OldOrigin, State.Origin, {}, State.RebaseCount);
        }
    }

    void Reset() noexcept
    {
        const FVec3d OldOrigin = State.Origin;
        State.Origin      = {};
        State.RebaseCount = 0;
        if (OldOrigin != FVec3d{})
        {
            (void)Ring.Push(OldOrigin, State.Origin, {}, 0);
        }
        else
        {
            Ring.Clear();
        }
    }

    /// @brief Evaluates `FocusWorldPos` per enabled axis; emits a rebase event if origin moves.
    /// @return True if an origin rebase occurred.
    bool Update(const FVec3d& FocusWorldPos) noexcept
    {
        if (State.Policy == ELwcPolicyType::Disabled || !FocusWorldPos.IsFinite())
        {
            return false;
        }

        const FVec3d Rel   = FocusWorldPos - State.Origin;
        const double Thres = State.RebaseThreshold;
        FVec3d       Next  = State.Origin;
        bool         bMove = false;

        const auto MaybeSnap = [&](bool bAxisEnabled, double FocusVal, double RelVal, double& OutAxis) noexcept
        {
            if (!bAxisEnabled || std::abs(RelVal) < Thres)
            {
                return;
            }
            const double Quot = FocusVal / State.SnapCellSize;
            if (!std::isfinite(Quot))
            {
                return;
            }
            const double Snapped = std::round(Quot) * State.SnapCellSize;
            if (std::isfinite(Snapped) && Snapped != OutAxis)
            {
                OutAxis = Snapped;
                bMove   = true;
            }
        };

        MaybeSnap(HasRebaseAxis(State.RebaseAxes, ERebaseAxisMaskType::X), FocusWorldPos.X, Rel.X, Next.X);
        MaybeSnap(HasRebaseAxis(State.RebaseAxes, ERebaseAxisMaskType::Y), FocusWorldPos.Y, Rel.Y, Next.Y);
        MaybeSnap(HasRebaseAxis(State.RebaseAxes, ERebaseAxisMaskType::Z), FocusWorldPos.Z, Rel.Z, Next.Z);

        if (!bMove)
        {
            return false;
        }

        const FVec3d OldOrigin = State.Origin;
        State.Origin           = Next;
        ++State.RebaseCount;
        (void)Ring.Push(OldOrigin, Next, FocusWorldPos, State.RebaseCount);
        return true;
    }

    [[nodiscard]] const FWorldOriginState& GetState() const noexcept { return State; }
    [[nodiscard]] FVec3 ToRelative(const FVec3d& Abs) const noexcept { return State.ToRelativeFloat(Abs); }
    [[nodiscard]] FVec3d ToAbsolute(const FVec3& Rel) const noexcept { return State.ToAbsoluteDouble(Rel); }

    std::size_t ReadRebaseEvents(std::uint64_t& InOutCursor,
        std::vector<FWorldOriginRebaseEvent>& OutEvents,
        bool* OutOverflowed = nullptr) const
    {
        return Ring.ReadSince(InOutCursor, OutEvents, OutOverflowed);
    }

    [[nodiscard]] std::uint64_t GetLatestEventSequence() const noexcept { return Ring.GetLatestSequence(); }
    [[nodiscard]] std::uint32_t GetStoredEventCount() const noexcept { return Ring.GetStoredCount(); }

private:
    FWorldOriginState      State{};
    FOriginRebaseEventRing Ring{};
};

} // namespace Maho
