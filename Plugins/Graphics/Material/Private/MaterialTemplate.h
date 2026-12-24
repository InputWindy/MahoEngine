// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Named-parameter template substitution (`%{name}`) and `#line` diagnostic mapper.
#pragma once

#include <Material/MaterialIR.h>
#include <Material/MaterialTypes.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::MaterialDetail
{

inline constexpr const char* KTemplateSection = "Template";

/// @brief Deterministic `#line` base for a code block at `BlockIndex` (0 -> 10001, 1 -> 20001, ...).
[[nodiscard]] inline constexpr std::uint32_t GetCodeBlockLineBase(std::uint32_t BlockIndex) noexcept
{
	return (BlockIndex + 1u) * KMaterialCodeBlockLineStride + 1u;
}

/// @brief One registered block's `#line` range `(Name, LineBase)`.
struct FCodeBlockLineAnchor
{
	std::string   Name;
	std::uint32_t LineBase = 0;
};

/// @brief Builds the deterministic sorted `(BlockName, LineBase)` table for a Master Material.
[[nodiscard]] std::vector<FCodeBlockLineAnchor> BuildCodeBlockAnchors(const FMaterialAsset& Master);

/// @brief Single-pass named template substitution (`%{name}`, `%%` -> `%`).
///        Unknown placeholders fail with `OutError` (never silently dropped).
[[nodiscard]] bool ApplyNamedTemplate(std::string_view TemplateText,
	const std::vector<std::pair<std::string, std::string>>& Params,
	std::string& OutText, std::string& OutError);

/// @brief Maps a raw `shaderc` diagnostic log back to `(Section, Line, Column, Message)`.
/// @return `true` when attributed to one of the author code blocks; `false` for template-level errors.
[[nodiscard]] bool MapCompilerDiagnostics(const std::vector<FCodeBlockLineAnchor>& Anchors,
	std::string_view RawLog, std::string_view ShaderName,
	FMaterialCompileDiagnostic& OutDiag);

} // namespace Maho::MaterialDetail
