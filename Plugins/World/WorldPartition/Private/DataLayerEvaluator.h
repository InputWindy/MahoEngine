// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

namespace Maho::WorldPartitionDetail
{

class CDataLayerEvaluator
{
public:
    struct FLayerNode
    {
        FDataLayerDesc      Desc;
        EDataLayerStateType StateType          = EDataLayerStateType::Activated;
        EDataLayerStateType EffectiveStateType = EDataLayerStateType::Activated;
        std::string         ParentName;
    };

    void Reset();
    [[nodiscard]] bool Register(const FDataLayerDesc& Desc);
    [[nodiscard]] bool Contains(std::string_view LayerName) const;
    [[nodiscard]] bool SetState(std::string_view LayerName, EDataLayerStateType StateType);
    [[nodiscard]] EDataLayerStateType GetState(std::string_view LayerName) const;
    [[nodiscard]] EDataLayerStateType GetEffectiveState(std::string_view LayerName) const;
    [[nodiscard]] EDataLayerStateType GetEffectiveStateForMask(std::uint64_t LayerMask) const;
    [[nodiscard]] std::uint32_t GetEpoch() const noexcept { return Epoch; }
    [[nodiscard]] std::size_t   GetLayerCount() const noexcept { return Layers.size(); }

private:
    [[nodiscard]] bool RecomputeEffectiveStates();

    std::map<std::string, FLayerNode, std::less<>> Layers;
    std::uint32_t Epoch = 0;
};

} // namespace Maho::WorldPartitionDetail
