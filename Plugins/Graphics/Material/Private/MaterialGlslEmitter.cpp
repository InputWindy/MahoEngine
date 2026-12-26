// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Implementation of the dynamic-capacity GLSL 460 parameter ABI emitter & built-in `Unlit` model.

#include "MaterialGlslEmitter.h"

#include "MaterialTemplate.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::MaterialDetail
{

namespace
{

[[nodiscard]] std::string SanitizeIdentifier(std::string_view Name)
{
	std::string Out;
	Out.reserve(Name.size() + 1u);
	for (const char Ch : Name)
	{
		const bool bAlpha = (Ch >= 'a' && Ch <= 'z') || (Ch >= 'A' && Ch <= 'Z');
		const bool bDigit = (Ch >= '0' && Ch <= '9');
		Out.push_back((bAlpha || bDigit || Ch == '_') ? Ch : '_');
	}
	if (Out.empty())
	{
		Out = "Unnamed";
	}
	if (Out.front() >= '0' && Out.front() <= '9')
	{
		Out.insert(Out.begin(), '_');
	}
	return Out;
}

[[nodiscard]] std::string BuildParamValueExpr(const FMaterialParamSlot& Slot)
{
	if (Slot.SpaceType == EMaterialParamSpaceType::CustomData)
	{
		const std::string Vec = "MahoCustomData(instId, " + std::to_string(Slot.CustomDataIndex) + "u)";
		switch (Slot.Type)
		{
		case EMaterialParamType::Float:  return "(" + Vec + ".x)";
		case EMaterialParamType::Float2: return "(" + Vec + ".xy)";
		case EMaterialParamType::Float3: return "(" + Vec + ".xyz)";
		case EMaterialParamType::Float4: return Vec;
		case EMaterialParamType::Int:    return "floatBitsToInt(" + Vec + ".x)";
		default:                         return Vec;
		}
	}

	if (Slot.IsTexture())
	{
		return "MahoTexRef(instId, " + std::to_string(Slot.TextureSlotIndex) + "u)";
	}

	if (Slot.Type == EMaterialParamType::Bool)
	{
		return "MahoBoolParam(instId, " + std::to_string(Slot.BoolBitIndex) + "u)";
	}

	const std::uint32_t Linear = Slot.Vec4Offset * 4u + Slot.ComponentOffset;
	const auto          Comp   = [](std::uint32_t Idx)
	{
		return "MahoParamComp(instId, " + std::to_string(Idx) + "u)";
	};

	switch (Slot.Type)
	{
	case EMaterialParamType::Float:
		return Comp(Linear);
	case EMaterialParamType::Float2:
		return "vec2(" + Comp(Linear) + ", " + Comp(Linear + 1u) + ")";
	case EMaterialParamType::Float3:
		return "vec3(" + Comp(Linear) + ", " + Comp(Linear + 1u) + ", " + Comp(Linear + 2u) + ")";
	case EMaterialParamType::Float4:
		return "vec4(" + Comp(Linear) + ", " + Comp(Linear + 1u) + ", "
			+ Comp(Linear + 2u) + ", " + Comp(Linear + 3u) + ")";
	case EMaterialParamType::Int:
		return "floatBitsToInt(" + Comp(Linear) + ")";
	case EMaterialParamType::Mat4:
		return "mat4("
			"vec4(" + Comp(Linear + 0u) + "," + Comp(Linear + 1u) + "," + Comp(Linear + 2u) + "," + Comp(Linear + 3u) + "),"
			"vec4(" + Comp(Linear + 4u) + "," + Comp(Linear + 5u) + "," + Comp(Linear + 6u) + "," + Comp(Linear + 7u) + "),"
			"vec4(" + Comp(Linear + 8u) + "," + Comp(Linear + 9u) + "," + Comp(Linear + 10u) + "," + Comp(Linear + 11u) + "),"
			"vec4(" + Comp(Linear + 12u) + "," + Comp(Linear + 13u) + "," + Comp(Linear + 14u) + "," + Comp(Linear + 15u) + "))";
	default:
		return "0.0";
	}
}

void EmitParameterAbiGlsl(const FMaterialParamLayout& Layout,
	const FMaterialPassBindingLayout& Bindings, bool bBindless,
	EShaderStageType Stage, std::string& Out)
{
	const std::uint32_t UboSlot   = std::min<std::uint32_t>(Bindings.MaterialGlobalsUboSlot, KMaxUniformBindings - 1u);
	const std::uint32_t SsboSlot  = std::min<std::uint32_t>(Bindings.MaterialParamSsboSlot, KMaxStorageBufferBindings - 1u);
	const std::uint32_t SsboBind  = KMaxUniformBindings + KMaxSampledTextureBindings + SsboSlot;
	const std::uint32_t TexBase   = std::min<std::uint32_t>(Bindings.MaterialTextureBaseSlot, KMaxSampledTextureBindings - 1u);
	const std::uint32_t TexMaxCnt = KMaxSampledTextureBindings - TexBase;
	const std::uint32_t TexCount  = std::min<std::uint32_t>(Bindings.MaterialTextureSlotCount, TexMaxCnt);

	Out.clear();
	Out += "// ── Unified Dynamic MaterialParamSSBO ABI (Set 0 Binding " + std::to_string(SsboBind) + ") ──\n";
	Out += "layout(std430, set = 0, binding = " + std::to_string(SsboBind) + ") readonly buffer MahoMaterialParamSSBO {\n";
	Out += "    uint Words[];\n";
	Out += "} uMahoMaterial;\n\n";

	if (bBindless)
	{
		Out += "layout(set = 1, binding = 0) uniform sampler2D uMahoBindlessTextures[];\n\n";
	}
	else if (TexCount > 0u)
	{
		for (std::uint32_t I = 0; I < TexCount; ++I)
		{
			const std::uint32_t Binding = KMaxUniformBindings + TexBase + I;
			Out += "layout(set = 0, binding = " + std::to_string(Binding)
				+ ") uniform sampler2D uMahoMaterialTex" + std::to_string(I) + ";\n";
		}
		Out += "\n";
	}

	const bool bHasCubeSlot = (Bindings.MaterialCubeTextureSlot < KMaxSampledTextureBindings);
	const bool bHasArrSlot  = (Bindings.MaterialArray2DTextureSlot < KMaxSampledTextureBindings);
	if (bHasCubeSlot)
	{
		const std::uint32_t Binding = KMaxUniformBindings + Bindings.MaterialCubeTextureSlot;
		Out += "layout(set = 0, binding = " + std::to_string(Binding) + ") uniform samplerCube uMahoMaterialCube;\n";
	}
	if (bHasArrSlot)
	{
		const std::uint32_t Binding = KMaxUniformBindings + Bindings.MaterialArray2DTextureSlot;
		Out += "layout(set = 0, binding = " + std::to_string(Binding) + ") uniform sampler2DArray uMahoMaterialTexArray;\n";
	}
	if (bHasCubeSlot || bHasArrSlot)
	{
		Out += "\n";
	}

	Out += "struct FMahoMaterialGlobals {\n";
	Out += "    uvec4 Offsets;    // x=HeaderWords, y=ParamWords, z=TexRefWords, w=CustomWords\n";
	Out += "    uvec4 Capacities; // x=MaxInstances, y=MaxParamVec4, z=MaxTexRefs, w=LayoutMagic\n";
	Out += "};\n\n";

	Out += "// Pipelines may define `MAHO_MATERIAL_GLOBALS_DEFINED` and provide `MahoGetMaterialGlobals()`.\n";
	Out += "#ifndef MAHO_MATERIAL_GLOBALS_DEFINED\n";
	Out += "layout(std140, set = 0, binding = " + std::to_string(UboSlot) + ") uniform MahoDefaultMaterialGlobalsUBO {\n";
	Out += "    FMahoMaterialGlobals uMahoGlobals;\n";
	Out += "};\n";
	Out += "FMahoMaterialGlobals MahoGetMaterialGlobals() { return uMahoGlobals; }\n";
	Out += "#endif\n\n";

	Out += "uint MahoSafeInstance(uint instId) {\n";
	Out += "    uint cap = max(MahoGetMaterialGlobals().Capacities.x, 1u);\n";
	Out += "    return (instId < cap) ? instId : 0u;\n";
	Out += "}\n";
	Out += "uint MahoHeaderWord(uint instId, uint wordIdx) {\n";
	Out += "    uint base = MahoGetMaterialGlobals().Offsets.x + MahoSafeInstance(instId) * 16u;\n";
	Out += "    return uMahoMaterial.Words[base + wordIdx];\n";
	Out += "}\n";
	Out += "float MahoParamComp(uint instId, uint linearComp) {\n";
	Out += "    uint vec4Base = MahoHeaderWord(instId, 0u);\n";
	Out += "    uint wordIdx  = MahoGetMaterialGlobals().Offsets.y + vec4Base * 4u + linearComp;\n";
	Out += "    return uintBitsToFloat(uMahoMaterial.Words[wordIdx]);\n";
	Out += "}\n";
	Out += "uint MahoTexRef(uint instId, uint texSlot) {\n";
	Out += "    uint refBase = MahoHeaderWord(instId, 2u);\n";
	Out += "    return uMahoMaterial.Words[MahoGetMaterialGlobals().Offsets.z + refBase + texSlot];\n";
	Out += "}\n";
	Out += "bool MahoBoolParam(uint instId, uint bitIdx) {\n";
	Out += "    return ((MahoHeaderWord(instId, 5u) >> bitIdx) & 1u) != 0u;\n";
	Out += "}\n";
	Out += "float MahoAlphaClipValue(uint instId) {\n";
	Out += "    return uintBitsToFloat(MahoHeaderWord(instId, 8u));\n";
	Out += "}\n";
	Out += "vec4 MahoCustomData(uint instId, uint idx) {\n";
	Out += "    uint base = MahoGetMaterialGlobals().Offsets.w + MahoSafeInstance(instId) * 16u + (idx & 3u) * 4u;\n";
	Out += "    return vec4(\n";
	Out += "        uintBitsToFloat(uMahoMaterial.Words[base + 0u]),\n";
	Out += "        uintBitsToFloat(uMahoMaterial.Words[base + 1u]),\n";
	Out += "        uintBitsToFloat(uMahoMaterial.Words[base + 2u]),\n";
	Out += "        uintBitsToFloat(uMahoMaterial.Words[base + 3u]));\n";
	Out += "}\n";

	if (Stage == EShaderStageType::Fragment)
	{
		Out += "vec4 MahoSampleTexture2D(uint packedRef, vec2 uv) {\n";
		if (bBindless)
		{
			Out += "    uint slot = packedRef & 0x000FFFFFu;\n";
			Out += "    return texture(uMahoBindlessTextures[nonuniformEXT(slot)], uv);\n";
		}
		else if (TexCount > 0u)
		{
			Out += "    uint slot = (packedRef & 0x000FFFFFu) % " + std::to_string(TexCount) + "u;\n";
			for (std::uint32_t I = 0; I + 1u < TexCount; ++I)
			{
				Out += "    if (slot == " + std::to_string(I) + "u) return texture(uMahoMaterialTex"
					+ std::to_string(I) + ", uv);\n";
			}
			Out += "    return texture(uMahoMaterialTex" + std::to_string(TexCount - 1u) + ", uv);\n";
		}
		else
		{
			Out += "    return vec4(1.0);\n";
		}
		Out += "}\n";
	}
	Out += "vec4 MahoSampleTexture2DLod(uint packedRef, vec2 uv, float lod) {\n";
	if (bBindless)
	{
		Out += "    uint slot = packedRef & 0x000FFFFFu;\n";
		Out += "    return textureLod(uMahoBindlessTextures[nonuniformEXT(slot)], uv, lod);\n";
	}
	else if (TexCount > 0u)
	{
		Out += "    uint slot = (packedRef & 0x000FFFFFu) % " + std::to_string(TexCount) + "u;\n";
		for (std::uint32_t I = 0; I + 1u < TexCount; ++I)
		{
			Out += "    if (slot == " + std::to_string(I) + "u) return textureLod(uMahoMaterialTex"
				+ std::to_string(I) + ", uv, lod);\n";
		}
		Out += "    return textureLod(uMahoMaterialTex" + std::to_string(TexCount - 1u) + ", uv, lod);\n";
	}
	else
	{
		Out += "    return vec4(1.0);\n";
	}
	Out += "}\n";

	if (bHasCubeSlot)
	{
		if (Stage == EShaderStageType::Fragment)
		{
			Out += "vec4 MahoSampleTextureCube(uint packedRef, vec3 dir) {\n";
			Out += "    return texture(uMahoMaterialCube, dir);\n";
			Out += "}\n";
		}
		Out += "vec4 MahoSampleTextureCubeLod(uint packedRef, vec3 dir, float lod) {\n";
		Out += "    return textureLod(uMahoMaterialCube, dir, lod);\n";
		Out += "}\n";
	}
	if (bHasArrSlot)
	{
		if (Stage == EShaderStageType::Fragment)
		{
			Out += "vec4 MahoSampleTexture2DArray(uint packedRef, vec2 uv, float layer) {\n";
			Out += "    return texture(uMahoMaterialTexArray, vec3(uv, layer));\n";
			Out += "}\n";
		}
		Out += "vec4 MahoSampleTexture2DArrayLod(uint packedRef, vec2 uv, float layer, float lod) {\n";
		Out += "    return textureLod(uMahoMaterialTexArray, vec3(uv, layer), lod);\n";
		Out += "}\n";
	}
	Out += "\n";

	// Stage-agnostic instance expression: templates may override `MAHO_INSTANCE_ID` (e.g. `mv.InstanceId`
	// in a vertex/WPO block, `uPush.InstanceId` in compute, or default `mp.InstanceId` in fragment).
	Out += "// ── Frozen Parameter Accessor Macros ──\n";
	Out += "#ifndef MAHO_INSTANCE_ID\n";
	Out += "#define MAHO_INSTANCE_ID (mp.InstanceId)\n";
	Out += "#endif\n";
	for (const FMaterialParamSlot& Slot : Layout.Slots)
	{
		if (Slot.SpaceType == EMaterialParamSpaceType::StaticSwitch)
		{
			continue;
		}
		const std::string Ident = SanitizeIdentifier(Slot.Name);
		const std::string Expr  = BuildParamValueExpr(Slot);
		Out += "#define PARAM_FOR_" + Ident + "(instId) (" + Expr + ")\n";
		Out += "#define PARAM_" + Ident + " PARAM_FOR_" + Ident + "(MAHO_INSTANCE_ID)\n";
	}
	Out += "\n";
}

} // namespace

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
	FMaterialEmitContext& OutCtx)
{
	OutCtx = FMaterialEmitContext{};
	OutCtx.Master         = &Master;
	OutCtx.Analysis       = &Analysis;
	OutCtx.Layout         = &Layout;
	OutCtx.VertexFactory  = &VertexFactory;
	OutCtx.ShadingModel   = &ShadingModel;
	OutCtx.bBindless      = bBindless;
	OutCtx.StaticSwitches = SortedStaticSwitches;

	// 1. Version header
	OutCtx.VersionHeaderGlsl = "#version 460\n";
	if (bBindless)
	{
		OutCtx.VersionHeaderGlsl += "#extension GL_EXT_nonuniform_qualifier : require\n";
	}
	OutCtx.VersionHeaderGlsl += "\n";

	// 2. Static switch defines (supports both Bool 0/1 and Int/Enum tiers)
	for (const auto& Sw : SortedStaticSwitches)
	{
		OutCtx.StaticSwitchDefinesGlsl += "#define STATIC_" + SanitizeIdentifier(Sw.first)
			+ " " + std::to_string(Sw.second) + "\n";
	}
	if (!OutCtx.StaticSwitchDefinesGlsl.empty())
	{
		OutCtx.StaticSwitchDefinesGlsl += "\n";
	}

	// 3. Unified dynamic SSBO parameter ABI + PARAM_* macros
	EmitParameterAbiGlsl(Layout, PassBindings, bBindless, Stage, OutCtx.ParameterAbiGlsl);

	// 4. Author code blocks wrapped with deterministic `#line` bases (`#line LineBase` sets the next
	// line in shaderc's glslang preprocessor to `LineBase`, so line 1 of author code == LineBase).
	const std::vector<FCodeBlockLineAnchor> Anchors = BuildCodeBlockAnchors(Master);
	for (const FCodeBlockLineAnchor& Anchor : Anchors)
	{
		const std::string_view RawCode = Master.FindCodeBlock(Anchor.Name);
		std::string            Wrapped;
		Wrapped += "#line " + std::to_string(Anchor.LineBase) + "\n";
		Wrapped.append(RawCode.data(), RawCode.size());
		if (!Wrapped.empty() && Wrapped.back() != '\n')
		{
			Wrapped.push_back('\n');
		}
		Wrapped += "#line 1\n";
		OutCtx.WrappedCodeBlocks.emplace_back(Anchor.Name, Wrapped);
		OutCtx.AuthorCodeBlocksGlsl += "// ── Author Block: " + Anchor.Name + " ──\n";
		OutCtx.AuthorCodeBlocksGlsl += Wrapped;
		OutCtx.AuthorCodeBlocksGlsl += "\n";
	}

	// 5. Shading model library & Vertex factory GLSL
	ShadingModel.EmitLibraryGlsl(OutCtx, OutCtx.ShadingModelLibraryGlsl);
	VertexFactory.EmitGlsl(Stage, OutCtx, OutCtx.VertexFactoryGlsl);
}

// ── Built-in minimal `"Unlit"` shading model ────────────────────────────────────────────────

void FBuiltInUnlitShadingModel::EmitLibraryGlsl(const FMaterialEmitContext&, std::string& OutGlsl) const
{
	OutGlsl = R"(// ── Built-in Unlit Shading Model ──
struct FMaterialPixelParams {
    vec3 WorldPos;
    vec3 WorldNormal;
    vec2 UV0;
    vec4 VertexColor;
    uint InstanceId;
};
struct FMaterialSurfaceOut {
    vec3  BaseColor;
    vec3  Emissive;
    vec3  Normal;
    float Roughness;
    float Metallic;
    float Opacity;
};
FMaterialSurfaceOut MahoDefaultSurface() {
    FMaterialSurfaceOut s;
    s.BaseColor = vec3(1.0);
    s.Emissive  = vec3(0.0);
    s.Normal    = vec3(0.0, 0.0, 1.0);
    s.Roughness = 0.5;
    s.Metallic  = 0.0;
    s.Opacity   = 1.0;
    return s;
}
)";
}

void FBuiltInUnlitShadingModel::EmitEvaluateGlsl(const FMaterialEmitContext&, std::string& OutGlsl) const
{
	OutGlsl = R"(vec4 MahoEvaluateShading(in FMaterialSurfaceOut surf, in FMaterialPixelParams mp) {
    return vec4(surf.BaseColor + surf.Emissive, surf.Opacity);
}
)";
}

FMaterialHash128 FBuiltInUnlitShadingModel::GetCodeHash() const noexcept
{
	FMaterialHasher H;
	H.AppendText("MahoBuiltInShadingModel.Unlit.v1");
	return H.Finalize128();
}

} // namespace Maho::MaterialDetail
