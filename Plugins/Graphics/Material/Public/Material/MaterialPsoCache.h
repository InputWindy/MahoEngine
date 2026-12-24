// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Driver-independent PSO baking recipes (`FMaterialPsoRecipe`, `FMaterialPsoCollection`)
///        and startup prewarm progress reporting (`FMaterialPsoPrewarmProgress`).
///
/// Commercial games cannot ship only a driver-bound `VkPipelineCache` because driver binaries
/// invalidate across GPU models and driver updates. Instead they pair:
///   1. **SPIR-V DDC** (`/Saved/MaterialDDC/<sha256>.mspirv`, hardware-independent)
///   2. **PSO Recipe Collection** (`FMaterialPsoCollection`, hardware- & driver-independent JSON/MARC)
///      recorded during QA runs or enumerated offline during Cook
///   3. **Loading-screen Prewarm** (`PrewarmPsoCollection` + `GetPrewarmProgress`) feeding both the
///      live `ShaderMap` and `IRHI`'s persistent `VkPipelineCache` (`Load/SavePipelineCacheBytes`)
///   4. **Async PSO creation** for any unrecorded runtime combination so gameplay stays stutter-free.
#pragma once

#include <Material/MaterialIR.h>
#include <Material/MaterialShaderABI.h>
#include <Material/MaterialTypes.h>

#include <cstdint>
#include <string>
#include <vector>

namespace Maho
{

inline constexpr std::uint32_t KMaterialPsoCollectionVersion = 1u;

/// @brief Reflect/Archive-friendly serializable stencil face state (mirrors `FRHIStencilFaceState`).
struct FMaterialPsoStencilDesc
{
	std::uint32_t FailOp      = static_cast<std::uint32_t>(ERHIStencilOp::Keep);
	std::uint32_t PassOp      = static_cast<std::uint32_t>(ERHIStencilOp::Keep);
	std::uint32_t DepthFailOp = static_cast<std::uint32_t>(ERHIStencilOp::Keep);
	std::uint32_t CompareOp   = static_cast<std::uint32_t>(ERHICompareOp::Always);
	std::uint32_t CompareMask = 0xFFu;
	std::uint32_t WriteMask   = 0xFFu;
	std::uint32_t Reference   = 0u;

	[[nodiscard]] static FMaterialPsoStencilDesc FromRhi(const FRHIStencilFaceState& In) noexcept
	{
		FMaterialPsoStencilDesc Out{};
		Out.FailOp      = static_cast<std::uint32_t>(In.FailOp);
		Out.PassOp      = static_cast<std::uint32_t>(In.PassOp);
		Out.DepthFailOp = static_cast<std::uint32_t>(In.DepthFailOp);
		Out.CompareOp   = static_cast<std::uint32_t>(In.CompareOp);
		Out.CompareMask = In.CompareMask;
		Out.WriteMask   = In.WriteMask;
		Out.Reference   = In.Reference;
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
		Out.Reference   = Reference;
		return Out;
	}

	[[nodiscard]] constexpr bool operator==(const FMaterialPsoStencilDesc&) const noexcept = default;
};

/// @brief Reflect/Archive-friendly serializable render-target and fixed-function descriptor
///        (lossless round-trip with `FMaterialPipelineTargetDesc`).
struct FMaterialPsoTargetDesc
{
	std::uint32_t              ColorFormat            = static_cast<std::uint32_t>(ERHIFormat::R8G8B8A8_UNorm);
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

	std::uint32_t              PushConstantBytes          = 0;
	std::uint32_t              UniformBindingCount        = 0;
	std::uint32_t              SampledTextureBindingCount = 0;
	std::uint32_t              StorageBufferBindingCount  = 0;
	std::uint32_t              StorageImageBindingCount   = 0;

	[[nodiscard]] static FMaterialPsoTargetDesc FromTargetDesc(const FMaterialPipelineTargetDesc& In)
	{
		FMaterialPsoTargetDesc Out{};
		Out.ColorFormat = static_cast<std::uint32_t>(In.ColorFormat);
		const std::uint32_t Count = (In.ColorAttachmentCount <= KMaxRHIColorAttachments)
			? In.ColorAttachmentCount
			: KMaxRHIColorAttachments;
		Out.ColorFormats.reserve(Count);
		Out.ColorBlendModes.reserve(Count);
		for (std::uint32_t I = 0; I < Count; ++I)
		{
			Out.ColorFormats.push_back(static_cast<std::uint32_t>(In.ColorFormats[I]));
			Out.ColorBlendModes.push_back(static_cast<std::uint32_t>(In.ColorBlendModes[I]));
		}
		Out.bUsePerAttachmentBlend     = In.bUsePerAttachmentBlend;
		Out.DepthFormat                = static_cast<std::uint32_t>(In.DepthFormat);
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
		Out.SampleCount                = static_cast<std::uint32_t>(In.SampleCount);
		Out.PushConstantBytes          = In.PushConstantBytes;
		Out.UniformBindingCount        = In.UniformBindingCount;
		Out.SampledTextureBindingCount = In.SampledTextureBindingCount;
		Out.StorageBufferBindingCount  = In.StorageBufferBindingCount;
		Out.StorageImageBindingCount   = In.StorageImageBindingCount;
		return Out;
	}

	[[nodiscard]] FMaterialPipelineTargetDesc ToTargetDesc() const noexcept
	{
		FMaterialPipelineTargetDesc Out{};
		Out.ColorFormat = static_cast<ERHIFormat>(ColorFormat);
		const std::uint32_t Count = (ColorFormats.size() <= KMaxRHIColorAttachments)
			? static_cast<std::uint32_t>(ColorFormats.size())
			: KMaxRHIColorAttachments;
		Out.ColorAttachmentCount = Count;
		for (std::uint32_t I = 0; I < Count; ++I)
		{
			Out.ColorFormats[I] = static_cast<ERHIFormat>(ColorFormats[I]);
			Out.ColorBlendModes[I] = (I < ColorBlendModes.size())
				? static_cast<ERHIBlendModeType>(ColorBlendModes[I])
				: ERHIBlendModeType::Opaque;
		}
		Out.bUsePerAttachmentBlend     = bUsePerAttachmentBlend;
		Out.DepthFormat                = static_cast<ERHIFormat>(DepthFormat);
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
		Out.SampleCount                = static_cast<ERHISampleCount>(SampleCount);
		Out.PushConstantBytes          = PushConstantBytes;
		Out.UniformBindingCount        = UniformBindingCount;
		Out.SampledTextureBindingCount = SampledTextureBindingCount;
		Out.StorageBufferBindingCount  = StorageBufferBindingCount;
		Out.StorageImageBindingCount   = StorageImageBindingCount;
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
		H.AppendText("MahoMaterialPsoRecipeV1");
		H.AppendU64(MaterialGuid.High);
		H.AppendU64(MaterialGuid.Low);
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
			H.AppendU32(TargetDesc.ColorFormat);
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
					H.AppendU32(S.Reference);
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
			H.AppendU32(TargetDesc.PushConstantBytes);
			H.AppendU32(TargetDesc.UniformBindingCount);
			H.AppendU32(TargetDesc.SampledTextureBindingCount);
			H.AppendU32(TargetDesc.StorageBufferBindingCount);
			H.AppendU32(TargetDesc.StorageImageBindingCount);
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
