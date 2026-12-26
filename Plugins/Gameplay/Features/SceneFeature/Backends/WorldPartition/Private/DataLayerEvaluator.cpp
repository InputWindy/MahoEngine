// Copyright (c) 2026 Maho Engine contributors.
#include "DataLayerEvaluator.h"

#include <algorithm>
#include <unordered_set>

namespace Maho::WorldPartitionDetail
{

void CDataLayerEvaluator::Reset()
{
    Entries.clear();
    for (std::string& S : BitToName) { S.clear(); }
    RegisteredBitMask = 0;
    Epoch             = 0;
}

bool CDataLayerEvaluator::Register(const FDataLayerDesc& Desc)
{
    if (Desc.Name.empty() || Desc.LayerBit >= 64u || Desc.ParentName == Desc.Name)
    {
        return false;
    }
    if (Entries.find(Desc.Name) != Entries.end())
    {
        return false;
    }
    if ((RegisteredBitMask & (std::uint64_t{ 1 } << Desc.LayerBit)) != 0)
    {
        return false;
    }
    if (!Desc.ParentName.empty() && Entries.find(Desc.ParentName) == Entries.end())
    {
        return false;
    }

    // Cycle check (guaranteed acyclic if parent must exist first, double-checked defensively).
    FEntry Entry{};
    Entry.Desc           = Desc;
    Entry.LocalState     = Desc.InitialStateType;
    Entry.EffectiveState = Desc.InitialStateType;

    Entries.emplace(Desc.Name, std::move(Entry));
    BitToName[Desc.LayerBit] = Desc.Name;
    RegisteredBitMask       |= (std::uint64_t{ 1 } << Desc.LayerBit);

    RecomputeEffectiveStates();
    ++Epoch;
    return true;
}

bool CDataLayerEvaluator::SetState(std::string_view Name, EDataLayerStateType State)
{
    auto It = Entries.find(std::string(Name));
    if (It == Entries.end())
    {
        return false;
    }
    if (It->second.LocalState == State)
    {
        return true;
    }
    It->second.LocalState = State;
    RecomputeEffectiveStates();
    ++Epoch;
    return true;
}

EDataLayerStateType CDataLayerEvaluator::GetEffectiveState(std::string_view Name) const
{
    const auto It = Entries.find(std::string(Name));
    return (It != Entries.end()) ? It->second.EffectiveState : EDataLayerStateType::Unloaded;
}

EDataLayerStateType CDataLayerEvaluator::EvaluateMask(std::uint64_t Mask) const noexcept
{
    if (Mask == 0)
    {
        return EDataLayerStateType::Activated;
    }
    // Fail closed if any requested bit is unregistered.
    if ((Mask & ~RegisteredBitMask) != 0)
    {
        return EDataLayerStateType::Unloaded;
    }

    EDataLayerStateType Result = EDataLayerStateType::Activated;
    std::uint64_t Remaining = Mask;
    while (Remaining != 0)
    {
        unsigned Bit = 0;
        while (((Remaining >> Bit) & 1ull) == 0ull) { ++Bit; }
        Remaining &= ~(std::uint64_t{ 1 } << Bit);

        const auto It = Entries.find(BitToName[Bit]);
        if (It == Entries.end())
        {
            return EDataLayerStateType::Unloaded;
        }
        if (static_cast<std::uint8_t>(It->second.EffectiveState) < static_cast<std::uint8_t>(Result))
        {
            Result = It->second.EffectiveState;
        }
    }
    return Result;
}

void CDataLayerEvaluator::Enumerate(std::vector<FDataLayerInspectInfo>& OutLayers) const
{
    OutLayers.clear();
    OutLayers.reserve(Entries.size());
    for (const auto& [Name, Entry] : Entries)
    {
        FDataLayerInspectInfo Info{};
        Info.Name           = Entry.Desc.Name;
        Info.ParentName     = Entry.Desc.ParentName;
        Info.LayerBit       = Entry.Desc.LayerBit;
        Info.LocalState     = Entry.LocalState;
        Info.EffectiveState = Entry.EffectiveState;
        OutLayers.push_back(std::move(Info));
    }
    std::sort(OutLayers.begin(), OutLayers.end(),
        [](const FDataLayerInspectInfo& A, const FDataLayerInspectInfo& B)
        {
            return A.LayerBit < B.LayerBit;
        });
}

void CDataLayerEvaluator::RecomputeEffectiveStates()
{
    for (auto& [Name, Entry] : Entries)
    {
        EDataLayerStateType Eff = Entry.LocalState;
        std::string CurParent   = Entry.Desc.ParentName;
        std::size_t Hops        = 0;
        while (!CurParent.empty() && Hops < 64u)
        {
            const auto PIt = Entries.find(CurParent);
            if (PIt == Entries.end()) { break; }
            if (static_cast<std::uint8_t>(PIt->second.LocalState) < static_cast<std::uint8_t>(Eff))
            {
                Eff = PIt->second.LocalState;
            }
            CurParent = PIt->second.Desc.ParentName;
            ++Hops;
        }
        Entry.EffectiveState = Eff;
    }
}

} // namespace Maho::WorldPartitionDetail
