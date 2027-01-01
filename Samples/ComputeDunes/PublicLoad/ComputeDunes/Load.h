// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeDunes/Dunes.h>
#include <ComputeGraph/Types.h>
#include <filesystem>

namespace Maho::ComputeDunes
{
// Standalone hosts must include Asset and VFS in their plugin manifest.
// Mount the directory only during loading. A returned sample owns its field.
// On failure Value is empty, with no automatic substitute.
[[nodiscard]] Compute::TSample<FField> LoadInitial(const std::filesystem::path& Path, FRecipe Recipe = {});
}
