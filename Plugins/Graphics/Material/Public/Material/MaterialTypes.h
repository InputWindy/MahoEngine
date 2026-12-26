// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Core value types, handles, enums, packed texture references, diagnostics, and service
///        configuration for the pipeline-extensible Material mechanism layer.
#pragma once

#include <RHI/IRHI.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>

namespace Maho
{

// ── Version & ABI constants ─────────────────────────────────────────────────────────────────

inline constexpr std::uint32_t KMaterialAssetVersion         = 1u;
inline constexpr std::uint32_t KMaterialCompilerVersion      = 4u; ///< bumped on emitter/ABI change
inline constexpr std::uint32_t KMaterialCoordinateConvention = 1u; ///< RH, +Y up, -Z forward, Reverse-Z, col-major
inline constexpr std::uint32_t KMaterialLayoutMagic          = 0x4D415448u; ///< "MATH"
inline constexpr std::uint32_t KMaterialInvalidSlot          = 0xFFFFFFFFu;
inline constexpr std::uint32_t KMaterialMaxBoolParams        = 32u;
inline constexpr std::uint32_t KMaterialMaxInstanceDepth     = 8u;
inline constexpr std::uint32_t KMaterialCustomDataVec4Count  = 4u;

/// @brief Reserved `#line` step between sandboxed author code blocks (each block gets up to 8000 lines).
inline constexpr std::uint32_t KMaterialCodeBlockLineStride  = 10000u;
inline constexpr std::uint32_t KMaterialMaxBlockLines        = 8000u;

// ── Stable 128-bit GUID (self-contained, Reflect-compatible `FieldGuid`) ────────────────────

struct FMaterialGuid
{
	std::uint64_t High = 0;
	std::uint64_t Low  = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return High != 0 || Low != 0; }
	[[nodiscard]] constexpr bool operator==(const FMaterialGuid&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FMaterialGuid&) const noexcept = default;
	[[nodiscard]] constexpr bool operator<(const FMaterialGuid& Rhs) const noexcept
	{
		return (High != Rhs.High) ? (High < Rhs.High) : (Low < Rhs.Low);
	}
};

static_assert(sizeof(FMaterialGuid) == 16 && std::is_trivially_copyable_v<FMaterialGuid>,
	"FMaterialGuid must be a 16-byte POD compatible with Reflect FieldGuid");

// ── Generation-checked POD handles ──────────────────────────────────────────────────────────

struct FMaterialHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0; ///< 0 == invalid

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FMaterialHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FMaterialHandle&) const noexcept = default;
};

struct FMaterialInstanceHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0; ///< 0 == invalid

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FMaterialInstanceHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FMaterialInstanceHandle&) const noexcept = default;
};

static_assert(sizeof(FMaterialHandle) == 8 && std::is_trivially_copyable_v<FMaterialHandle>,
	"FMaterialHandle must stay an 8-byte POD value");
static_assert(sizeof(FMaterialInstanceHandle) == 8 && std::is_trivially_copyable_v<FMaterialInstanceHandle>,
	"FMaterialInstanceHandle must stay an 8-byte POD value");

// ── Generic material enums (pipeline-agnostic) ──────────────────────────────────────────────

enum class EMaterialBlendModeType : std::uint8_t
{
	Opaque             = 0,
	Masked             = 1, ///< Alpha clip via `AlphaClipValue`
	Translucent        = 2, ///< Straight alpha blend
	Additive           = 3,
	PremultipliedAlpha = 4,
};

[[nodiscard]] constexpr const char* ToString(EMaterialBlendModeType Value) noexcept
{
	switch (Value)
	{
	case EMaterialBlendModeType::Opaque:             return "Opaque";
	case EMaterialBlendModeType::Masked:             return "Masked";
	case EMaterialBlendModeType::Translucent:        return "Translucent";
	case EMaterialBlendModeType::Additive:           return "Additive";
	case EMaterialBlendModeType::PremultipliedAlpha: return "PremultipliedAlpha";
	}
	return "Opaque";
}

[[nodiscard]] constexpr ERHIBlendModeType ToRHIBlendMode(EMaterialBlendModeType Value) noexcept
{
	switch (Value)
	{
	case EMaterialBlendModeType::Opaque:
	case EMaterialBlendModeType::Masked:             return ERHIBlendModeType::Opaque;
	case EMaterialBlendModeType::Translucent:        return ERHIBlendModeType::AlphaBlend;
	case EMaterialBlendModeType::Additive:           return ERHIBlendModeType::Additive;
	case EMaterialBlendModeType::PremultipliedAlpha: return ERHIBlendModeType::PremultipliedAlpha;
	}
	return ERHIBlendModeType::Opaque;
}

enum class EMaterialParamType : std::uint8_t
{
	Float          = 0,
	Float2         = 1,
	Float3         = 2,
	Float4         = 3,
	Int            = 4,
	Bool           = 5,
	Mat4           = 6,
	Texture2D      = 7,
	TextureCube    = 8,
	Texture2DArray = 9,
	VirtualTexture = 10,
};

[[nodiscard]] constexpr const char* ToString(EMaterialParamType Value) noexcept
{
	switch (Value)
	{
	case EMaterialParamType::Float:          return "Float";
	case EMaterialParamType::Float2:         return "Float2";
	case EMaterialParamType::Float3:         return "Float3";
	case EMaterialParamType::Float4:         return "Float4";
	case EMaterialParamType::Int:            return "Int";
	case EMaterialParamType::Bool:           return "Bool";
	case EMaterialParamType::Mat4:           return "Mat4";
	case EMaterialParamType::Texture2D:      return "Texture2D";
	case EMaterialParamType::TextureCube:    return "TextureCube";
	case EMaterialParamType::Texture2DArray: return "Texture2DArray";
	case EMaterialParamType::VirtualTexture: return "VirtualTexture";
	}
	return "Float";
}

enum class EMaterialParamSpaceType : std::uint8_t
{
	Uniform      = 0, ///< Packed into unified `MaterialParamSSBO`: editing NEVER recompiles
	StaticSwitch = 1, ///< Compile-time macro/flag: part of shader key, editing triggers recompile
	CustomData   = 2, ///< L3 per-render-instance `vec4[0..3]`
};

[[nodiscard]] constexpr const char* ToString(EMaterialParamSpaceType Value) noexcept
{
	switch (Value)
	{
	case EMaterialParamSpaceType::Uniform:      return "Uniform";
	case EMaterialParamSpaceType::StaticSwitch: return "StaticSwitch";
	case EMaterialParamSpaceType::CustomData:   return "CustomData";
	}
	return "Uniform";
}

enum class EMaterialTextureSourceType : std::uint8_t
{
	Bindless2D = 0, ///< Bindless table index or logical sampled texture slot
	VirtualSVT = 1,
	VirtualRVT = 2,
	Cube       = 3,
	Array2D    = 4,
};

/// @brief Packed 32-bit GPU texture reference:
///        bits [0..19] slot index, [20..23] source type, [24..27] sampler id, [28] sRGB flag.
struct FMaterialTextureRef
{
	std::uint32_t Packed = 0;

	static constexpr std::uint32_t KDefaultWhiteSlot  = 0u;
	static constexpr std::uint32_t KDefaultBlackSlot  = 1u;
	static constexpr std::uint32_t KDefaultNormalSlot = 2u;
	static constexpr std::uint32_t KDefaultOrmSlot    = 3u;

	static constexpr std::uint32_t KSlotMask     = 0x000FFFFFu;
	static constexpr std::uint32_t KSourceShift  = 20u;
	static constexpr std::uint32_t KSamplerShift = 24u;
	static constexpr std::uint32_t KSrgbBit      = 1u << 28u;

	[[nodiscard]] static constexpr FMaterialTextureRef Make(std::uint32_t Slot,
		EMaterialTextureSourceType Source = EMaterialTextureSourceType::Bindless2D,
		std::uint32_t SamplerIndex = 0u, bool bSrgb = false) noexcept
	{
		FMaterialTextureRef Ref{};
		Ref.Packed = (Slot & KSlotMask)
			| ((static_cast<std::uint32_t>(Source) & 0xFu) << KSourceShift)
			| ((SamplerIndex & 0xFu) << KSamplerShift)
			| (bSrgb ? KSrgbBit : 0u);
		return Ref;
	}

	[[nodiscard]] constexpr std::uint32_t GetSlot() const noexcept { return Packed & KSlotMask; }
	[[nodiscard]] constexpr EMaterialTextureSourceType GetSourceType() const noexcept
	{
		return static_cast<EMaterialTextureSourceType>((Packed >> KSourceShift) & 0xFu);
	}
	[[nodiscard]] constexpr std::uint32_t GetSamplerIndex() const noexcept { return (Packed >> KSamplerShift) & 0xFu; }
	[[nodiscard]] constexpr bool          IsSrgb() const noexcept { return (Packed & KSrgbBit) != 0u; }

	[[nodiscard]] constexpr bool operator==(const FMaterialTextureRef&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FMaterialTextureRef&) const noexcept = default;
};

static_assert(sizeof(FMaterialTextureRef) == 4 && std::is_trivially_copyable_v<FMaterialTextureRef>,
	"FMaterialTextureRef must be a 4-byte GPU-packed value");

// ── Static analysis & compilation diagnostics ───────────────────────────────────────────────

struct FMaterialStaticAnalysisResult
{
	bool bIsMasked             = false;
	bool bIsTranslucent        = false;
	bool bUsesVertexOffset     = false; ///< non-empty `"VertexOffset"` code block (WPO)
	bool bUsesCustomLighting   = false; ///< non-empty `"CustomLighting"` code block
	bool bUsesPixelDepthOffset = false;
	bool bReadsSceneColor      = false;
	bool bReadsSceneDepth      = false;
	bool bUsesCustomData       = false;
	bool bNeedsDerivatives     = false; ///< explicit `dFdx` / `dFdy`
	bool bUsesTextures         = false;
	bool bUsesVirtualTexture   = false;
	std::uint32_t StaticSwitchCount = 0;
	std::uint32_t MaxTexCoordUsed   = 0;
};

struct FMaterialCompileDiagnostic
{
	bool          bSuccess = false;
	std::string   Section;        ///< Author code block name (e.g. "Surface") or "Template"
	std::uint32_t Line     = 0;   ///< 1-based line inside that author block (`0` if unattributable)
	std::uint32_t Column   = 0;
	std::string   Message;        ///< First normalized diagnostic message
	std::string   RawCompilerLog; ///< Untouched full compiler log
};

/// @brief Read-only diagnostic summary of one shader permutation job inside `IMaterialService`.
struct FMaterialShaderJobInspectInfo
{
	std::string                DebugName;
	std::string                VertexFactoryName;
	std::string                PassName;
	std::uint8_t               StateCode = 0; ///< 0=Pending, 1=Compiling, 2=Ready, 3=Failed
	FMaterialCompileDiagnostic Diagnostic{};
};

/// @brief Read-only diagnostic summary of the entire Material service state.
struct FMaterialServiceInspectSnapshot
{
	std::size_t                                LiveMasterCount        = 0;
	std::size_t                                LiveInstanceCount      = 0;
	std::size_t                                VertexFactoryCount     = 0;
	std::size_t                                ShadingModelCount      = 0;
	std::size_t                                PassTemplateCount      = 0;
	std::size_t                                GraphicsPsoCount       = 0;
	std::size_t                                ComputePsoCount        = 0;
	std::uint32_t                              ReadyJobCount          = 0;
	std::uint32_t                              PendingJobCount        = 0;
	std::uint32_t                              FailedJobCount         = 0;
	std::uint64_t                              DdcHitCount            = 0;
	std::uint64_t                              DdcMissCount           = 0;
	std::vector<FMaterialShaderJobInspectInfo> Jobs;
};

// ── Serialization, target & service configuration ───────────────────────────────────────────

enum class EMaterialCodecFormat : std::uint8_t
{
	Json   = 0, ///< UTF-8 JSON (human / AI Agent readable)
	Binary = 1, ///< Compact self-describing MARC binary
};

/// @brief Render-target and fixed-function overrides supplied by a pass when requesting a graphics PSO.
///        Supports single-RT, MRT (up to 8 color attachments + independent blend), depth, stencil, MSAA,
///        topology, wireframe, and depth clamp.
struct FMaterialPipelineTargetDesc
{
	/// @brief Legacy single-target color format. Ignored when `ColorAttachmentCount > 0`.
	ERHIFormat                                             ColorFormat            = ERHIFormat::R8G8B8A8_UNorm;
	std::array<ERHIFormat, KMaxRHIColorAttachments>        ColorFormats{};
	std::uint32_t                                          ColorAttachmentCount   = 0;
	std::array<ERHIBlendModeType, KMaxRHIColorAttachments> ColorBlendModes{};
	bool                                                   bUsePerAttachmentBlend = false;

	[[nodiscard]] constexpr std::uint32_t EffectiveColorCount() const noexcept
	{
		return ColorAttachmentCount == 0 && ColorFormat != ERHIFormat::Unknown ? 1u : ColorAttachmentCount;
	}

	[[nodiscard]] constexpr ERHIFormat EffectiveColorFormat(std::uint32_t Index) const noexcept
	{
		return ColorAttachmentCount == 0 && Index == 0 ? ColorFormat : ColorFormats[Index];
	}

	ERHIFormat            DepthFormat       = ERHIFormat::Unknown;
	bool                  bOverrideDepth    = false;
	bool                  bDepthTest        = false;
	bool                  bDepthWrite       = false;
	ERHICompareOp         DepthCompareOp    = ERHICompareOp::Greater;

	bool                  bStencilTest      = false;
	FRHIStencilFaceState  StencilFront{};
	FRHIStencilFaceState  StencilBack{};

	bool                  bOverrideCull     = false;
	ERHICullMode          CullMode          = ERHICullMode::Back;
	ERHIFrontFace         FrontFace         = ERHIFrontFace::CounterClockwise;
	bool                  bOverrideBlend    = false;
	ERHIBlendModeType     BlendMode         = ERHIBlendModeType::Opaque;

	ERHIPrimitiveTopology Topology          = ERHIPrimitiveTopology::TriangleList;
	ERHIPolygonMode       PolygonMode       = ERHIPolygonMode::Fill;
	bool                  bDepthClamp       = false;
	bool                  bDepthBias        = false;
	float                 DepthBiasConstant = 0.0f;
	float                 DepthBiasSlope    = 0.0f;
	ERHISampleCount       SampleCount       = ERHISampleCount::Count1;

	/// @brief Push-constant bytes for this pass (`0` = use template default).
	std::uint32_t         PushConstantBytes          = 0;
	/// @brief Extra resource bindings beyond what the pass template declares (`0` = template default).
	std::uint32_t         UniformBindingCount        = 0;
	std::uint32_t         SampledTextureBindingCount = 0;
	std::uint32_t         StorageBufferBindingCount  = 0;
	std::uint32_t         StorageImageBindingCount   = 0;
};

struct FMaterialServiceConfig
{
	/// @brief Initial instance capacity of the unified `MaterialParamSSBO` (grows dynamically if needed).
	std::uint32_t InitialMaxInstances   = 128u;
	/// @brief Initial `vec4` parameter pool capacity in the SSBO (grows dynamically if needed).
	std::uint32_t InitialMaxParamVec4   = 1024u;
	/// @brief Initial texture-reference pool capacity in the SSBO (grows dynamically if needed).
	std::uint32_t InitialMaxTextureRefs = 512u;
	/// @brief Virtual directory for disk SPIR-V DDC (degrades to memory-only if VFS has no writable mount).
	std::string   DdcVirtualDirectory   = "/Saved/MaterialDDC";
	/// @brief Max SPIR-V compile jobs started/advanced per `PumpAsyncCompilations` call (`0` = unlimited).
	std::uint32_t MaxCompilesPerPump    = 8u;
	/// @brief Max PSO creation jobs dispatched per `PumpAsyncCompilations` call during prewarm/async PSO (`0` = unlimited).
	std::uint32_t MaxPsoCreatesPerPump  = 8u;
	/// @brief Requires a Runtime/Async server for SPIR-V jobs. Initialization fails if unavailable.
	bool          bEnableAsyncCompile   = true;
	/// @brief Requires a separate Runtime/Async server. Uncached graphics/compute PSOs requested at
	///        runtime are created asynchronously on worker threads while serving the fallback / previous PSO.
	///        Default `false` keeps immediate synchronous PSO creation for callers that expect a ready PSO
	///        immediately after `IsPermutationReady() == true`.
	bool          bEnableAsyncPsoCreate = false;
	/// @brief When true, every graphics/compute PSO requested through `GetOrFallback*Pipeline` is
	///        automatically recorded into the in-memory PSO recipe log for export (`ExportRecordedPsoCollection`).
	bool          bRecordPsoRecipes     = false;
	/// @brief Whether to register built-in minimal presets (`Unlit` shading model).
	bool          bRegisterDefaultPresets = true;
};

struct FMaterialServiceStats
{
	std::uint32_t MaterialCount           = 0;
	std::uint32_t InstanceCount           = 0;
	std::uint32_t InstanceCapacity        = 0;
	std::uint32_t ParamVec4Capacity       = 0;
	std::uint32_t TextureRefCapacity      = 0;
	std::uint32_t VertexFactoryCount      = 0;
	std::uint32_t ShadingModelCount       = 0;
	std::uint32_t PassTemplateCount       = 0;
	std::uint32_t ShaderCompileCount      = 0; ///< Total SPIR-V compilation attempts (value edits NEVER bump this)
	std::uint32_t ShaderCacheHits         = 0;
	std::uint32_t DdcHits                 = 0;
	std::uint32_t DdcMisses               = 0;
	std::uint32_t DdcDiskWrites           = 0;
	std::uint32_t GraphicsPipelineCount   = 0;
	std::uint32_t ComputePipelineCount    = 0;
	std::uint32_t PendingCompiles         = 0;
	std::uint32_t PendingPsoCreates       = 0; ///< In-flight async pipeline creations
	std::uint32_t AsyncPsoBuilds          = 0; ///< Completed async pipeline creations
	std::uint32_t RecordedPsoRecipeCount  = 0; ///< Unique deduplicated PSO recipes recorded so far
	std::uint32_t SsboResizeCount         = 0;
};

} // namespace Maho
