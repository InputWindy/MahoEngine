// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeDunes/Dunes.h>
#include <cstddef>
#include <memory>
#include <span>

namespace Maho::ComputeDunes
{
struct FPoint { float X{},Y{}; };
inline constexpr std::size_t MaxProbes=64, MaxCheckpointBytes=4096;

// A single writer stages one step. Readers may keep any confirmed snapshot.
// A delayed completion must reference the exact object from Prepare.
class FDuneRuntime final
{
public:
    using FSnapshot=std::shared_ptr<const FField>;
    FDuneRuntime();
    ~FDuneRuntime();
    FDuneRuntime(const FDuneRuntime&)=delete;
    FDuneRuntime& operator=(const FDuneRuntime&)=delete;
    [[nodiscard]] bool Reset(FRecipe Recipe,FSnapshot Initial={});
    [[nodiscard]] FSnapshot Current() const noexcept;
    [[nodiscard]] FSnapshot Prepare(std::uint64_t Step,const FForcing& Input);
    [[nodiscard]] bool Confirm(const FSnapshot& Candidate);
    [[nodiscard]] bool Cancel(const FSnapshot& Candidate) noexcept;
    [[nodiscard]] bool Query(std::span<const FPoint> Points,std::span<FCell> Out) const noexcept;
    // Borrowed until the next publication, reset, restore or destruction.
    [[nodiscard]] const FReplayWindow& History() const noexcept;
    [[nodiscard]] bool Save(std::vector<std::byte>& Bytes) const;
    [[nodiscard]] bool Restore(FRecipe Expected,std::span<const std::byte> Bytes);
private:
    struct FImpl;
    std::unique_ptr<FImpl> Impl;
};

// Shared deterministic workload for host and graphics verification.
[[nodiscard]] FForcing WalkStep(std::uint64_t Step);
} // namespace Maho::ComputeDunes
