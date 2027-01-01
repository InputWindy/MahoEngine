// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Asset/IAsset.h>
#include <ComputeGraph/Graph.h>
#include <ComputeGraph/Rows.h>

namespace Maho::Charge
{
// A bank of independent cells. One normalized charge per cell is the complete
// Markov state. Feed is in units of 1/256 capacity per tick.
inline constexpr std::uint32_t Cells = 4096;
inline constexpr std::string_view TypeTag = "Charge.Checkpoint";
inline constexpr std::size_t MaxBytes = 40 + 4 * Cells;
using FState = std::vector<Compute::Expr::FValue>;
using FCheckpoint = Compute::TSample<FState>;

struct FRecipe
{
    std::uint32_t First{}, Count{}, Step{};
    std::int32_t Feed{};
    [[nodiscard]] bool Valid() const noexcept;
};

struct FModel
{
    Compute::FGraph Plan;
    Compute::TResourceRef<FState> Previous = Plan.Input<FState>("Previous");
    Compute::TResourceRef<std::int32_t> Feed = Plan.Input<std::int32_t>("Feed");
    Compute::TResourceRef<FState> Next;
    Compute::FRevision Revision{};

    FModel();
    [[nodiscard]] FCheckpoint Initial(const FRecipe& Input) const;
    [[nodiscard]] bool Bind(Compute::FRun& Run, std::int32_t Value) const;
    [[nodiscard]] Compute::FRevision Produced(const Compute::FRun& Run) const;
    [[nodiscard]] FCheckpoint Replay(const FRecipe& Input) const;
    [[nodiscard]] bool Advance(FCheckpoint& From, std::span<const std::int32_t> Future) const;
private:
    explicit FModel(std::shared_ptr<const Compute::Expr::FProgram> Program);
};

// The caller supplies its expected domain, never a key taken from the file.
struct FKey
{
    FRecipe Recipe;
    Compute::FRevision Program{};
    [[nodiscard]] Compute::FRevision Version() const;
    [[nodiscard]] Compute::FRevision InitialVersion() const;
    [[nodiscard]] static Compute::FRevision Extend(Compute::FRevision Program,
        Compute::FRevision Previous, std::uint64_t Step, std::int32_t Feed);
    [[nodiscard]] bool Encode(const FCheckpoint& Sample, std::vector<std::byte>& Bytes) const;
    [[nodiscard]] FCheckpoint Decode(std::span<const std::byte> Bytes) const;
    [[nodiscard]] FCheckpoint Decode(const IAssetObject& Object, FAssetGuid Guid) const;
};
}
