// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <string_view>

namespace Maho::AssetCompiler::Detail
{
// Validate the original bytes before MaterialX can merge attributes or skip
// duplicate children. Throws std::runtime_error for invalid or oversized XML.
void CheckMaterialXXml(std::string_view Xml);
} // namespace Maho::AssetCompiler::Detail
