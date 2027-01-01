// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeBake/Data.h>
#include <ComputeField/Height.h>

namespace Maho::ComputeBake
{
struct FProduct : FDataProduct
{
    ComputeField::FHeightKey Key;
    std::size_t Executed{};
    std::uint32_t AdvancedSteps{};
};

struct FCheckpointProduct : FDataProduct
{
    ComputeField::FCheckpointKey Key;
    std::size_t Executed{};
    std::uint32_t AdvancedSteps{};
};

// Single writer. Root/Source holds reproducible .mdata + .meta, Root/Content
// holds the validated .masset. Empty cache disables AssetCompiler's disk DDC.
[[nodiscard]] bool Cook(std::shared_ptr<const ComputeField::FQuery> Query, std::string_view Name,
                        const std::filesystem::path& Root, const std::filesystem::path& Cache,
                        FProduct& Product, std::string& Error);

// Validates the supplied prefix even on a source hit. On a miss only the
// suffix runs, with the same height key as an uninterrupted evaluation.
[[nodiscard]] bool Cook(std::shared_ptr<const ComputeField::FQuery> Query,
                        const ComputeField::FCheckpoint& From, std::string_view Name,
                        const std::filesystem::path& Root, const std::filesystem::path& Cache,
                        FProduct& Product, std::string& Error);

// Stores the exact state at Query.TargetStep. Use a different asset stem
// from the height output to keep both products available.
[[nodiscard]] bool CookCheckpoint(std::shared_ptr<const ComputeField::FQuery> Query, std::string_view Name,
                                  const std::filesystem::path& Root, const std::filesystem::path& Cache,
                                  FCheckpointProduct& Product, std::string& Error);

// Call after the producer (including any device readback) has completed.
// The key from the producer and the current demand must agree.
[[nodiscard]] bool CookHeight(ComputeField::FHeightKey Requested, const ComputeField::FSnapshot& Completed,
                              std::string_view Name, const std::filesystem::path& Root,
                              const std::filesystem::path& Cache, FProduct& Product, std::string& Error);
}
