// Copyright (c) 2026 Maho Engine contributors.
#include "PhysicsWorld.h"

#include <algorithm>

namespace Maho::PhysicsDetail
{
namespace
{
constexpr std::size_t NoPair = SIZE_MAX;

// Both sets contain live handles from the same world. Destruction has ended
// retired generations before a slot can participate in another comparison.
bool Less(const FPhysicsOverlapPair& L, const FPhysicsOverlapPair& R) noexcept
{
    return L.A.Handle.Index < R.A.Handle.Index
        || (L.A.Handle.Index == R.A.Handle.Index && L.B.Handle.Index < R.B.Handle.Index);
}
}

bool FWorld::StageOverlaps(std::uint32_t SubStep)
{
    const auto& Previous = SubStep ? Samples[(SubStep - 1) % 2] : Pairs;
    auto& Next = Samples[SubStep % 2];
    if (Previous.empty() && Next.empty()) return true;
    if (!std::is_sorted(Next.begin(), Next.end(), Less)) std::sort(Next.begin(), Next.end(), Less);

    // Keep only the suffix visible after commit. A batch larger than the ring
    // still consumes *all* its sequence numbers so readers detect the gap.
    const auto Emit = [&](const FPhysicsOverlapPair& Pair, EPhysicsOverlap Phase)
    {
        if (StagedCount == UINT64_MAX - Sequence) return false;
        const auto Slot = static_cast<std::size_t>(StagedCount % Settings.OverlapEventCapacity);
        if (Slot == Staged.size()) Staged.emplace_back();
        Staged[Slot] = {Pair, Sequence + ++StagedCount, Steps + 1, SubStep + 1, Phase};
        return true;
    };

    std::size_t I = 0, J = 0;
    while (I < Previous.size() || J < Next.size())
    {
        if (J == Next.size() || (I < Previous.size() && Less(Previous[I], Next[J])))
        {
            if (!Emit(Previous[I++], EPhysicsOverlap::End)) return false;
        }
        else if (I == Previous.size() || Less(Next[J], Previous[I]))
        {
            if (!Emit(Next[J++], EPhysicsOverlap::Begin)) return false;
        }
        else
        {
            if (!SubStep && !Emit(Next[J], EPhysicsOverlap::Stay)) return false;
            ++I;
            ++J;
        }
    }
    return true;
}

void FWorld::IndexOverlaps() const noexcept
{
    // Prepending in reverse preserves pair order for either endpoint.
    for (auto I = Pairs.size(); I > 0; --I)
    {
        auto& A = Heads[Pairs[I - 1].A.Handle.Index];
        auto& B = Heads[Pairs[I - 1].B.Handle.Index];
        Links[I - 1] = {A, B};
        A = B = I - 1;
    }
}

bool FWorld::CommitOverlaps()
{
    auto& Final = Samples[(Settings.SubSteps - 1) % 2];
    const auto Capacity = Settings.OverlapEventCapacity;
    const std::uint64_t Last = Sequence + StagedCount;
    // Reserve even for destruction of every surviving pair between steps.
    // Neither destruction nor committing a validated batch can allocate.
    if (Final.size() > UINT64_MAX - Last) return false;
    const auto Needed = static_cast<std::size_t>((std::min<std::uint64_t>)(Capacity, Last + Final.size()));
    if (History.size() < Needed) History.resize(Needed);
    if (Heads.size() < Bodies.size() && !Final.empty()) Heads.resize(Bodies.size(), NoPair);
    if (Links.size() < Final.size()) Links.resize(Final.size());

    for (const auto& Pair : Pairs)
        Heads[Pair.A.Handle.Index] = Heads[Pair.B.Handle.Index] = NoPair;
    Pairs.swap(Final);
    IndexOverlaps();
    const auto First = StagedCount > Capacity ? StagedCount - Capacity : 0;
    for (auto I = First; I < StagedCount; ++I)
        History[(Sequence + I) % Capacity] = Staged[I % Capacity];
    Sequence = Last;
    return true;
}

void FWorld::EndOverlaps(FPhysicsBodyHandle Handle) noexcept
{
    if (Handle.Index >= Heads.size()) return;
    auto& Head = Heads[Handle.Index];
    for (auto I = Head; I != NoPair;)
    {
        const auto& Pair = Pairs[I];
        const bool IsA = Pair.A.Handle == Handle;
        // Either endpoint may have been removed and its slot recycled.
        if (Valid(IsA ? Pair.B.Handle : Pair.A.Handle))
        {
            auto& Event = History[Sequence % Settings.OverlapEventCapacity];
            Event = {Pair, ++Sequence, Steps, 0, EPhysicsOverlap::End};
            Retired = true;
        }
        I = IsA ? Links[I].NextA : Links[I].NextB;
    }
    Head = NoPair;
}

std::span<const FPhysicsOverlapPair> FWorld::GetOverlaps() const noexcept
{
    if (Retired)
    {
        for (const auto& Pair : Pairs)
            Heads[Pair.A.Handle.Index] = Heads[Pair.B.Handle.Index] = NoPair;
        std::erase_if(Pairs, [&](const auto& Pair) { return !Valid(Pair.A.Handle) || !Valid(Pair.B.Handle); });
        IndexOverlaps();
        Retired = false;
    }
    return Pairs;
}

FPhysicsOverlapRead FWorld::ReadOverlapEvents(FPhysicsOverlapCursor& Cursor,
    std::span<FPhysicsOverlapEvent> Output) const noexcept
{
    if ((Cursor.World != WorldId && Cursor != FPhysicsOverlapCursor{}) || Cursor.Sequence > Sequence)
        return {EPhysicsOverlapRead::InvalidCursor, 0};
    const auto Available = Sequence - Cursor.Sequence;
    if (Available > Settings.OverlapEventCapacity) return {EPhysicsOverlapRead::Overflow, 0};
    const auto Count = (std::min)(Output.size(), static_cast<std::size_t>(Available));
    for (std::size_t I = 0; I < Count; ++I)
        Output[I] = History[(Cursor.Sequence + I) % Settings.OverlapEventCapacity];
    Cursor = {WorldId, Cursor.Sequence + Count};
    return {Count < Available ? EPhysicsOverlapRead::More : EPhysicsOverlapRead::Complete, Count};
}
}
