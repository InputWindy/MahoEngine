// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Asset/AssetTypes.h>

#include <cstdint>
#include <type_traits>

namespace Maho
{

/// Program names a registered decision program. A new program or initial state restarts the agent.
/// Increment Request to restart explicitly, including a remove/add between two ticks.
/// Facts may change each tick. Only the feature writes State, Action and Revision.
/// These are the last published output. Query FAIFeature::GetDecision for fact consumption.
struct FAIAgentComponent
{
    FAssetGuid Program{};
    std::uint64_t Facts = 0;
    std::uint32_t InitialState = 0;
    std::uint32_t Request = 0;

    std::uint32_t State = 0;
    std::uint32_t Action = 0;
    std::uint64_t Revision = 0;
};

static_assert(std::is_trivially_copyable_v<FAIAgentComponent>);
} // namespace Maho
