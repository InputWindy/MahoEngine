// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Pipeline-extensible three-axis template interfaces:
///          1. `IMaterialVertexFactory` — geometry inputs, vertex layout and fetch code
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
#include <Material/SurfaceResources.h>
#include <Material/VertexFactory.h>
#include <RDG/IRDG.h>
#include <ShaderCompiler/GlslParameters.h>
#include <ShaderCompiler/IShaderCompiler.h>

#include <algorithm>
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

	/// @brief True when this permutation uses the bindless texture table.
	bool                                 bBindless = false;
	/// @brief Resolved static-switch values `(Name, IntValue)` sorted by name (`Bool` switches use 0/1;
	///        `Int` switches carry arbitrary compile-time integer/enum tiers).
	std::vector<std::pair<std::string, std::int32_t>> StaticSwitches;

	// ── Standard GLSL building blocks synthesized by the Material mechanism ─────────────────

	/// @brief `#version 460` + optional bindless extension header.
	std::string VersionHeaderGlsl;
	/// @brief Generated typed pass declarations, unified `MaterialParamSSBO` + `MahoParamComp` / `MahoTexRef` /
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

/// Material texture classes. Bindless replaces the ordinary 2D texture range.
struct FMaterialTextureSlots
{
	std::uint32_t Texture2D = 4;
	bool Cube = false;
	bool Array2D = false;
};

/// @brief Binding counts and logical material slots for one pass template.
struct FMaterialPassBindingLayout
{
	// A template owns its layout. Target attachments do not override a compiled shader's ABI.
	FShaderLayout Layout{.UniformBindingCount = 1, .SampledTextureBindingCount = 4, .StorageBufferBindingCount = 1};

	// ── Configurable Material ABI slot placement ──

	/// @brief Logical UBO slot (KMaterialInvalidSlot requires a custom definition, otherwise `0..3`) for the default `FMahoMaterialGlobals` UBO (ignored if template
	///        defines `MAHO_MATERIAL_GLOBALS_DEFINED` and supplies its own `MahoGetMaterialGlobals()`).
	std::uint32_t MaterialGlobalsUboSlot     = 0;
	/// @brief Logical SSBO slot (`0..7`) for `MaterialParamSSBO`.
	std::uint32_t MaterialParamSsboSlot      = 0;
	/// @brief Non-bindless sampled slots in `[BaseSlot, BaseSlot + Count)` within the texture slot limit.
	std::uint32_t MaterialTextureBaseSlot    = 0;
	std::uint32_t MaterialTextureSlotCount   = 4;
	/// @brief Optional sampled texture slot (`0..7`, or `KMaterialInvalidSlot` if unused) for `samplerCube` helper.
	std::uint32_t MaterialCubeTextureSlot    = KMaterialInvalidSlot;
	/// @brief Optional sampled texture slot (`0..7`, or `KMaterialInvalidSlot` if unused) for `sampler2DArray` helper.
	std::uint32_t MaterialArray2DTextureSlot = KMaterialInvalidSlot;

	/// Pass fields come first, then the selected factory fields, optional
	/// named graph resources, material globals, parameter table and textures. This layout stays fixed
	/// across shader variants, even when optimization removes a declaration.
	/// The result owns all metadata needed after the template callback.
	template<class P>
	[[nodiscard]] static FMaterialPassBindingLayout FromParameters(const IMaterialVertexFactory& VF, bool bBindless,
		FMaterialTextureSlots Textures = {}, const FMaterialAsset* Resources = nullptr) noexcept try
	{
		FMaterialPassBindingLayout Out;
		const auto Pass = GetShaderFields<P>();
		const auto Geometry = VF.GetParameterFields();
		Out.FactoryName = VF.GetName();
		Out.FactoryHash = VF.GetCodeHash();
		FVertexInputLayout Inputs;
		VF.GetVertexInputLayout(Inputs);
		Out.VertexStreams = std::move(Inputs.Bindings);
		std::vector<FShaderField> Fields;
		Fields.reserve(Pass.size() + Geometry.size());
		Fields.insert(Fields.end(), Pass.begin(), Pass.end());
		for (const auto& Field : Geometry)
		{
			using K = EShaderField;
			if (Field.Kind == K::ReadTexture || Field.Kind == K::WriteTexture || Field.Kind == K::ReadWriteTexture
				|| Field.Kind == K::WriteBuffer || Field.Kind == K::ReadWriteBuffer)
			{
				Out.Error = "vertex factory requires read-only inputs: " + std::string(Field.Name);
				return Out;
			}
			Fields.push_back(Field);
		}
		if (Resources)
		{
			if (!MaterialResourceDetail::Load(*Resources,Out.ResourceFields))
			{
				Out.Error = "invalid material graph resource metadata";
				return Out;
			}
			for (const auto& Field : Out.ResourceFields) Fields.push_back(Field.Parameter());
		}
		for (const auto& Field : Fields)
		{
			if (Field.Name.starts_with("uMaho") || Field.Name.starts_with("Maho")
				|| Field.Name.starts_with("PARAM_") || Field.Name.starts_with("STATIC_"))
			{
				Out.Error = "reserved material shader name: " + std::string(Field.Name);
				return Out;
			}
		}
		if (!GlslParameters::Emit(Fields, GlslParameters::ESlots::Fixed, Out.Parameters,
			Out.FieldBindings, Out.Declarations, Out.Error)) return Out;

		MaterialResourceDetail::AppendAccessors(Out.ResourceFields,Out.Declarations);
		Out.PassFieldCount = Pass.size();
		Out.Layout = Out.Parameters;
		auto& Total = Out.Layout;
		Total.bUseBindless = bBindless;
		Out.MaterialGlobalsUboSlot = Total.UniformBindingCount++;
		Out.MaterialParamSsboSlot = Total.StorageBufferBindingCount++;
		Out.MaterialTextureBaseSlot = Total.SampledTextureBindingCount;
		Out.MaterialTextureSlotCount = bBindless ? 0u : Textures.Texture2D;
		if (Out.MaterialTextureSlotCount > KMaxSampledTextureBindings)
		{
			Out.Error = "too many material textures";
			return Out;
		}
		Total.SampledTextureBindingCount += Out.MaterialTextureSlotCount;
		if (Textures.Cube) Out.MaterialCubeTextureSlot = Total.SampledTextureBindingCount++;
		if (Textures.Array2D) Out.MaterialArray2DTextureSlot = Total.SampledTextureBindingCount++;
		if (!Out.IsValid(bBindless)) Out.Error = "pass and material resources exceed the shared shader layout";
		return Out;
	}

	catch (...)
	{
		// Template callbacks cannot propagate allocation errors through the
		// module boundary. Return an invalid layout without allocating a message.
		return {};
	}

	/// In GetShaderFields<P>() order. Views are borrowed from this layout.
	[[nodiscard]] std::span<const FShaderBinding> GetParameterBindings() const noexcept
	{
		if (PassFieldCount > FieldBindings.size()) return {};
		return std::span(FieldBindings).first(PassFieldCount);
	}
	[[nodiscard]] std::span<const FShaderBinding> GetVertexParameterBindings() const noexcept
	{
		if (PassFieldCount+ResourceFields.size() > FieldBindings.size()) return {};
		return std::span(FieldBindings).subspan(PassFieldCount,
			FieldBindings.size()-PassFieldCount-ResourceFields.size());
	}
	[[nodiscard]] std::span<const MaterialResourceDetail::FField> GetResourceFields() const noexcept
	{
		return ResourceFields;
	}
	[[nodiscard]] std::span<const FShaderBinding> GetResourceBindings() const noexcept
	{
		if (ResourceFields.size()>FieldBindings.size()) return {};
		return std::span(FieldBindings).last(ResourceFields.size());
	}
	[[nodiscard]] bool Matches(const IMaterialVertexFactory& VF) const noexcept
	{
		return FactoryName == VF.GetName() && FactoryHash == VF.GetCodeHash()
			&& GetVertexParameterBindings().size() == VF.GetParameterFields().size();
	}

	/// Use inside this graph's pass setup. Capture the returned value in the
	/// recorder and call Bind after selecting the matching pipeline.
	template<class VF>
	[[nodiscard]] std::optional<TRDGPassInputs<typename VF::FParameters>> PrepareGeometry(
		FRDGGraphView& Graph, IRDGPassBuilder& Pass, const VF& Factory, typename VF::FParameters Values) const
	{
		if (!IsValid(Layout.bUseBindless) || !Matches(Factory)) return {};
		return Graph.PrepareInputs(Pass, std::move(Values), GetVertexParameterBindings(), VertexStreams);
	}
	[[nodiscard]] std::string_view GetDeclarations() const noexcept { return Declarations; }
	[[nodiscard]] std::string_view GetError() const noexcept { return Error; }

	/// Do not silently move or clamp a template's resource bindings. If a
	/// permutation uses bindless 2D textures its ordinary 2D range is ignored.
	[[nodiscard]] constexpr bool IsValid(bool bBindless) const noexcept
	{
		if (FactoryName.empty() || !FactoryHash.IsValid() || !Error.empty()
			|| Layout.bUseBindless != bBindless || (Layout.PushConstantBytes % 4u) != 0u
			|| Layout.PushConstantBytes < Parameters.PushConstantBytes
			|| Layout.UniformBindingCount < Parameters.UniformBindingCount
			|| Layout.StorageImageBindingCount < Parameters.StorageImageBindingCount
			|| Layout.SampledTextureBindingCount < Parameters.SampledTextureBindingCount
			|| MaterialGlobalsUboSlot < Parameters.UniformBindingCount
			|| MaterialParamSsboSlot < Parameters.StorageBufferBindingCount
			|| MaterialCubeTextureSlot < Parameters.SampledTextureBindingCount
			|| MaterialArray2DTextureSlot < Parameters.SampledTextureBindingCount
			|| Layout.UniformBindingCount > KMaxUniformBindings
			|| Layout.SampledTextureBindingCount > KMaxSampledTextureBindings
			|| Layout.StorageBufferBindingCount > KMaxStorageBufferBindings
			|| Layout.StorageImageBindingCount > KMaxStorageImageBindings
			|| (MaterialGlobalsUboSlot != KMaterialInvalidSlot && MaterialGlobalsUboSlot >= Layout.UniformBindingCount)
			|| MaterialParamSsboSlot >= Layout.StorageBufferBindingCount) return false;

		const auto Count = Layout.SampledTextureBindingCount;
		const auto Size = bBindless ? 0u : MaterialTextureSlotCount;
		if (Size && (MaterialTextureBaseSlot < Parameters.SampledTextureBindingCount
			|| MaterialTextureBaseSlot >= Count || Size > Count - MaterialTextureBaseSlot)) return false;
		const auto FreeSlot = [&](std::uint32_t I)
		{
			return I == KMaterialInvalidSlot || (I < Count
				&& (I < MaterialTextureBaseSlot || I - MaterialTextureBaseSlot >= Size));
		};
		return FreeSlot(MaterialCubeTextureSlot) && FreeSlot(MaterialArray2DTextureSlot)
			&& (MaterialCubeTextureSlot == KMaterialInvalidSlot || MaterialArray2DTextureSlot != MaterialCubeTextureSlot);
	}

private:
	FShaderLayout Parameters{};
	std::string FactoryName;
	FMaterialHash128 FactoryHash{};
	std::vector<FRHIVertexBinding> VertexStreams;
	std::size_t PassFieldCount = 0;
	std::vector<FShaderBinding> FieldBindings;
	std::vector<MaterialResourceDetail::FField> ResourceFields;
	std::string Declarations;
	std::string Error;
};

// Declare exact graph reads during pass setup. Empty layouts require no table,
// bindings or graph reads. A missing or incompatible live resource rejects the pass.
[[nodiscard]] inline std::optional<FPreparedMaterialResources> PrepareMaterialResources(
	FRDGGraphView& Graph, IRDGPassBuilder& Pass, const FMaterialPassBindingLayout& Layout,
	const FMaterialResources& Resources, const FRDGRenderTargetBindingSlots& Targets)
{
	FPreparedMaterialResources Out;
	if (!Layout.IsValid(Layout.Layout.bUseBindless)
		|| !Out.Prepare(Graph,Pass,Layout.GetResourceFields(),Layout.GetResourceBindings(),Resources,Targets)) return {};
	return Out;
}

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

	/// @brief Returns the complete layout for this permutation. Layout.bUseBindless must
	/// match bBindless. Custom auxiliary bindings occupy slots outside the material ranges.
	[[nodiscard]] virtual FMaterialPassBindingLayout GetBindingLayout(
		const FMaterialAsset& Master, const IMaterialVertexFactory& VF, bool bBindless) const noexcept = 0;

	/// @brief Emits complete, legal GLSL 460 source for `Stage` using the pre-built blocks in `Ctx`.
	[[nodiscard]] virtual bool EmitStageGlsl(EShaderStageType Stage, const FMaterialEmitContext& Ctx,
		std::string& OutSource, std::string& OutError) const = 0;

	/// @brief Optionally customizes fixed-function state. The requested TargetDesc.Targets,
	/// shader bindings and bytecode are applied after this callback.
	virtual void CustomizeGraphicsPipelineDesc(const FMaterialAsset& Master,
		const FMaterialPipelineTargetDesc& TargetDesc,
		FRHIGraphicsPipelineState& InOutDesc) const noexcept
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
