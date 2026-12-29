// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <string_view>

namespace Maho::AssetCompiler::Detail
{
// Exact bytes from the pinned release. An unknown relative name returns an
// empty view. The embedded definitions are immutable for the process lifetime.
[[nodiscard]] std::string_view MaterialXLibrary(std::string_view Name) noexcept;
} // namespace Maho::AssetCompiler::Detail
