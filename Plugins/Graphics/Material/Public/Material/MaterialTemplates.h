// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Pipeline-extensible three-axis template interfaces:
///          1. `IMaterialVertexFactory` — decoupled shader-side binding for an `RDG::IVertexFactory`
///          2. `IMaterialShadingModel`  — shading/surface model GLSL declarations & evaluation
///          3. `IMaterialPassTemplate`  — pass admission (`ShouldCompile`), stage list, GLSL assembly, PSO state
///
/// Design rule (R1-2): `Plugins/Graphics/Material` owns the mechanism (IR, sandbox, layout, SSBO, DDC,
/// async compilation, hot-reload). Upper rendering pipelines (UI, 2D sprites, mobile forward 3D, PC 3A
/// deferred/VisBuffer/compute) plug in their own policies by registering implementations of these interfaces.
#pragma once

#include <Material/MaterialIR.h>
#include <Material/MaterialParamLayout.h>
#include <Material/MaterialShaderABI.h>
#include <Material/MaterialTypes.h>
#include <RDG/VertexFactory.h>
#include <ShaderCompiler/IShaderCompiler.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

// ── Emission context passed by Material mechanism to registered templates ───────────────────

/// @brief Read-only emission context constructed by the Material emitter for one `(Material, VF, Pass)` job.
struct FMaterialEmitContext
{
	const FMaterialAsset*                Master       = nullptr;
	const FMaterialStaticAnalysisResult* Analysis     = nullptr;
	const FMaterialParamLayout*          Layout       = nullptr;
	const class IMaterialVertexFactory*  VertexFactory = nullptr;
	const class IMaterialShadingModel*   ShadingModel  = nullptr;

	/// @brief True on HighEnd bindless devices (Set 1 bindless table); false on Desktop/Mobile Set 0 fallback.
	bool                                 bBindless = false;
	/// @brief Resolved static-switch values `(Name, IntValue)` sorted by name (`Bool` switches use 0/1;
	///        `Int` switches carry arbitrary compile-time integer/enum tiers).
	std::vector<std::pair<std::string, std::int32_t>> StaticSwitches;

	// ── Standard GLSL building blocks synthesized by the Material mechanism ─────────────────

	/// @brief `#version 460` + optional bindless extension header.
	std::string VersionHeaderGlsl;
	/// @brief Unified `MaterialParamSSBO` (`set = 0, binding = 12`) + `MahoParamComp` / `MahoTexRef` /
	///        `MahoCustomData` / `MahoBoolParam` / `MahoSampleTexture` helpers + `PARAM_<Name>` macros.
	std::string ParameterAbiGlsl;
	/// @brief `STATIC_<Name>` `#define` lines from resolved `StaticSwitch` values.
	std::string StaticSwitchDefinesGlsl;
	/// @brief Shading model's shared library / surface-struct GLSL snippet.
	std::string ShadingModelLibraryGlsl;
	/// @brief Vertex factory's input declarations & vertex-fetch GLSL snippet.
	std::string VertexFactoryGlsl;
	/// @brief Sandboxed author code blocks wrapped with `#line <base>` anchors so compiler diagnostics
	///        map back to `(Section, Line)`.
	std::string AuthorCodeBlocksGlsl;

	/// @brief Lookup one author code block already wrapped with `#line` (empty if absent).
	[[nodiscard]] std::string_view FindWrappedCodeBlock(std::string_view BlockName) const noexcept
	{
		for (const auto& Entry : WrappedCodeBlocks)
		{
			if (Entry.first == BlockName)
			{
				return Entry.second;
			}
		}
		return {};
	}

	/// @brief Per-block `#line`-wrapped GLSL snippets (name -> wrapped code).
	std::vector<std::pair<std::string, std::string>> WrappedCodeBlocks;
};

// ── Axis 1: Vertex Factory (decoupled from RDG::IVertexFactory) ─────────────────────────────

/// @brief Shader-side counterpart to `RDG::IVertexFactory` (matched optionally by `GetRdgTypeId()`).
///        Keeps `Plugins/Graphics/RDG` completely free of GLSL or material concepts.
class IMaterialVertexFactory
{
public:
	virtual ~IMaterialVertexFactory() = default;

	/// @brief Stable unique name (e.g. `"UIQuad"`, `"Sprite2D"`, `"LocalMesh3D"`, `"GpuDrivenCluster"`).
	[[nodiscard]] virtual std::string_view GetName() const noexcept = 0;

	/// @brief Optional link to an `RDG::IVertexFactory::GetTypeId()` (`nullptr` for compute / vertexless VF).
	[[nodiscard]] virtual const void* GetRdgTypeId() const noexcept { return nullptr; }

	/// @brief Optional usage tag checked against `FMaterialAsset::UsageTags` (empty = always allowed).
	[[nodiscard]] virtual std::string_view GetUsageTag() const noexcept { return {}; }

	/// @brief Returns the RHI vertex bindings & attributes for graphics PSO creation.
	virtual void GetVertexInputLayout(FVertexInputLayout& OutLayout) const = 0;

	/// @brief Emits GLSL vertex input declarations and fetch helper(s) for `Stage`.
	virtual void EmitGlsl(EShaderStageType Stage, const FMaterialEmitContext& Ctx,
		std::string& OutGlsl) const = 0;

	/// @brief Content hash of this VF's layout & GLSL code (invalidates DDC when VF code changes).
	[[nodiscard]] virtual FMaterialHash128 GetCodeHash() const noexcept = 0;
};

// ── Axis 2: Shading Model ───────────────────────────────────────────────────────────────────

/// @brief Extensible shading model registered by name (e.g. `"Unlit"`, `"DefaultLit"`, `"Sprite2D"`).
///        Future 3D PBR presets / L1 `.mmatlayer` stacks inject their shared BRDF library right here.
class IMaterialShadingModel
{
public:
	virtual ~IMaterialShadingModel() = default;

	[[nodiscard]] virtual std::string_view GetName() const noexcept = 0;

	/// @brief Emits `FMaterialSurfaceOut` struct definition, default initializer, and shared math/BRDF library.
	virtual void EmitLibraryGlsl(const FMaterialEmitContext& Ctx, std::string& OutGlsl) const = 0;

	/// @brief Emits the shading evaluation function (e.g. `vec4 MahoEvaluateShading(...)`).
	virtual void EmitEvaluateGlsl(const FMaterialEmitContext& Ctx, std::string& OutGlsl) const = 0;

	/// @brief Content hash of this shading model's GLSL library (invalidates DDC on model edits).
	[[nodiscard]] virtual FMaterialHash128 GetCodeHash() const noexcept = 0;
};

// ── Axis 3: Pass Template ───────────────────────────────────────────────────────────────────

/// @brief Set 0 descriptor binding counts & Material ABI slot assignments for one pass template.
struct FMaterialPassBindingLayout
{
	std::uint32_t PushConstantBytes          = 0;
	std::uint32_t UniformBindingCount        = 1; ///< UBO bindings 0..3
	std::uint32_t SampledTextureBindingCount = 4; ///< Sampled texture bindings 4..11 on Desktop/Mobile (0 on Bindless)
	std::uint32_t StorageBufferBindingCount  = 1; ///< SSBO bindings 12..19
	std::uint32_t StorageImageBindingCount   = 0; ///< Storage image bindings 20..23

	// ── Configurable Material ABI slot placement (so pipelines never collide on Set 0 slots) ──

	/// @brief Logical UBO slot (`0..3`) for the default `FMahoMaterialGlobals` UBO (ignored if template
	///        defines `MAHO_MATERIAL_GLOBALS_DEFINED` and supplies its own `MahoGetMaterialGlobals()`).
	std::uint32_t MaterialGlobalsUboSlot     = 0;
	/// @brief Logical SSBO slot (`0..7`, mapped to Vulkan Set 0 binding `12 + slot`) for `MaterialParamSSBO`.
	std::uint32_t MaterialParamSsboSlot      = 0;
	/// @brief Non-bindless Set 0 sampled texture slot range (`[BaseSlot, BaseSlot + Count)` within `0..7`,
	///        mapped to Vulkan Set 0 bindings `4 + slot`). Allows up to 8 2D textures + optional Cube/Array2D.
	std::uint32_t MaterialTextureBaseSlot    = 0;
	std::uint32_t MaterialTextureSlotCount   = 4;
	/// @brief Optional Set 0 slot (`0..7`, or `KMaterialInvalidSlot` if unused) for `samplerCube` helper.
	std::uint32_t MaterialCubeTextureSlot    = KMaterialInvalidSlot;
	/// @brief Optional Set 0 slot (`0..7`, or `KMaterialInvalidSlot` if unused) for `sampler2DArray` helper.
	std::uint32_t MaterialArray2DTextureSlot = KMaterialInvalidSlot;
};

/// @brief Extensible rendering pass template registered by upper rendering pipelines.
///        Owns permutation pruning (`ShouldCompile`), stage selection, final GLSL assembly, and PSO setup.
class IMaterialPassTemplate
{
public:
	virtual ~IMaterialPassTemplate() = default;

	/// @brief Stable pass name (e.g. `"UI.Main"`, `"Sprite2D.Base"`, `"Forward3D.Main"`,
	///        `"Deferred3D.GBuffer"`, `"VisBuffer.ComputeShade"`).
	[[nodiscard]] virtual std::string_view GetName() const noexcept = 0;

	/// @brief Authoritative permutation pruning gate for `(Master, Analysis, VF)`.
	///        Returning `false` skips compilation completely (e.g. shared opaque depth PSO, domain mismatch).
	[[nodiscard]] virtual bool ShouldCompile(const FMaterialAsset& Master,
		const FMaterialStaticAnalysisResult& Analysis,
		const IMaterialVertexFactory& VertexFactory) const noexcept = 0;

	/// @brief Returns the shader stages this pass requires (e.g. `{Vertex, Fragment}`, `{Vertex}`, `{Compute}`).
	[[nodiscard]] virtual std::vector<EShaderStageType> GetRequiredStages(
		const FMaterialAsset& Master,
		const FMaterialStaticAnalysisResult& Analysis) const = 0;

	/// @brief Returns Set 0 resource binding counts & push-constant size for this pass.
	[[nodiscard]] virtual FMaterialPassBindingLayout GetBindingLayout(
		const FMaterialAsset& Master, bool bBindless) const noexcept = 0;

	/// @brief Emits complete, legal GLSL 460 source for `Stage` using the pre-built blocks in `Ctx`.
	[[nodiscard]] virtual bool EmitStageGlsl(EShaderStageType Stage, const FMaterialEmitContext& Ctx,
		std::string& OutSource, std::string& OutError) const = 0;

	/// @brief Optionally customizes the graphics PSO descriptor after the mechanism fills standard fields.
	virtual void CustomizeGraphicsPipelineDesc(const FMaterialAsset& Master,
		const FMaterialPipelineTargetDesc& TargetDesc,
		FRHIGraphicsPipelineDesc& InOutDesc) const noexcept
	{
		(void)Master;
		(void)TargetDesc;
		(void)InOutDesc;
	}

	/// @brief Optional fallback GLSL emitted while a material is asynchronously compiling.
	///        Return `false` to use the mechanism's built-in magenta/grey checkerboard fallback.
	[[nodiscard]] virtual bool EmitFallbackStageGlsl(EShaderStageType Stage,
		const FMaterialEmitContext& Ctx, std::string& OutSource) const
	{
		(void)Stage;
		(void)Ctx;
		(void)OutSource;
		return false;
	}

	/// @brief Content hash of this pass template's shader logic (invalidates DDC when template changes).
	[[nodiscard]] virtual FMaterialHash128 GetCodeHash() const noexcept = 0;
};

} // namespace Maho
