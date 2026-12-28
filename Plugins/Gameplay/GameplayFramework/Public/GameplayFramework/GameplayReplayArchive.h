// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GameplayFramework/GameplayReplay.h>
#include <Archive/IArchive.h>
#include <Reflect/IReflect.h>
#include <algorithm>

namespace Maho
{
// Optional host integration. Register project seed, input and observation types
// first. Keep registrations and the defining module alive through the final
// Archive call. Use distinct stable names for different recording schemas.
template <typename TReplay>
[[nodiscard]] bool RegisterReplay(IReflectRegistry& Registry, std::string_view Name = "Gameplay.Replay")
{
    using FStep = typename TReplay::FStep;
    if (Name.empty()) { return false; }
    auto Record = TReflectTypeBuilder<TReplay>(Name);
    Record.Field("Scenario", &TReplay::Scenario).Field("Dimension", &TReplay::Dimension)
          .Field("FixedDelta", &TReplay::FixedDelta).Field("Seed", &TReplay::Seed)
          .Field("Initial", &TReplay::Initial).Field("Count", &TReplay::Count).Field("Steps", &TReplay::Steps);
    if (!TReflectTypeBuilder<FStep>(std::string(Name) + ".Step")
             .Field("Tick", &FStep::Tick).Field("FrameNumber", &FStep::FrameNumber)
             .Field("DeltaTime", &FStep::DeltaTime)
             .Field("FocusX", &FStep::FocusX).Field("FocusY", &FStep::FocusY).Field("FocusZ", &FStep::FocusZ)
             .Field("Input", &FStep::Input).Field("Expected", &FStep::Expected)
             .Field("FixedSteps", &FStep::FixedSteps).Field("Debt", &FStep::Debt)
             .Field("ElapsedTime", &FStep::ElapsedTime).Register(Registry))
    {
        return false;
    }
    try
    {
        if (Record.Register(Registry)) { return true; }
    }
    catch (...)
    {
        (void)Registry.UnregisterType(TypeToken<FStep>());
        throw;
    }
    (void)Registry.UnregisterType(TypeToken<FStep>());
    return false;
}

template <typename TReplay>
[[nodiscard]] bool UnregisterReplay(IReflectRegistry& Registry)
{
    const bool Record = Registry.UnregisterType(TypeToken<TReplay>());
    const bool Step = Registry.UnregisterType(TypeToken<typename TReplay::FStep>());
    return Record && Step;
}

/// Only accept the current binary schema emitted by this Archive. Archive
/// normally accepts missing fields and may partially modify its destination.
/// MaxSteps limits simulation work. The caller separately bounds input bytes.
template <typename TReplay, typename TWorld>
[[nodiscard]] FGameplayReplayResult LoadGameplayReplay(const IArchiveService& Archive, std::span<const std::byte> Bytes,
    TReplay& Tape, std::unique_ptr<TWorld>& Live, std::uint64_t Scenario, std::size_t MaxSteps)
try
{
    using EError = EGameplayReplayError;
    constexpr auto Binary = EArchiveFormatType::Binary;
    TReplay Candidate;
    const auto R = Archive.Deserialize(Candidate, Binary, Bytes);
    if (!R.bSucceeded || R.SourceVersion != 1 || R.FieldsSkipped || Candidate.Count != Candidate.Steps.size())
    {
        return {EError::InvalidRecording};
    }
    if (Candidate.Count > MaxSteps) { return {EError::Capacity}; }
    std::vector<std::byte> Canonical;
    if (!Archive.Serialize(Candidate, Binary, Canonical).bSucceeded || !std::ranges::equal(Bytes, Canonical))
    {
        return {EError::InvalidRecording};
    }
    return Tape.Adopt(std::move(Candidate), Live, Scenario);
}
catch (...) { return {EGameplayReplayError::Exception}; }
} // namespace Maho
