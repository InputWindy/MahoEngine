// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include "DataLayerEvaluator.h"

#include <algorithm>
#include <set>

namespace Maho::WorldPartitionDetail
{

void CDataLayerEvaluator::Reset()
{
    Layers.clear();
    Epoch = 0;
}

bool CDataLayerEvaluator::Register(const FDataLayerDesc& Desc)
{
    if (Desc.Name.empty() || Desc.LayerBit >= 64u)
    {
        return false;
    }
    if (Layers.find(Desc.Name) != Layers.end())
    {
        return false;
    }
    for (const auto& [Key, Node] : Layers)
    {
        if (Node.Desc.LayerBit == Desc.LayerBit)
        {
            return false;
        }
    }
    if (!Desc.ParentName.empty())
    {
        if (Desc.ParentName == Desc.Name || Layers.find(Desc.ParentName) == Layers.end())
        {
            return false;
        }
        // Cycle guard along parent chain
        std::set<std::string_view> Visited;
        Visited.insert(Desc.Name);
        std::string_view Cursor = Desc.ParentName;
        while (!Cursor.empty())
        {
            if (!Visited.insert(Cursor).second)
            {
                return false;
            }
            const auto It = Layers.find(Cursor);
            if (It == Layers.end())
            {
                break;
            }
            Cursor = It->second.ParentName;
        }
    }

    FLayerNode Node;
    Node.Desc               = Desc;
    Node.StateType          = Desc.InitialStateType;
    Node.EffectiveStateType = Desc.InitialStateType;
    Node.ParentName         = Desc.ParentName;
    Layers.emplace(Desc.Name, std::move(Node));

    if (RecomputeEffectiveStates())
    {
        ++Epoch;
    }
    return true;
}

bool CDataLayerEvaluator::Contains(std::string_view LayerName) const
{
    return Layers.find(LayerName) != Layers.end();
}

bool CDataLayerEvaluator::SetState(std::string_view LayerName, EDataLayerStateType StateType)
{
    const auto It = Layers.find(LayerName);
    if (It == Layers.end())
    {
        return false;
    }
    It->second.StateType = StateType;
    if (RecomputeEffectiveStates())
    {
        ++Epoch;
    }
    return true;
}

EDataLayerStateType CDataLayerEvaluator::GetState(std::string_view LayerName) const
{
    const auto It = Layers.find(LayerName);
    return (It != Layers.end()) ? It->second.StateType : EDataLayerStateType::Unloaded;
}

EDataLayerStateType CDataLayerEvaluator::GetEffectiveState(std::string_view LayerName) const
{
    const auto It = Layers.find(LayerName);
    return (It != Layers.end()) ? It->second.EffectiveStateType : EDataLayerStateType::Unloaded;
}

EDataLayerStateType CDataLayerEvaluator::GetEffectiveStateForMask(std::uint64_t LayerMask) const
{
    if (LayerMask == 0)
    {
        return EDataLayerStateType::Activated;
    }

    bool bMatched = false;
    EDataLayerStateType Effective = EDataLayerStateType::Activated;

    for (const auto& [Name, Node] : Layers)
    {
        if (Node.Desc.LayerBit >= 64u)
        {
            continue;
        }
        const std::uint64_t Bit = std::uint64_t{ 1 } << Node.Desc.LayerBit;
        if ((LayerMask & Bit) == 0)
        {
            continue;
        }
        bMatched = true;
        if (static_cast<std::uint8_t>(Node.EffectiveStateType) < static_cast<std::uint8_t>(Effective))
        {
            Effective = Node.EffectiveStateType;
        }
    }
    return bMatched ? Effective : EDataLayerStateType::Activated;
}

bool CDataLayerEvaluator::RecomputeEffectiveStates()
{
    bool bChanged = false;
    for (auto& [Name, Node] : Layers)
    {
        EDataLayerStateType MinState = Node.StateType;
        std::string_view Parent      = Node.ParentName;
        std::size_t Depth            = 0;
        while (!Parent.empty() && Depth < 64)
        {
            const auto PIt = Layers.find(Parent);
            if (PIt == Layers.end())
            {
                break;
            }
            if (static_cast<std::uint8_t>(PIt->second.StateType) < static_cast<std::uint8_t>(MinState))
            {
                MinState = PIt->second.StateType;
            }
            Parent = PIt->second.ParentName;
            ++Depth;
        }
        if (Node.EffectiveStateType != MinState)
        {
            Node.EffectiveStateType = MinState;
            bChanged = true;
        }
    }
    return bChanged;
}

} // namespace Maho::WorldPartitionDetail
