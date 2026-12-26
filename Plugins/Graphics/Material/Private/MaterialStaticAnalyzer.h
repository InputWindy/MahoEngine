// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Pure-CPU static analyzer: sandbox validation, feature/usage scan, frozen parameter layout,
///        and canonical SHA-256 content hashing (declaration-order independent).
#pragma once

#include <Material/MaterialIR.h>
#include <Material/MaterialParamLayout.h>
#include <Material/MaterialShaderABI.h>
#include <Material/MaterialTypes.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::MaterialDetail
{

struct FAnalysisOutput
{
	FMaterialStaticAnalysisResult Analysis{};
	FMaterialParamLayout          Layout{};
	FMaterialCompileDiagnostic    Diagnostic{};
	bool                          bSuccess = false;
};

/// @brief Rejects forbidden constructs (`layout(`, `void main`, `#version`, `#extension`,
///        `gl_FragColor`, bare `discard`) outside comments/strings.
[[nodiscard]] bool ValidateSandboxedCode(std::string_view Section, std::string_view Code,
	FMaterialCompileDiagnostic& OutDiag);

/// @brief Runs full CPU analysis: schema validation, sandbox scan, feature detection, frozen layout.
[[nodiscard]] bool AnalyzeMaterialAsset(const FMaterialAsset& Master, FAnalysisOutput& Out);

/// @brief Canonical 128-bit SHA-256 content hash of a Master Material (independent of parameter,
///        usage-tag, code-block, dependency, or extension declaration order; excludes instance values).
[[nodiscard]] FMaterialHash128 ComputeMaterialIrHash(const FMaterialAsset& Master,
	const FMaterialStaticAnalysisResult& Analysis, const FMaterialParamLayout& Layout);

/// @brief Hash of resolved StaticSwitch `(Name, int32)` pairs (supports both Bool 0/1 and Int/Enum tiers).
[[nodiscard]] FMaterialHash128 ComputeStaticSwitchHash(
	const std::vector<std::pair<std::string, std::int32_t>>& SortedSwitches);

/// @brief Hash of compile-time environment (compiler version, coordinate convention, and shader capability bitmask).
[[nodiscard]] FMaterialHash128 ComputeEnvironmentHash(std::uint32_t ShaderCapabilityMask,
	std::string_view CompilerIdentity);

} // namespace Maho::MaterialDetail
