// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Driver-independent PSO baking recipes (`FMaterialPsoRecipe`, `FMaterialPsoCollection`)
///        and startup prewarm progress reporting (`FMaterialPsoPrewarmProgress`).
///
/// Native pipeline caches can become incompatible across GPUs or driver updates.
/// The reusable material data and startup path include
///   1. **SPIR-V DDC** (`/Saved/MaterialDDC/<sha256>.mspirv`, hardware-independent)
///   2. **PSO Recipe Collection** (`FMaterialPsoCollection`, hardware- & driver-independent JSON/MARC)
///      recorded during QA runs or enumerated offline during Cook
///   3. **Loading-screen Prewarm** (`PrewarmPsoCollection` + `GetPrewarmProgress`) feeding both the
///      live `ShaderMap` and the backend’s opaque pipeline cache (`Load/SavePipelineCacheBytes`)
///   4. **Async PSO creation** for unrecorded runtime combinations.
#pragma once

#include <Material/MaterialIR.h>
#include <Material/MaterialShaderABI.h>
#include <Material/MaterialTypes.h>

#include <cstdint>
#include <string>
#include <vector>

namespace Maho
{

inline constexpr std::uint32_t KMaterialPsoCollectionVersion = 3u;

/// @brief Reflect/Archive-friendly serializable stencil face state (mirrors `FRHIStencilFaceState`).
struct FMaterialPsoStencilDesc
{
	std::uint32_t FailOp      = static_cast<std::uint32_t>(ERHIStencilOp::Keep);
	std::uint32_t PassOp      = static_cast<std::uint32_t>(ERHIStencilOp::Keep);
	std::uint32_t DepthFailOp = static_cast<std::uint32_t>(ERHIStencilOp::Keep);
	std::uint32_t CompareOp   = static_cast<std::uint32_t>(ERHICompareOp::Always);
	std::uint32_t CompareMask = 0xFFu;
	std::uint32_t WriteMask   = 0xFFu;

	[[nodiscard]] static FMaterialPsoStencilDesc FromRhi(const FRHIStencilFaceState& In) noexcept
	{
		FMaterialPsoStencilDesc Out{};
		Out.FailOp      = static_cast<std::uint32_t>(In.FailOp);
		Out.PassOp      = static_cast<std::uint32_t>(In.PassOp);
		Out.DepthFailOp = static_cast<std::uint32_t>(In.DepthFailOp);
		Out.CompareOp   = static_cast<std::uint32_t>(In.CompareOp);
		Out.CompareMask = In.CompareMask;
		Out.WriteMask   = In.WriteMask;
		return Out;
	}

	[[nodiscard]] FRHIStencilFaceState ToRhi() const noexcept
	{
		FRHIStencilFaceState Out{};
		Out.FailOp      = static_cast<ERHIStencilOp>(FailOp);
		Out.PassOp      = static_cast<ERHIStencilOp>(PassOp);
		Out.DepthFailOp = static_cast<ERHIStencilOp>(DepthFailOp);
		Out.CompareOp   = static_cast<ERHICompareOp>(CompareOp);
		Out.CompareMask = CompareMask;
		Out.WriteMask   = WriteMask;
		return Out;
	}

	[[nodiscard]] constexpr bool operator==(const FMaterialPsoStencilDesc&) const noexcept = default;
};

/// @brief Reflect/Archive-friendly serializable render-target and fixed-function descriptor
///        (lossless round-trip with `FMaterialPipelineTargetDesc`).
struct FMaterialPsoTargetDesc
{
	/// The array length is the color attachment count, including zero for depth-only.
	std::vector<std::uint32_t> ColorFormats;
	std::vector<std::uint32_t> ColorBlendModes;
	bool                       bUsePerAttachmentBlend = false;

	std::uint32_t              DepthFormat       = static_cast<std::uint32_t>(ERHIFormat::Unknown);
	bool                       bOverrideDepth    = false;
	bool                       bDepthTest        = false;
	bool                       bDepthWrite       = false;
	std::uint32_t              DepthCompareOp    = static_cast<std::uint32_t>(ERHICompareOp::Greater);

	bool                       bStencilTest      = false;
	FMaterialPsoStencilDesc    StencilFront{};
	FMaterialPsoStencilDesc    StencilBack{};

	bool                       bOverrideCull     = false;
	std::uint32_t              CullMode          = static_cast<std::uint32_t>(ERHICullMode::Back);
	std::uint32_t              FrontFace         = static_cast<std::uint32_t>(ERHIFrontFace::CounterClockwise);
	bool                       bOverrideBlend    = false;
	std::uint32_t              BlendMode         = static_cast<std::uint32_t>(ERHIBlendModeType::Opaque);

	std::uint32_t              Topology          = static_cast<std::uint32_t>(ERHIPrimitiveTopology::TriangleList);
	std::uint32_t              PolygonMode       = static_cast<std::uint32_t>(ERHIPolygonMode::Fill);
	bool                       bDepthClamp       = false;
	bool                       bDepthBias        = false;
	float                      DepthBiasConstant = 0.0f;
	float                      DepthBiasSlope    = 0.0f;
	std::uint32_t              SampleCount       = static_cast<std::uint32_t>(ERHISampleCount::Count1);

	[[nodiscard]] static FMaterialPsoTargetDesc FromTargetDesc(const FMaterialPipelineTargetDesc& In)
	{
		FMaterialPsoTargetDesc Out{};
		if (!In.Targets.IsValid()) return {};
		const std::uint32_t Count = In.Targets.ColorAttachmentCount;
		Out.ColorFormats.reserve(Count);
		Out.ColorBlendModes.reserve(Count);
		for (std::uint32_t I = 0; I < Count; ++I)
		{
			Out.ColorFormats.push_back(static_cast<std::uint32_t>(In.Targets.ColorFormats[I]));
			Out.ColorBlendModes.push_back(static_cast<std::uint32_t>(In.ColorBlendModes[I]));
		}
		Out.bUsePerAttachmentBlend     = In.bUsePerAttachmentBlend;
		Out.DepthFormat                = static_cast<std::uint32_t>(In.Targets.DepthFormat);
		Out.bOverrideDepth             = In.bOverrideDepth;
		Out.bDepthTest                 = In.bDepthTest;
		Out.bDepthWrite                = In.bDepthWrite;
		Out.DepthCompareOp             = static_cast<std::uint32_t>(In.DepthCompareOp);
		Out.bStencilTest               = In.bStencilTest;
		Out.StencilFront               = FMaterialPsoStencilDesc::FromRhi(In.StencilFront);
		Out.StencilBack                = FMaterialPsoStencilDesc::FromRhi(In.StencilBack);
		Out.bOverrideCull              = In.bOverrideCull;
		Out.CullMode                   = static_cast<std::uint32_t>(In.CullMode);
		Out.FrontFace                  = static_cast<std::uint32_t>(In.FrontFace);
		Out.bOverrideBlend             = In.bOverrideBlend;
		Out.BlendMode                  = static_cast<std::uint32_t>(In.BlendMode);
		Out.Topology                   = static_cast<std::uint32_t>(In.Topology);
		Out.PolygonMode                = static_cast<std::uint32_t>(In.PolygonMode);
		Out.bDepthClamp                = In.bDepthClamp;
		Out.bDepthBias                 = In.bDepthBias;
		Out.DepthBiasConstant          = In.DepthBiasConstant;
		Out.DepthBiasSlope             = In.DepthBiasSlope;
		Out.SampleCount                = static_cast<std::uint32_t>(In.Targets.SampleCount);
		return Out;
	}

	[[nodiscard]] FMaterialPipelineTargetDesc ToTargetDesc() const noexcept
	{
		FMaterialPipelineTargetDesc Out{};
		// The archive stores 32-bit values. Validate before conversion so an
		// invalid enum cannot wrap to a valid PSO key (e.g. 256 to Opaque).
		constexpr auto MaxBlend = static_cast<std::uint32_t>(ERHIBlendModeType::PremultipliedAlpha);
		const auto ValidStencil = [](const FMaterialPsoStencilDesc& Face)
		{
			constexpr auto MaxOp = static_cast<std::uint32_t>(ERHIStencilOp::DecrementAndWrap);
			return Face.FailOp <= MaxOp && Face.PassOp <= MaxOp && Face.DepthFailOp <= MaxOp
				&& Face.CompareOp <= static_cast<std::uint32_t>(ERHICompareOp::Never);
		};
		if (ColorFormats.size() > KMaxRHIColorAttachments || DepthFormat > UINT8_MAX || SampleCount > UINT8_MAX
			|| DepthCompareOp > static_cast<std::uint32_t>(ERHICompareOp::Never)
			|| Topology > static_cast<std::uint32_t>(ERHIPrimitiveTopology::PointList)
			|| PolygonMode > static_cast<std::uint32_t>(ERHIPolygonMode::Wireframe)
			|| CullMode > static_cast<std::uint32_t>(ERHICullMode::Front)
			|| FrontFace > static_cast<std::uint32_t>(ERHIFrontFace::Clockwise)
			|| BlendMode > MaxBlend || !ValidStencil(StencilFront) || !ValidStencil(StencilBack))
			return {};
		Out.Targets.ColorAttachmentCount = static_cast<std::uint32_t>(ColorFormats.size());
		for (std::uint32_t I = 0; I < Out.Targets.ColorAttachmentCount; ++I)
		{
			if (ColorFormats[I] > UINT8_MAX || (I < ColorBlendModes.size() && ColorBlendModes[I] > MaxBlend))
				return {};
			Out.Targets.ColorFormats[I] = static_cast<ERHIFormat>(ColorFormats[I]);
			Out.ColorBlendModes[I] = (I < ColorBlendModes.size())
				? static_cast<ERHIBlendModeType>(ColorBlendModes[I])
				: ERHIBlendModeType::Opaque;
		}
		Out.bUsePerAttachmentBlend     = bUsePerAttachmentBlend;
		Out.Targets.DepthFormat        = static_cast<ERHIFormat>(DepthFormat);
		Out.bOverrideDepth             = bOverrideDepth;
		Out.bDepthTest                 = bDepthTest;
		Out.bDepthWrite                = bDepthWrite;
		Out.DepthCompareOp             = static_cast<ERHICompareOp>(DepthCompareOp);
		Out.bStencilTest               = bStencilTest;
		Out.StencilFront               = StencilFront.ToRhi();
		Out.StencilBack                = StencilBack.ToRhi();
		Out.bOverrideCull              = bOverrideCull;
		Out.CullMode                   = static_cast<ERHICullMode>(CullMode);
		Out.FrontFace                  = static_cast<ERHIFrontFace>(FrontFace);
		Out.bOverrideBlend             = bOverrideBlend;
		Out.BlendMode                  = static_cast<ERHIBlendModeType>(BlendMode);
		Out.Topology                   = static_cast<ERHIPrimitiveTopology>(Topology);
		Out.PolygonMode                = static_cast<ERHIPolygonMode>(PolygonMode);
		Out.bDepthClamp                = bDepthClamp;
		Out.bDepthBias                 = bDepthBias;
		Out.DepthBiasConstant          = DepthBiasConstant;
		Out.DepthBiasSlope             = DepthBiasSlope;
		Out.Targets.SampleCount        = static_cast<ERHISampleCount>(SampleCount);
		return Out;
	}
};

/// @brief One driver-independent graphics or compute PSO recipe suitable for offline Cook,
///        QA recording, serialization, and loading-screen prewarming.
struct FMaterialPsoRecipe
{
	FMaterialGuid                      MaterialGuid{};
	FMaterialHash128                   MaterialIrHash{};
	std::string                        MaterialName;
	std::string                        VertexFactoryName;
	std::string                        PassName;
	std::vector<FMaterialIntOverride>  StaticSwitches; ///< Sorted `(Name, IntValue)` (`Bool` as `0/1`)
	bool                               bCompute = false;
	FMaterialPsoTargetDesc             TargetDesc{};

	/// @brief Canonical 128-bit identity for deduplicating recipes across recording/merge/prewarm.
	[[nodiscard]] FMaterialHash128 ComputeRecipeId() const noexcept
	{
		FMaterialHasher H;
		H.AppendText("MahoMaterialPsoRecipeV3");
		H.AppendU64(MaterialGuid.High);
		H.AppendU64(MaterialGuid.Low);
		if (!MaterialGuid.IsValid()) H.AppendText(MaterialName);
		H.AppendHash(MaterialIrHash);
		H.AppendText(VertexFactoryName);
		H.AppendText(PassName);
		H.AppendU32(static_cast<std::uint32_t>(StaticSwitches.size()));
		for (const FMaterialIntOverride& Sw : StaticSwitches)
		{
			H.AppendText(Sw.Name);
			H.AppendU32(static_cast<std::uint32_t>(Sw.Value));
		}
		H.AppendBool(bCompute);
		if (!bCompute)
		{
			H.AppendU32(static_cast<std::uint32_t>(TargetDesc.ColorFormats.size()));
			for (const std::uint32_t Fmt : TargetDesc.ColorFormats)
			{
				H.AppendU32(Fmt);
			}
			H.AppendU32(static_cast<std::uint32_t>(TargetDesc.ColorBlendModes.size()));
			for (const std::uint32_t Blend : TargetDesc.ColorBlendModes)
			{
				H.AppendU32(Blend);
			}
			H.AppendBool(TargetDesc.bUsePerAttachmentBlend);
			H.AppendU32(TargetDesc.DepthFormat);
			H.AppendBool(TargetDesc.bOverrideDepth);
			H.AppendBool(TargetDesc.bDepthTest);
			H.AppendBool(TargetDesc.bDepthWrite);
			H.AppendU32(TargetDesc.DepthCompareOp);
			H.AppendBool(TargetDesc.bStencilTest);
			if (TargetDesc.bStencilTest)
			{
				const auto MixStencil = [&H](const FMaterialPsoStencilDesc& S) noexcept
				{
					H.AppendU32(S.FailOp);
					H.AppendU32(S.PassOp);
					H.AppendU32(S.DepthFailOp);
					H.AppendU32(S.CompareOp);
					H.AppendU32(S.CompareMask);
					H.AppendU32(S.WriteMask);
				};
				MixStencil(TargetDesc.StencilFront);
				MixStencil(TargetDesc.StencilBack);
			}
			H.AppendBool(TargetDesc.bOverrideCull);
			H.AppendU32(TargetDesc.CullMode);
			H.AppendU32(TargetDesc.FrontFace);
			H.AppendBool(TargetDesc.bOverrideBlend);
			H.AppendU32(TargetDesc.BlendMode);
			H.AppendU32(TargetDesc.Topology);
			H.AppendU32(TargetDesc.PolygonMode);
			H.AppendBool(TargetDesc.bDepthClamp);
			H.AppendBool(TargetDesc.bDepthBias);
			H.AppendFloat(TargetDesc.DepthBiasConstant);
			H.AppendFloat(TargetDesc.DepthBiasSlope);
			H.AppendU32(TargetDesc.SampleCount);
		}
		return H.Finalize128();
	}
};

/// @brief Serializable collection of baked/recorded PSO recipes (`.mpsocache` JSON or MARC binary).
struct FMaterialPsoCollection
{
	std::uint32_t                   Version = KMaterialPsoCollectionVersion;
	std::string                     Name;
	std::vector<FMaterialPsoRecipe> Recipes;
};

/// @brief Pass-to-target entry passed into offline Cook enumeration (`CollectCookPsoRecipes`).
struct FMaterialCookPassTarget
{
	std::string                 PassName;
	bool                        bCompute = false;
	FMaterialPipelineTargetDesc TargetDesc{};
};

/// @brief Progress snapshot of active `PrewarmPsoCollection` work (suitable for loading bars).
struct FMaterialPsoPrewarmProgress
{
	std::uint32_t Total     = 0; ///< Total recipes submitted in the active prewarm batch
	std::uint32_t Completed = 0; ///< Ready (hit or built) + Skipped + Failed
	std::uint32_t Built     = 0; ///< Newly built RHI PSOs
	std::uint32_t CacheHits = 0; ///< Already present in ShaderMap
	std::uint32_t Skipped   = 0; ///< Material/template not registered or pruned by `ShouldCompile`
	std::uint32_t Failed    = 0; ///< Shader compile or RHI pipeline creation failed
	bool          bActive   = false; ///< True while prewarm items are still pending or in flight

	[[nodiscard]] constexpr bool IsFinished() const noexcept
	{
		return !bActive && Completed >= Total;
	}

	[[nodiscard]] constexpr float GetFraction() const noexcept
	{
		return (Total == 0u) ? 1.0f : (static_cast<float>(Completed) / static_cast<float>(Total));
	}
};

} // namespace Maho
