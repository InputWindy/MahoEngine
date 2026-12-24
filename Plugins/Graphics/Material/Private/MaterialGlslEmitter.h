// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Pipeline-agnostic GLSL 460 building-block emitter (`BuildMaterialEmitContext`) and
///        built-in minimal `Unlit` shading model preset.
#pragma once

#include <Material/MaterialTemplates.h>

#include <string>
#include <utility>
#include <vector>

namespace Maho::MaterialDetail
{

/// @brief Populates `FMaterialEmitContext` with all standard GLSL 460 building blocks:
///        version header, configurable-slot `MaterialParamSSBO` helpers (incl. 2D/Cube/Array2D) &
///        stage-agnostic `PARAM_<Name>` macros, `STATIC_<Name>` defines (Bool & Int/Enum),
///        `#line`-anchored author code blocks, shading model library, and VF snippet.
void BuildMaterialEmitContext(
	const FMaterialAsset& Master,
	const FMaterialStaticAnalysisResult& Analysis,
	const FMaterialParamLayout& Layout,
	const IMaterialVertexFactory& VertexFactory,
	const IMaterialShadingModel& ShadingModel,
	const FMaterialPassBindingLayout& PassBindings,
	const std::vector<std::pair<std::string, std::int32_t>>& SortedStaticSwitches,
	bool bBindless,
	EShaderStageType Stage,
	FMaterialEmitContext& OutCtx);

/// @brief Built-in zero-configuration `"Unlit"` shading model (usable by UI, 2D, and 3D pipelines).
class FBuiltInUnlitShadingModel final : public IMaterialShadingModel
{
public:
	[[nodiscard]] std::string_view GetName() const noexcept override { return "Unlit"; }
	void EmitLibraryGlsl(const FMaterialEmitContext& Ctx, std::string& OutGlsl) const override;
	void EmitEvaluateGlsl(const FMaterialEmitContext& Ctx, std::string& OutGlsl) const override;
	[[nodiscard]] FMaterialHash128 GetCodeHash() const noexcept override;
};

} // namespace Maho::MaterialDetail
