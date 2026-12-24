// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Typed Material IR: L0 Master (`FMaterialAsset`), L2 Instance (`FMaterialInstanceAsset`),
///        and L3 per-render-instance custom data, plus future-proof extension hooks (e.g. L1 layers).
///
/// Design rules:
///   - Plain default-constructible structs (no unions, bitfields, or raw pointers) so `Reflect` +
///     `Archive` serialize them cleanly to UTF-8 JSON and compact MARC binary.
///   - Pipeline-agnostic: `Domain`, `ShadingModel`, `UsageTags`, and `CodeBlocks` use open string
///     identifiers so UI, 2D sprites, mobile forward 3D, and PC 3A pipelines register their own
///     policies without changing this schema.
///   - Zero-recompile instances: parameter schema is frozen on L0 Master; L2 Instances only store
///     override values (except `StaticSwitch` overrides, which explicitly participate in shader keys).
#pragma once

#include <Material/MaterialTypes.h>
#include <Math/IMath.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

/// @brief One declared parameter of a Master Material (schema entry + default value).
///        Declaration order does not affect GPU layout or content hash (sorted by `(SpaceType, Name)`).
struct FMaterialParamDesc
{
	std::string             Name;
	EMaterialParamType      Type      = EMaterialParamType::Float;
	EMaterialParamSpaceType SpaceType = EMaterialParamSpaceType::Uniform;

	FVec4                   DefaultFloat4{ 0.0f, 0.0f, 0.0f, 1.0f };
	/// @brief Default matrix columns (column-major, used when `Type == EMaterialParamType::Mat4`).
	FVec4                   DefaultMatCol0{ 1.0f, 0.0f, 0.0f, 0.0f };
	FVec4                   DefaultMatCol1{ 0.0f, 1.0f, 0.0f, 0.0f };
	FVec4                   DefaultMatCol2{ 0.0f, 0.0f, 1.0f, 0.0f };
	FVec4                   DefaultMatCol3{ 0.0f, 0.0f, 0.0f, 1.0f };
	std::int32_t            DefaultInt  = 0;
	bool                    DefaultBool = false;
	FMaterialGuid           DefaultTextureGuid{};
	std::uint32_t           DefaultTextureSlot = FMaterialTextureRef::KDefaultWhiteSlot;

	[[nodiscard]] FMat4 GetDefaultMatrix() const noexcept
	{
		FMat4 Mat{};
		Mat.M[0]  = DefaultMatCol0.X; Mat.M[1]  = DefaultMatCol0.Y; Mat.M[2]  = DefaultMatCol0.Z; Mat.M[3]  = DefaultMatCol0.W;
		Mat.M[4]  = DefaultMatCol1.X; Mat.M[5]  = DefaultMatCol1.Y; Mat.M[6]  = DefaultMatCol1.Z; Mat.M[7]  = DefaultMatCol1.W;
		Mat.M[8]  = DefaultMatCol2.X; Mat.M[9]  = DefaultMatCol2.Y; Mat.M[10] = DefaultMatCol2.Z; Mat.M[11] = DefaultMatCol2.W;
		Mat.M[12] = DefaultMatCol3.X; Mat.M[13] = DefaultMatCol3.Y; Mat.M[14] = DefaultMatCol3.Z; Mat.M[15] = DefaultMatCol3.W;
		return Mat;
	}

	void SetDefaultMatrix(const FMat4& Mat) noexcept
	{
		DefaultMatCol0 = { Mat.M[0],  Mat.M[1],  Mat.M[2],  Mat.M[3]  };
		DefaultMatCol1 = { Mat.M[4],  Mat.M[5],  Mat.M[6],  Mat.M[7]  };
		DefaultMatCol2 = { Mat.M[8],  Mat.M[9],  Mat.M[10], Mat.M[11] };
		DefaultMatCol3 = { Mat.M[12], Mat.M[13], Mat.M[14], Mat.M[15] };
	}

	float                   MinValue    = 0.0f;
	float                   MaxValue    = 1.0f;
	std::string             UiGroup;
	bool                    bDeprecated = false;
};

/// @brief One named sandboxed GLSL function-body block authored on a Master Material.
///        Conventional names: `"Surface"`, `"VertexOffset"`, `"CustomLighting"`; pipelines may define more.
struct FMaterialCodeBlock
{
	std::string Name; ///< e.g. "Surface", "VertexOffset", "CustomLighting"
	std::string Code; ///< GLSL function body (never a complete shader)
};

/// @brief Forward-compatible typed dependency reference (reserved for L1 layers, sub-graphs, textures, etc.).
struct FMaterialDependencyRef
{
	std::string   Kind; ///< e.g. "Layer", "Texture", "Function"
	std::string   Name;
	FMaterialGuid Guid{};
};

/// @brief Forward-compatible key/value extension entry hashed into the canonical IR digest.
///        Enables pipeline-specific policies (e.g. Outline params, RVT flags, L1 layer blend stack)
///        without hard-coding 3D-only structs into the core mechanism schema.
struct FMaterialExtensionEntry
{
	std::string Key;
	std::string Value;
};

/// @brief L0 Master Material asset (`.mmat`).
struct FMaterialAsset
{
	std::string   Name;
	FMaterialGuid Guid{};
	std::uint32_t Version = KMaterialAssetVersion;

	/// @brief Open pipeline domain name (e.g. `"Surface"`, `"UI"`, `"Sprite2D"`, `"PostProcess"`).
	std::string            Domain       = "Surface";
	/// @brief Open shading model name (e.g. `"Unlit"`, `"DefaultLit"`, `"StylizedToon"`).
	std::string            ShadingModel = "Unlit";
	EMaterialBlendModeType BlendMode    = EMaterialBlendModeType::Opaque;

	/// @brief `ERHICullMode` stored as `uint32` (0 None / 1 Back / 2 Front); `bTwoSided` forces None.
	std::uint32_t CullMode       = static_cast<std::uint32_t>(ERHICullMode::Back);
	bool          bTwoSided      = false;
	bool          bDepthTest     = true;
	bool          bDepthWrite    = true;
	float         AlphaClipValue = 0.5f;
	bool          bCastShadow    = true;
	bool          bReceiveShadow = true;

	/// @brief Open tags restricting which vertex factories / pipelines may compile this material.
	///        Empty means "no tag restriction (admitted by pass template policy)".
	std::vector<std::string> UsageTags;

	/// @brief Parameter schema (frozen on registration).
	std::vector<FMaterialParamDesc> Params;

	/// @brief Named sandboxed author code blocks.
	std::vector<FMaterialCodeBlock> CodeBlocks;

	/// @brief Optional forward-compatible asset dependencies (e.g. future L1 `.mmatlayer` slots).
	std::vector<FMaterialDependencyRef> Dependencies;

	/// @brief Optional forward-compatible pipeline-specific compile-time metadata.
	std::vector<FMaterialExtensionEntry> Extensions;

	[[nodiscard]] const FMaterialParamDesc* FindParam(std::string_view ParamName) const noexcept
	{
		for (const FMaterialParamDesc& Param : Params)
		{
			if (Param.Name == ParamName)
			{
				return &Param;
			}
		}
		return nullptr;
	}

	[[nodiscard]] std::string_view FindCodeBlock(std::string_view BlockName) const noexcept
	{
		for (const FMaterialCodeBlock& Block : CodeBlocks)
		{
			if (Block.Name == BlockName)
			{
				return Block.Code;
			}
		}
		return {};
	}

	void SetCodeBlock(std::string_view BlockName, std::string Code)
	{
		for (FMaterialCodeBlock& Block : CodeBlocks)
		{
			if (Block.Name == BlockName)
			{
				Block.Code = std::move(Code);
				return;
			}
		}
		CodeBlocks.push_back(FMaterialCodeBlock{ std::string(BlockName), std::move(Code) });
	}

	[[nodiscard]] bool HasUsageTag(std::string_view Tag) const noexcept
	{
		if (UsageTags.empty())
		{
			return true;
		}
		for (const std::string& Entry : UsageTags)
		{
			if (Entry == Tag)
			{
				return true;
			}
		}
		return false;
	}

	[[nodiscard]] std::string_view FindExtension(std::string_view Key) const noexcept
	{
		for (const FMaterialExtensionEntry& Ext : Extensions)
		{
			if (Ext.Key == Key)
			{
				return Ext.Value;
			}
		}
		return {};
	}

	[[nodiscard]] constexpr bool IsTranslucent() const noexcept
	{
		return BlendMode == EMaterialBlendModeType::Translucent
			|| BlendMode == EMaterialBlendModeType::Additive
			|| BlendMode == EMaterialBlendModeType::PremultipliedAlpha;
	}
};

// ── L2 Material Instance (`.mmatinst`, zero-recompile value overrides) ──────────────────────

struct FMaterialScalarOverride
{
	std::string Name;
	float       Value = 0.0f;
};

struct FMaterialVectorOverride
{
	std::string Name;
	FVec4       Value{ 0.0f, 0.0f, 0.0f, 1.0f };
};

struct FMaterialIntOverride
{
	std::string  Name;
	std::int32_t Value = 0;
};

struct FMaterialBoolOverride
{
	std::string Name;
	bool        Value = false;
};

struct FMaterialTextureOverride
{
	std::string   Name;
	FMaterialGuid TextureGuid{};
	std::uint32_t PackedRef = 0; ///< `FMaterialTextureRef::Packed`
};

struct FMaterialMatrixOverride
{
	std::string Name;
	FVec4       Col0{ 1.0f, 0.0f, 0.0f, 0.0f };
	FVec4       Col1{ 0.0f, 1.0f, 0.0f, 0.0f };
	FVec4       Col2{ 0.0f, 0.0f, 1.0f, 0.0f };
	FVec4       Col3{ 0.0f, 0.0f, 0.0f, 1.0f };

	[[nodiscard]] FMat4 ToMat4() const noexcept
	{
		FMat4 Mat{};
		Mat.M[0]  = Col0.X; Mat.M[1]  = Col0.Y; Mat.M[2]  = Col0.Z; Mat.M[3]  = Col0.W;
		Mat.M[4]  = Col1.X; Mat.M[5]  = Col1.Y; Mat.M[6]  = Col1.Z; Mat.M[7]  = Col1.W;
		Mat.M[8]  = Col2.X; Mat.M[9]  = Col2.Y; Mat.M[10] = Col2.Z; Mat.M[11] = Col2.W;
		Mat.M[12] = Col3.X; Mat.M[13] = Col3.Y; Mat.M[14] = Col3.Z; Mat.M[15] = Col3.W;
		return Mat;
	}

	static FMaterialMatrixOverride FromMat4(std::string InName, const FMat4& Mat)
	{
		FMaterialMatrixOverride O{};
		O.Name = std::move(InName);
		O.Col0 = { Mat.M[0],  Mat.M[1],  Mat.M[2],  Mat.M[3]  };
		O.Col1 = { Mat.M[4],  Mat.M[5],  Mat.M[6],  Mat.M[7]  };
		O.Col2 = { Mat.M[8],  Mat.M[9],  Mat.M[10], Mat.M[11] };
		O.Col3 = { Mat.M[12], Mat.M[13], Mat.M[14], Mat.M[15] };
		return O;
	}
};

/// @brief L2 Material Instance descriptor (`.mmatinst`).
///        Supports optional parent-instance inheritance chains (up to `KMaterialMaxInstanceDepth`).
struct FMaterialInstanceAsset
{
	std::string   Name;
	FMaterialGuid Guid{};
	std::uint32_t Version = KMaterialAssetVersion;

	/// @brief Parent Master handle (runtime) and GUID (serialized).
	FMaterialHandle         ParentMaterial{};
	FMaterialGuid           ParentMaterialGuid{};
	/// @brief Optional parent Instance handle for chained overrides (cycle-checked).
	FMaterialInstanceHandle ParentInstance{};
	FMaterialGuid           ParentInstanceGuid{};

	std::vector<FMaterialScalarOverride>  Scalars;
	std::vector<FMaterialVectorOverride>  Vectors;
	std::vector<FMaterialIntOverride>     Ints;
	std::vector<FMaterialBoolOverride>    Bools;
	std::vector<FMaterialTextureOverride> Textures;
	std::vector<FMaterialMatrixOverride>  Matrices;

	/// @brief L3 per-instance custom data (`vec4[0..3]`).
	FVec4 CustomData0{ 0.0f, 0.0f, 0.0f, 0.0f };
	FVec4 CustomData1{ 0.0f, 0.0f, 0.0f, 0.0f };
	FVec4 CustomData2{ 0.0f, 0.0f, 0.0f, 0.0f };
	FVec4 CustomData3{ 0.0f, 0.0f, 0.0f, 0.0f };
};

} // namespace Maho
