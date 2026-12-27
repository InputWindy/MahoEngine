// Adapted from Maho2 SurfaceCache (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once
#include <SurfaceCache/SurfaceCache.h>

namespace Maho::SurfaceCache::Detail
{
[[nodiscard]] bool Build(std::span<const FMesh>, std::uint32_t, FCapture&, std::string&);
[[nodiscard]] bool Bake(const FSkyDome&, std::uint32_t, FSky&);
}
