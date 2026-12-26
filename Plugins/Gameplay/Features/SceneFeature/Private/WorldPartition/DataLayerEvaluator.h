// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Maho::WorldPartitionDetail
{

class CDataLayerEvaluator
{
public:
    void Reset();

    bool Register(const FDataLayerDesc& Desc);
    bool SetState(std::string_view Name, EDataLayerStateType State);
    [[nodiscard]] EDataLayerStateType GetEffectiveState(std::string_view Name) const;
    [[nodiscard]] std::uint32_t GetEpoch() const noexcept { return Epoch; }

    /// @brief Evaluates effective state for a 64-bit `DataLayerMask`.
    ///        `Mask == 0` -> `Activated` (base world).
    ///        Unregistered bits fail closed (`Unloaded`).
    ///        Multiple registered bits take the minimum (most restrictive) state.
    [[nodiscard]] EDataLayerStateType EvaluateMask(std::uint64_t Mask) const noexcept;
    void Enumerate(std::vector<FDataLayerInspectInfo>& OutLayers) const;

private:
    struct FEntry
    {
        FDataLayerDesc      Desc;
        EDataLayerStateType LocalState     = EDataLayerStateType::Activated;
        EDataLayerStateType EffectiveState = EDataLayerStateType::Activated;
    };

    void RecomputeEffectiveStates();

    std::unordered_map<std::string, FEntry> Entries;
    std::string                             BitToName[64];
    std::uint64_t                           RegisteredBitMask = 0;
    std::uint32_t                           Epoch             = 0;
};

} // namespace Maho::WorldPartitionDetail
