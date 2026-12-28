// Adapted from Maho2 RHI (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Backend-agnostic GPU abstraction (`IRHI`): value-semantic resource handles, formats, usage
///        bitmasks, dynamic-rendering attachment descriptions, per-pass parallel command recording,
///        explicit frame epochs, persistent pipeline cache, async compute, and `HAL::FWindowSurface`
///        presentation lifecycle integration.
/// @note SDK and native device handles stay private to the backend. Public resources use
///       eight-byte index + generation handles.
#pragma once

#include <RHI/ShaderLayout.h>
#include <Core/HAL/Window.h>
#include <Core/Module/ServiceRegistry.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

// ── Value-semantic GPU handles ───────────────────────────────────────────────────────────────

/// @brief Strongly typed `{Index, Generation}` GPU handle (`Generation == 0` means invalid).
template <typename TTag>
struct TRHIHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0; // 0 == invalid

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return Generation != 0;
	}

	[[nodiscard]] constexpr bool operator==(const TRHIHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const TRHIHandle&) const noexcept = default;
};

struct FRHIBufferTag {};
struct FRHITextureTag {};
struct FRHIPipelineTag {};
struct FRHIComputePipelineTag {};
struct FRHICommandListTag {};

using FRHIBufferHandle          = TRHIHandle<FRHIBufferTag>;
using FRHITextureHandle         = TRHIHandle<FRHITextureTag>;
using FRHIPipelineHandle        = TRHIHandle<FRHIPipelineTag>;
using FRHIComputePipelineHandle = TRHIHandle<FRHIComputePipelineTag>;
using FRHICommandListHandle     = TRHIHandle<FRHICommandListTag>;

static_assert(sizeof(FRHIBufferHandle) == 8 && sizeof(FRHITextureHandle) == 8
		&& sizeof(FRHIPipelineHandle) == 8 && sizeof(FRHIComputePipelineHandle) == 8
		&& sizeof(FRHICommandListHandle) == 8,
	"RHI handles must stay 8-byte POD values (no cross-module owning pointers)");
static_assert(std::is_trivially_copyable_v<FRHIBufferHandle> && std::is_trivially_copyable_v<FRHITextureHandle>
	&& std::is_trivially_copyable_v<FRHIComputePipelineHandle>);

// ── Effective device capabilities ────────────────────────────────────────────────

/// @brief Swapchain presentation pre-transform hint (relevant on mobile portrait/landscape rotation).
enum class ERHISurfaceTransform : std::uint8_t
{
	Identity  = 0,
	Rotate90  = 1,
	Rotate180 = 2,
	Rotate270 = 3,
};

/// @brief Binary shader language, independent of the compiler used to produce it.
/// The backend reports its accepted format. A named format alone does not imply device support.
enum class ERHIShaderFormat : std::uint8_t
{
	Unknown,
	SpirV,
	Dxil,
	MetalLibrary,
};

/// @brief Non-owning binary view. Keep the backing storage live and immutable until
/// Create*Pipeline returns. Pipelines use the entry point "main" for each supplied stage.
/// Omit an optional stage with {}. Present stages require nonempty backend-compatible code.
/// SpirV uses aligned 32-bit words. The caller owns validation of the executable shader program.
struct FRHIShaderBytecode
{
	ERHIShaderFormat           Format = ERHIShaderFormat::Unknown;
	std::span<const std::byte> Bytes{};

	[[nodiscard]] static FRHIShaderBytecode FromSpirV(std::span<const std::uint32_t> Words) noexcept
	{
		return { ERHIShaderFormat::SpirV, std::as_bytes(Words) };
	}

	[[nodiscard]] bool HasValidStorage() const noexcept
	{
		if (Bytes.empty()) return false;
		switch (Format)
		{
		case ERHIShaderFormat::SpirV:
			return Bytes.size() % sizeof(std::uint32_t) == 0
				&& reinterpret_cast<std::uintptr_t>(Bytes.data()) % alignof(std::uint32_t) == 0;
		case ERHIShaderFormat::Dxil:
		case ERHIShaderFormat::MetalLibrary:
			return true;
		default:
			return false;
		}
	}

	[[nodiscard]] constexpr bool IsOmitted() const noexcept
	{
		return Format == ERHIShaderFormat::Unknown && Bytes.empty();
	}
};

/// @brief Effective capabilities after initialization. Only features usable by the application
/// are reported. Backend revision and execution paths are diagnostic, not feature-level gates.
struct FRHICapabilities
{
	ERHIShaderFormat ShaderFormat                  = ERHIShaderFormat::Unknown;
	std::uint32_t    ApiVersion                    = 0;     ///< Opaque backend revision for diagnostics only.
	bool             bReadOnlyDepthAttachment     = false; ///< Load/preserve depth with writes forbidden.
	bool             bNativeRenderingScopes        = false; ///< Attachment lists executed without a cached render pass.
	bool             bFineGrainedBarriers          = false; ///< Per-barrier source/destination stages.
	bool             bSamplerAnisotropy            = false; ///< Required by both Aniso samplers.
	std::uint32_t    MaxIndirectDrawCount          = 1; ///< Per call, including counts produced on the GPU.
	/// Byte limits for one binding, independent of total buffer size. Offsets
	/// are multiples of the matching alignment. Range = 0 binds the remainder.
	std::uint64_t    MaxUniformBufferRange         = 0;
	std::uint64_t    MinUniformBufferOffsetAlignment = 1;
	std::uint64_t    MaxStorageBufferRange         = 0;
	std::uint64_t    MinStorageBufferOffsetAlignment = 1;
	/// XYZ group counts for direct/indirect dispatch. The shader's local size
	/// must also fit each workgroup axis and the product limit per group.
	std::array<std::uint32_t, 3> MaxComputeWorkGroupCount{};
	std::array<std::uint32_t, 3> MaxComputeWorkGroupSize{};
	std::uint32_t    MaxComputeWorkGroupInvocations = 0;
	bool             bBindless                     = false;
	bool             bBufferDeviceAddress          = false;
	bool             bRayTracing                   = false;
	bool             bMeshShaders                  = false;
	bool             bExtendedStorageImageFormats  = false;
	bool             bDrawIndirectFirstInstance   = false; ///< Otherwise GPU indirect arguments require FirstInstance = 0.
	bool             bMultiDrawIndirect            = false; ///< Required for indirect batches with more than one draw.
	bool             bDrawIndirectCount            = false; ///< Draw count may come from a GPU buffer.
	std::uint32_t    MaxBindlessTextures           = 0;
	std::uint32_t    MaxPushConstantBytes          = 128;
	std::uint32_t    MaxTextureDimension2D         = 4096;
	bool             bShaderBufferInt64Atomics     = false;
	bool             bShaderImageInt64Atomics      = false;
	bool             bTextureCompressionBC         = false;
	bool             bTextureCompressionETC2       = false;
	bool             bTextureCompressionASTC       = false;
	bool             bDepthClamp                   = false;
	bool             bFillModeNonSolid             = false;
	bool             bIndependentBlend             = false; ///< Required when MRT attachments use different blend modes.
	std::uint32_t    MaxColorAttachments           = 4;
	std::uint32_t    SupportedSampleCountsMask     = 1u; ///< Bitmask of supported sample counts (1, 2, 4, 8)
	/// Independent frame compute queue with ordered cross-queue batch waits. Standalone
	/// compute submissions do not require this capability.
	bool             bSupportsAsyncComputeBatches = false;
	bool             bSupportsLazilyAllocatedMemory = false; ///< True when LAZILY_ALLOCATED memory exists (mobile TBDR on-chip transient)
	bool             bSupportsDirectSwapchainRender = false; ///< Device path enabled. Actual acquisition can still fail.
	std::uint32_t    MaxVertexClipDistances        = 0; ///< Enabled user clip planes per vertex. Zero means unavailable.
};

/// @brief Sentinel returned by `IRHI::RegisterBindlessTexture` when registration fails or Bindless is off.
inline constexpr std::uint32_t KInvalidBindlessIndex = 0xFFFFFFFFu;

/// @brief Device initialization parameters passed to `IRHI::Initialize`.
struct FRHIInitDesc
{
	/// @brief Frame ring depth `K` (`1 .. 16`).
	std::size_t        FramesInFlight      = 2;
	/// @brief Per-worker parallel command recording width (`FWorkerPool::GetParallelSlotCount()`).
	std::size_t        ParallelWorkerSlots = 1;
	/// @brief Optional window presentation surface lease acquired from `IWindow::AcquireSurface`.
	///        Leave empty for pure headless / off-screen device initialization (no Window plugin required).
	///        On success, the RHI takes ownership of the lease and monitors revocation / loss / resize.
	///        On failure, the lease is NOT retained (or is reset cleanly).
	HAL::FWindowSurface Surface{};
	/// Finite image acquisition budget in milliseconds. Set to zero to poll.
	std::uint32_t AcquireTimeoutMs = 16;
	/// Requested by the host. Subsequent changes take effect on the next presentation.
	bool bVSync = true;
};

// ── Formats, usage bitmasks and render states ───────────────────────────────────────────────

enum class ERHIFormat : std::uint8_t
{
	Unknown = 0,
	R8G8B8A8_UNorm,
	R8G8B8A8_SRGB,
	B8G8R8A8_UNorm,
	B8G8R8A8_SRGB,
	R16G16B16A16_SFloat,
	D32_SFloat,
	D24_UNorm_S8_UInt,
	R8_UNorm,
	R16_SFloat,
	R32_SFloat,
	R16G16_SFloat,
	R32_UInt,
	R32G32_UInt,
	BC1_UNorm,
	BC1_SRGB,
	BC5_UNorm,
	BC7_UNorm,
	ETC2_R8G8B8A8_UNorm,
	ETC2_R8G8B8A8_SRGB,
	ASTC_4x4_UNorm,
	ASTC_4x4_SRGB,
	ASTC_6x6_UNorm,
	ASTC_6x6_SRGB,
};

/// @brief Maximum color attachments in a single rendering scope (MRT).
inline constexpr std::uint32_t KMaxRHIColorAttachments = 8;
/// Upper bound on the binding index range [0, count). Devices may support fewer.
inline constexpr std::uint32_t KMaxVertexBindings = 64;

/// @brief MSAA sample count for textures and graphics pipelines.
enum class ERHISampleCount : std::uint8_t
{
	Count1 = 1,
	Count2 = 2,
	Count4 = 4,
	Count8 = 8,
};

/// @brief Input-assembly primitive topology.
enum class ERHIPrimitiveTopology : std::uint8_t
{
	TriangleList  = 0,
	TriangleStrip = 1,
	LineList      = 2,
	LineStrip     = 3,
	PointList     = 4,
};

/// @brief Rasterizer polygon fill mode.
enum class ERHIPolygonMode : std::uint8_t
{
	Fill      = 0,
	Wireframe = 1,
};

/// @brief Stencil buffer operation.
enum class ERHIStencilOp : std::uint8_t
{
	Keep              = 0,
	Zero              = 1,
	Replace           = 2,
	IncrementAndClamp = 3,
	DecrementAndClamp = 4,
	Invert            = 5,
	IncrementAndWrap  = 6,
	DecrementAndWrap  = 7,
};

/// The first execution failure is sticky until ShutdownDevice and a successful Initialize.
enum class ERHIDeviceFault : std::uint8_t
{
	None,
	ExecutionFailed,
	DeviceLost,
};

/// This submission's presentation outcome, independently from GPU submission success.
enum class ERHIPresentationResult : std::uint8_t
{
	NotRequested,
	Presented,
	Suspended,
	SurfaceLost,
	ResizeNeeded,
	TimedOut,
	Failed,
};

/// Logical queue selector for command recording and submission.
enum class ERHIQueueType : std::uint8_t
{
	Graphics     = 0,
	AsyncCompute = 1,
};

enum class ERHITextureUsage : std::uint32_t
{
	None                   = 0,
	ColorAttachment        = 1u << 0,
	DepthStencilAttachment = 1u << 1,
	Sampled                = 1u << 2,
	TransferSrc            = 1u << 3,
	TransferDst            = 1u << 4,
	Storage                = 1u << 5,
	/// @brief Attachment with no contents retained outside rendering. On-chip placement is a hint.
	///        Valid only when paired with `ColorAttachment` or `DepthStencilAttachment` and no other
	///        non-attachment usage (`Sampled`/`Storage`/`Transfer*`).
	Transient              = 1u << 6,
};

[[nodiscard]] constexpr ERHITextureUsage operator|(ERHITextureUsage Lhs, ERHITextureUsage Rhs) noexcept
{
	return static_cast<ERHITextureUsage>(static_cast<std::uint32_t>(Lhs) | static_cast<std::uint32_t>(Rhs));
}

[[nodiscard]] constexpr bool HasFlag(ERHITextureUsage Value, ERHITextureUsage Flag) noexcept
{
	const std::uint32_t Bits = static_cast<std::uint32_t>(Flag);
	return Bits != 0 && (static_cast<std::uint32_t>(Value) & Bits) == Bits;
}

enum class ERHIBufferUsage : std::uint32_t
{
	None        = 0,
	Vertex      = 1u << 0,
	Index       = 1u << 1,
	Uniform     = 1u << 2,
	Storage     = 1u << 3,
	TransferSrc = 1u << 4,
	TransferDst = 1u << 5,
	Indirect    = 1u << 6,
	/// Request a shader-visible address. Creation fails when the device lacks support.
	DeviceAddress = 1u << 7,
};

[[nodiscard]] constexpr ERHIBufferUsage operator|(ERHIBufferUsage Lhs, ERHIBufferUsage Rhs) noexcept
{
	return static_cast<ERHIBufferUsage>(static_cast<std::uint32_t>(Lhs) | static_cast<std::uint32_t>(Rhs));
}

[[nodiscard]] constexpr bool HasFlag(ERHIBufferUsage Value, ERHIBufferUsage Flag) noexcept
{
	const std::uint32_t Bits = static_cast<std::uint32_t>(Flag);
	return Bits != 0 && (static_cast<std::uint32_t>(Value) & Bits) == Bits;
}

enum class ERHIMemoryUsage : std::uint8_t
{
	GpuOnly = 0,
	CpuToGpu,
	GpuToCpu,
};

enum class ERHISamplerType : std::uint8_t
{
	LinearRepeat      = 0,
	LinearClamp       = 1,
	NearestRepeat     = 2,
	NearestClamp      = 3,
	LinearRepeatAniso = 4,
	LinearClampAniso  = 5,
};

enum class ERHITextureState : std::uint8_t
{
	Undefined = 0,
	ColorAttachment,
	DepthStencilAttachment,
	DepthReadOnly, ///< Read-only depth/stencil attachment, optionally sampled at the same time.
	ShaderRead,    ///< Sampled by shaders without depth/stencil attachment access.
	TransferSrc,
	TransferDst,
	Present,
	StorageWrite,
};

enum class ERHIBufferState : std::uint8_t
{
	Undefined        = 0,
	TransferDst      = 1,
	TransferSrc      = 2,
	ShaderRead       = 3,
	StorageReadWrite = 4,
	VertexInput      = 5,
	IndexInput       = 6,
	UniformRead      = 7,
	IndirectRead     = 8,
};

enum class ERHILoadOp : std::uint8_t
{
	Load = 0,
	Clear,
	DontCare,
};

enum class ERHIStoreOp : std::uint8_t
{
	Store = 0,
	DontCare,
};

enum class ERHICullMode : std::uint8_t
{
	None = 0,
	Back,
	Front,
};

enum class ERHIFrontFace : std::uint8_t
{
	CounterClockwise = 0,
	Clockwise,
};

enum class ERHICompareOp : std::uint8_t
{
	Always = 0,
	Less,
	LessOrEqual,
	Greater,
	GreaterOrEqual,
	Equal,
	NotEqual,
	Never,
};

/// @brief Per-face stencil operation & comparison state.
struct FRHIStencilFaceState
{
	ERHIStencilOp FailOp      = ERHIStencilOp::Keep;
	ERHIStencilOp PassOp      = ERHIStencilOp::Keep;
	ERHIStencilOp DepthFailOp = ERHIStencilOp::Keep;
	ERHICompareOp CompareOp   = ERHICompareOp::Always;
	std::uint32_t CompareMask = 0xFFu;
	std::uint32_t WriteMask   = 0xFFu;

	[[nodiscard]] constexpr bool operator==(const FRHIStencilFaceState&) const noexcept = default;
};

enum class ERHIVertexFormat : std::uint8_t
{
	Float2 = 0,
	Float3,
	Float4,
	UInt32,
	UNorm16x4,
	SNorm16x2,
	UNorm16x2,
	Half2,
};

enum class ERHIBlendModeType : std::uint8_t
{
	Opaque             = 0,
	AlphaBlend         = 1,
	Additive           = 2,
	PremultipliedAlpha = 3,
};

// ── Sizes / copy regions ────────────────────────────────────────────────────────────────────

struct FRHIExtent2D
{
	std::uint32_t Width  = 0;
	std::uint32_t Height = 0;

	[[nodiscard]] constexpr bool operator==(const FRHIExtent2D&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FRHIExtent2D&) const noexcept = default;
};

/// Attachment differs from visibility. An attached surface can have zero extent.
enum class ERHISurfaceStatus : std::uint8_t
{
	Unsupported, Detached, Attached, Detaching
};

/// One published swapchain configuration. The default describes no swapchain.
struct FRHISwapchainInfo
{
	FRHIExtent2D         Extent{};
	ERHIFormat           Format    = ERHIFormat::Unknown;
	ERHISurfaceTransform Transform = ERHISurfaceTransform::Identity;
	ERHISurfaceStatus    Surface = ERHISurfaceStatus::Unsupported;
};

struct FRHIExtent3D
{
	std::uint32_t Width  = 1;
	std::uint32_t Height = 1;
	std::uint32_t Depth  = 1;
};

struct FRHIOffset3D
{
	std::int32_t X = 0;
	std::int32_t Y = 0;
	std::int32_t Z = 0;
};

/// A tightly packed buffer range maps to this color texture region in either direction.
/// TextureOffset is in texels within the selected mip. Exactly {0,0,0} for Extent
/// selects the whole mip at zero offset. Otherwise all extents and LayerCount must
/// be positive. Compressed copies start on block boundaries and extend to a block
/// boundary or the edge of the mip. The buffer offset must align to a texel block.
struct FRHITextureCopyRegion
{
	std::uint32_t MipLevel       = 0;
	std::uint32_t BaseArrayLayer = 0;
	std::uint32_t LayerCount     = 1;
	FRHIOffset3D  TextureOffset{};
	FRHIExtent3D  Extent         = { 0, 0, 0 };
};

// ── Resource / pipeline descriptors ─────────────────────────────────────────────────────────

struct FRHIBufferDesc
{
	std::uint64_t    SizeBytes = 0;
	ERHIBufferUsage  Usage     = ERHIBufferUsage::None;
	ERHIMemoryUsage  Memory    = ERHIMemoryUsage::GpuOnly;
	std::string_view DebugName;
};

enum class ERHITextureDimension : std::uint8_t
{
	Texture2D      = 0,
	Texture3D      = 1,
	TextureCube    = 2,
	Texture2DArray = 3,
};

[[nodiscard]] constexpr bool IsDepthFormat(ERHIFormat Format) noexcept
{
	return Format == ERHIFormat::D32_SFloat || Format == ERHIFormat::D24_UNorm_S8_UInt;
}

struct FRHITextureDesc
{
	std::uint32_t        Width       = 1;
	std::uint32_t        Height      = 1;
	std::uint32_t        MipLevels   = 1;
	ERHIFormat           Format      = ERHIFormat::R8G8B8A8_UNorm;
	ERHITextureUsage     Usage       = ERHITextureUsage::ColorAttachment;
	std::string_view     DebugName;
	std::uint32_t        Depth       = 1;
	std::uint32_t        ArrayLayers = 1;
	ERHITextureDimension Dimension   = ERHITextureDimension::Texture2D;
	ERHISampleCount      SampleCount = ERHISampleCount::Count1;

	/// Device-independent usage rules. Device limits and format features are
	/// checked by the selected backend when the physical image is requested.
	[[nodiscard]] constexpr bool HasValidUsage() const noexcept
	{
		using U = ERHITextureUsage;
		constexpr auto Mask = static_cast<std::uint32_t>(U::ColorAttachment | U::DepthStencilAttachment
			| U::Sampled | U::TransferSrc | U::TransferDst | U::Storage | U::Transient);
		if (Usage == U::None || (static_cast<std::uint32_t>(Usage) & ~Mask)) return false;
		const bool bDepthFormat = IsDepthFormat(Format);
		if (HasFlag(Usage, U::Transient))
			return Usage == (U::Transient | (bDepthFormat ? U::DepthStencilAttachment : U::ColorAttachment));
		return bDepthFormat ? !HasFlag(Usage, U::ColorAttachment) && !HasFlag(Usage, U::Storage)
			: !HasFlag(Usage, U::DepthStencilAttachment);
	}
};

struct FRHIVertexAttribute
{
	std::uint32_t    Location = 0;
	std::uint32_t    Binding  = 0;
	ERHIVertexFormat Format   = ERHIVertexFormat::Float3;
	std::uint32_t    Offset   = 0;
};

struct FRHIVertexBinding
{
	std::uint32_t Binding      = 0;
	std::uint32_t Stride       = 0;
	bool          bPerInstance = false;
};

/// Attachment compatibility only. No handles, subresources, load/store or clear
/// values participate in the physical pipeline key. Inactive slots are ignored.
struct FRHIRenderTargetLayout
{
	std::uint32_t ColorAttachmentCount = 0;
	std::array<ERHIFormat, KMaxRHIColorAttachments> ColorFormats{};
	ERHIFormat DepthFormat = ERHIFormat::Unknown;
	ERHISampleCount SampleCount = ERHISampleCount::Count1;

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		using F = ERHIFormat;
		using S = ERHISampleCount;
		if (ColorAttachmentCount > KMaxRHIColorAttachments
			|| (!ColorAttachmentCount && DepthFormat == F::Unknown)
			|| (DepthFormat != F::Unknown && !IsDepthFormat(DepthFormat))
			|| (SampleCount != S::Count1 && SampleCount != S::Count2
				&& SampleCount != S::Count4 && SampleCount != S::Count8)) return false;
		for (std::uint32_t I = 0; I < ColorAttachmentCount; ++I)
		{
			const auto Format = ColorFormats[I];
			if (Format == F::Unknown || IsDepthFormat(Format) || Format >= F::BC1_UNorm) return false;
		}
		return true;
	}

	[[nodiscard]] constexpr bool operator==(const FRHIRenderTargetLayout& Other) const noexcept
	{
		if (ColorAttachmentCount != Other.ColorAttachmentCount || DepthFormat != Other.DepthFormat
			|| SampleCount != Other.SampleCount) return false;
		for (std::uint32_t I = 0; I < ColorAttachmentCount && I < KMaxRHIColorAttachments; ++I)
			if (ColorFormats[I] != Other.ColorFormats[I]) return false;
		return true;
	}
};

/// Reusable raster state. Render target formats and sample count are supplied by RDG.
struct FRHIGraphicsPipelineState
{
	std::span<const FRHIVertexBinding>   VertexBindings{};
	std::span<const FRHIVertexAttribute> VertexAttributes{};
	std::array<ERHIBlendModeType, KMaxRHIColorAttachments> ColorBlendModes{};
	/// With no depth format, depth test, write and bias are inactive. A stencil test
	/// requires a stencil-capable depth format. Disabled tests ignore their state.
	bool                                 bDepthTest                 = true;
	bool                                 bDepthWrite                = true;
	ERHICompareOp                        DepthCompareOp             = ERHICompareOp::Greater;
	bool                                 bStencilTest               = false;
	FRHIStencilFaceState                 StencilFront{};
	FRHIStencilFaceState                 StencilBack{};
	ERHIPrimitiveTopology                Topology                   = ERHIPrimitiveTopology::TriangleList;
	ERHIPolygonMode                      PolygonMode                = ERHIPolygonMode::Fill;
	ERHICullMode                         CullMode                   = ERHICullMode::Back;
	ERHIFrontFace                        FrontFace                  = ERHIFrontFace::CounterClockwise;
	bool                                 bDepthClamp                = false;
	bool                                 bDepthBias                 = false;
	float                                DepthBiasConstant          = 0.0f;
	float                                DepthBiasSlope             = 0.0f;
	std::string_view                     DebugName;

	[[nodiscard]] constexpr bool WritesDepthStencil() const noexcept
	{
		const auto Writes = [](const FRHIStencilFaceState& Face)
		{
			return Face.WriteMask && (Face.FailOp != ERHIStencilOp::Keep || Face.PassOp != ERHIStencilOp::Keep
				|| Face.DepthFailOp != ERHIStencilOp::Keep);
		};
		return bDepthWrite || (bStencilTest && (Writes(StencilFront) || Writes(StencilBack)));
	}
};

/// Complete backend request, also used for offline prewarming. A valid, explicit
/// target layout is required. Shader stages and vertex input are call-time views.
struct FRHIGraphicsPipelineDesc : FRHIGraphicsPipelineState
{
	FRHIShaderBytecode VertexShader{};
	FRHIShaderBytecode FragmentShader{};
	FShaderLayout Layout{};
	FRHIRenderTargetLayout Targets{};

	/// Canonical form for cache keys. Active state is unchanged. The layout
	/// itself must already be valid.
	constexpr void NormalizeInactiveState() noexcept
	{
		for (auto I = Targets.ColorAttachmentCount; I < KMaxRHIColorAttachments; ++I)
		{
			Targets.ColorFormats[I] = ERHIFormat::Unknown;
			ColorBlendModes[I] = ERHIBlendModeType::Opaque;
		}
		if (Targets.DepthFormat == ERHIFormat::Unknown)
		{
			bDepthTest = bDepthWrite = bDepthBias = false;
		}
		if (!bDepthTest && DepthCompareOp <= ERHICompareOp::Never)
		{
			DepthCompareOp = ERHICompareOp::Always;
		}
		if (!bDepthBias)
		{
			DepthBiasConstant = DepthBiasSlope = 0.0f;
		}
		if (!bStencilTest)
		{
			StencilFront = StencilBack = {};
		}
	}
};

struct FRHIComputePipelineDesc
{
	FRHIShaderBytecode             ComputeShader{};
	FShaderLayout                  Layout{};
	std::string_view               DebugName;
};

struct FRHIDrawIndexedIndirectCommand
{
	std::uint32_t IndexCount    = 0;
	std::uint32_t InstanceCount = 0;
	std::uint32_t FirstIndex    = 0;
	std::int32_t  VertexOffset  = 0;
	std::uint32_t FirstInstance = 0;
};

struct FRHIDispatchIndirectCommand
{
	std::uint32_t GroupCountX = 0;
	std::uint32_t GroupCountY = 0;
	std::uint32_t GroupCountZ = 0;
};

static_assert(sizeof(FRHIDrawIndexedIndirectCommand) == 20 && sizeof(FRHIDispatchIndirectCommand) == 12,
	"Indirect command structs must retain the documented packed layout");

// ── Dynamic rendering attachments ───────────────────────────────────────────────────────────

struct FRHIClearColor
{
	float R = 0.0f;
	float G = 0.0f;
	float B = 0.0f;
	float A = 1.0f;
};

/// Unsigned integer color attachments use integer clears and sample-zero resolves.
[[nodiscard]] constexpr bool IsIntegerColorFormat(ERHIFormat Format) noexcept
{
	return Format == ERHIFormat::R32_UInt || Format == ERHIFormat::R32G32_UInt;
}

/// Only Clear reads the value. All four integer components truncate toward zero.
[[nodiscard]] constexpr bool IsValidColorClear(ERHIFormat Format, const FRHIClearColor& Value) noexcept
{
	if (!IsIntegerColorFormat(Format)) return true;
	// UINT32_MAX rounds up to 2^32 in float. Use the exact, exclusive upper bound.
	const auto Fits = [](float V) { return V >= 0.0f && V < 4294967296.0f; };
	return Fits(Value.R) && Fits(Value.G) && Fits(Value.B) && Fits(Value.A);
}

struct FRHIRenderingColorAttachment
{
	FRHITextureHandle Texture;
	ERHILoadOp        LoadOp         = ERHILoadOp::Load;
	ERHIStoreOp       StoreOp        = ERHIStoreOp::Store;
	FRHIClearColor    ClearValue{};
	std::uint32_t     MipLevel       = 0;
	std::uint32_t     ArrayLayer     = 0;
	/// @brief Optional 1x resolve target for an MSAA `Texture` (leave invalid for non-MSAA).
	FRHITextureHandle ResolveTexture{};
	std::uint32_t     ResolveMipLevel   = 0;
	std::uint32_t     ResolveArrayLayer = 0;
};

struct FRHIRenderingDepthAttachment
{
	FRHITextureHandle Texture;
	ERHILoadOp        LoadOp         = ERHILoadOp::Load;
	ERHIStoreOp       StoreOp        = ERHIStoreOp::Store;
	float             ClearDepth     = 0.0f;
	ERHILoadOp        StencilLoadOp  = ERHILoadOp::DontCare;
	ERHIStoreOp       StencilStoreOp = ERHIStoreOp::DontCare;
	std::uint32_t     ClearStencil   = 0u;
	std::uint32_t     MipLevel       = 0;
	std::uint32_t     ArrayLayer     = 0;
	/// @brief When true, binds the depth/stencil attachment in read-only layout so shaders may
	///        simultaneously depth-test and sample the same depth texture.
	/// No depth/stencil clears or pipeline writes. Load any aspect whose prior value is needed.
	/// Backends unable to preserve a read-only attachment report Unsupported on BeginRendering.
	bool              bReadOnly      = false;
};

struct FRHIRenderingInfo
{
	FRHIExtent2D                                  RenderArea{};
	std::span<const FRHIRenderingColorAttachment> ColorAttachments;
	const FRHIRenderingDepthAttachment*           DepthAttachment = nullptr;
};

// ── Per-pass parallel command recording ─────────────────────────────────────────────────────

enum class ERHIRecordingError : std::uint8_t
{
	None,
	InvalidState,
	InvalidArgument,
	Unsupported,
	BackendFailure,
};

enum class ERHITimestampPoint : std::uint8_t { Begin, End };

struct FRHIGpuInterval
{
	double Nanoseconds = 0;
	bool bAvailable = false;
};

/// Non-owning recording access for one pass. List lifetime, barriers, layout
/// changes and timing belong to the caller that owns the command list.
class IRHIPassCommands
{
protected:
	~IRHIPassCommands() = default;

public:
	/// Starts with a full-target viewport and scissor. Draws must match color and depth
	/// formats, attachment count and sample count. Apply custom rectangles after this call.
	virtual void BeginRendering(const FRHIRenderingInfo& Info) = 0;
	virtual void EndRendering()                                = 0;

	virtual void SetViewport(float X, float Y, float Width, float Height,
		float MinDepth = 0.0f, float MaxDepth = 1.0f) = 0;
	virtual void SetScissor(std::int32_t X, std::int32_t Y, std::uint32_t Width, std::uint32_t Height) = 0;
	/// Set both faces after binding any stencil-enabled pipeline and before its first draw.
	virtual void SetStencilReference(std::uint32_t Reference) = 0;

	/// Binding a pipeline resets its descriptor bindings. Set the descriptors used by the shader
	/// after binding the pipeline and within the counts declared by its layout.
	/// Draw/dispatch require every descriptor present in the final stages. Unused
	/// slots in a shared layout need no placeholder. Vertex and index bindings
	/// persist across pipeline changes. Bind each referenced vertex slot before drawing.
	virtual void BindPipeline(FRHIPipelineHandle Pipeline) = 0;
	virtual void BindVertexBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer, std::uint64_t Offset = 0) = 0;
	virtual void BindIndexBuffer(FRHIBufferHandle Buffer, std::uint64_t Offset = 0, bool bIndex32 = true) = 0;

	virtual void BindUniformBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer,
		std::uint64_t Offset = 0, std::uint64_t Range = 0) = 0;
	virtual void BindSampledTexture(std::uint32_t Binding, FRHITextureHandle Texture,
		ERHISamplerType Sampler = ERHISamplerType::LinearRepeat) = 0;

	/// Copy packed bytes into the current pipeline's constant range. Offset and
	/// length are multiples of four. No layout can be selected independently.
	virtual void PushConstants(std::uint32_t Offset, std::span<const std::byte> Data) = 0;

	virtual void Draw(std::uint32_t VertexCount, std::uint32_t InstanceCount = 1,
		std::uint32_t FirstVertex = 0, std::uint32_t FirstInstance = 0) = 0;
	virtual void DrawIndexed(std::uint32_t IndexCount, std::uint32_t InstanceCount = 1,
		std::uint32_t FirstIndex = 0, std::int32_t VertexOffset = 0, std::uint32_t FirstInstance = 0) = 0;
	/// Indirect arguments and counts use Indirect buffers and four-byte aligned
	/// byte offsets. Stride must be a multiple of four at least as large as the
	/// command. The full requested window must fit, including its last command.
	/// The producer is responsible for in-bounds index/instance data and the
	/// device limits on FirstInstance and the actual count word. No CPU readback.
	virtual void DrawIndexedIndirect(FRHIBufferHandle ArgBuffer, std::uint64_t Offset,
		std::uint32_t DrawCount, std::uint32_t Stride = sizeof(FRHIDrawIndexedIndirectCommand)) = 0;
	virtual void DrawIndexedIndirectCount(FRHIBufferHandle ArgBuffer, std::uint64_t Offset,
		FRHIBufferHandle CountBuffer, std::uint64_t CountOffset, std::uint32_t MaxDrawCount,
		std::uint32_t Stride = sizeof(FRHIDrawIndexedIndirectCommand)) = 0;

	// ── Compute ────────────────────────────────────────────────────────────────────────────

	virtual void BindComputePipeline(FRHIComputePipelineHandle Pipeline) = 0;
	virtual void BindStorageBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer,
		std::uint64_t Offset = 0, std::uint64_t Range = 0) = 0;
	virtual void BindStorageTexture(std::uint32_t Binding, FRHITextureHandle Texture,
		std::uint32_t MipLevel = 0) = 0;
	virtual void Dispatch(std::uint32_t GroupCountX, std::uint32_t GroupCountY = 1,
		std::uint32_t GroupCountZ = 1) = 0;
	/// The producer supplies one FRHIDispatchIndirectCommand at a four-byte
	/// aligned offset in an Indirect buffer, within MaxComputeWorkGroupCount.
	virtual void DispatchIndirect(FRHIBufferHandle ArgBuffer, std::uint64_t Offset = 0) = 0;

	/// Copy and fill with zero bytes are no-ops. Source and destination memory
	/// ranges must not overlap, including through different handles in the same heap.
	virtual void CopyBuffer(FRHIBufferHandle Src, FRHIBufferHandle Dst, std::uint64_t SizeBytes,
		std::uint64_t SrcOffset = 0, std::uint64_t DstOffset = 0) = 0;
	/// The destination offset and size must be multiples of four.
	virtual void FillBuffer(FRHIBufferHandle Dst, std::uint64_t Offset, std::uint64_t SizeBytes,
		std::uint32_t Data) = 0;
	/// Single-sample 2D base levels. Integer and depth formats require nearest
	/// filtering. Depth formats must match exactly. Check format support on the device.
	virtual void BlitTexture(FRHITextureHandle Src, FRHITextureHandle Dst, bool bLinearFilter = true) = 0;

	// ── Asynchronous frame-recorded texture transfers ──────────────────────────────────────

	/// Record outside rendering. The caller supplies a single-sample color texture
	/// in TransferDst for upload or TransferSrc for readback, with matching usages.
	virtual void CopyBufferToTexture(FRHIBufferHandle Src, FRHITextureHandle Dst,
		const FRHITextureCopyRegion& Region = {}, std::uint64_t SrcBufferOffset = 0) = 0;
	virtual void CopyTextureToBuffer(FRHITextureHandle Src, FRHIBufferHandle Dst,
		const FRHITextureCopyRegion& Region = {}, std::uint64_t DstBufferOffset = 0) = 0;
};

/// Snapshot for this acquisition. The handle also identifies a list being
/// recorded for cancellation. Only an executable result may be submitted.
struct FRHIRecordingResult
{
	FRHICommandListHandle Handle{};
	ERHIRecordingError Error = ERHIRecordingError::None;
	bool Executable = false;
};

/// @brief One acquisition, one Begin/End recording. First failure is sticky until the next
/// acquisition. An unfinished or failed list invalidates the entire submission.
class IRHICommandList : private IRHIPassCommands
{
protected:
	// Borrowed until the owner recycles the list. Only the backend destroys it.
	virtual ~IRHICommandList() = default;

public:
	[[nodiscard]] IRHIPassCommands& PassCommands() noexcept { return *this; }

	using IRHIPassCommands::BeginRendering;
	using IRHIPassCommands::EndRendering;
	using IRHIPassCommands::SetViewport;
	using IRHIPassCommands::SetScissor;
	using IRHIPassCommands::SetStencilReference;
	using IRHIPassCommands::BindPipeline;
	using IRHIPassCommands::BindVertexBuffer;
	using IRHIPassCommands::BindIndexBuffer;
	using IRHIPassCommands::BindUniformBuffer;
	using IRHIPassCommands::BindSampledTexture;
	using IRHIPassCommands::PushConstants;
	using IRHIPassCommands::Draw;
	using IRHIPassCommands::DrawIndexed;
	using IRHIPassCommands::DrawIndexedIndirect;
	using IRHIPassCommands::DrawIndexedIndirectCount;
	using IRHIPassCommands::BindComputePipeline;
	using IRHIPassCommands::BindStorageBuffer;
	using IRHIPassCommands::BindStorageTexture;
	using IRHIPassCommands::Dispatch;
	using IRHIPassCommands::DispatchIndirect;
	using IRHIPassCommands::CopyBuffer;
	using IRHIPassCommands::FillBuffer;
	using IRHIPassCommands::BlitTexture;
	using IRHIPassCommands::CopyBufferToTexture;
	using IRHIPassCommands::CopyTextureToBuffer;

	/// Read before End for cancellation or an early failure check. A rejected
	/// submit is retryable only while the list is still executable.
	[[nodiscard]] virtual FRHIRecordingResult GetRecordingResult() const noexcept = 0;
	virtual void Begin() = 0;
	[[nodiscard]] virtual FRHIRecordingResult End() = 0;

	virtual void TransitionTexture(FRHITextureHandle Texture, ERHITextureState OldState, ERHITextureState NewState) = 0;

	// ── Explicit buffer synchronization / copies ───────────────────────────────────────────

	/// @brief Emits an execution + memory barrier synchronizing prior writes/reads to aliased heap
	///        memory before a newly placed resource reusing overlapping byte ranges is touched.
	virtual void MemoryAliasingBarrier() = 0;

	virtual void BufferBarrier(FRHIBufferHandle Buffer, ERHIBufferState OldState,
		ERHIBufferState NewState) = 0;

	// ── Texture mip chain / blit ───────────────────────────────────────────────────────────

	/// Graphics command outside rendering. Rebuild every lower mip from level zero
	/// of a single-sample, linearly filterable 2D color texture with both transfer
	/// usages. Requires at least two mip levels. Both states cover the whole image
	/// and must be defined, compatible with the texture and its declared usages.
	virtual void GenerateMipmaps(FRHITextureHandle Texture,
		ERHITextureState CurrentState = ERHITextureState::TransferDst,
		ERHITextureState FinalState   = ERHITextureState::ShaderRead) = 0;

	// ── GPU timestamps ─────────────────────────────────────────────────────────────────────

	/// Graphics only. Reset once before the first interval. Number intervals
	/// densely in graphics submission order. Begin and end each interval on
	/// one list, outside rendering scopes. A rejected recording has no results.
	virtual void ResetGpuIntervals(std::uint32_t Count) = 0;
	virtual void WriteGpuTimestamp(std::uint32_t Interval, ERHITimestampPoint Point) = 0;
};

/// Device-lifetime counters. Sizes describe the most recent successful operations
/// on opaque blobs and include any backend-specific header. Zero means none yet.
struct FRHIPipelineCacheStats
{
	std::uint64_t CreatedPipelineCount = 0;
	std::uint64_t RejectedLoadCount    = 0;
	std::uint64_t LastSavedBytes       = 0;
	std::uint64_t LastLoadedBytes      = 0;
	bool          bCacheValid          = false;
};

/// Explicit output operation on the final graphics batch, after its command lists.
/// Direct requires the exact acquired image in Present state. Blit requests a
/// full-surface linear blit from a single-sample TransferSrc color texture.
/// None never acquires or presents an image.
enum class ERHIPresentMode : std::uint8_t
{
	None,
	Direct,
	Blit,
};

struct FRHIPresentRequest
{
	ERHIPresentMode    Mode = ERHIPresentMode::None;
	FRHITextureHandle Texture{};
};

/// Completion of a single queue batch and its earlier work on that queue.
/// Copy the complete point unchanged. Value increases only within one queue of
/// one device lifetime. IsValid checks the shape, submission checks issuance.
struct FRHIQueuePoint
{
	ERHIQueueType Queue    = ERHIQueueType::Graphics;
	std::uint64_t Value    = 0;
	std::uint64_t DeviceId = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return (Queue == ERHIQueueType::Graphics || Queue == ERHIQueueType::AsyncCompute)
			&& Value != 0 && DeviceId != 0;
	}
};

/// All queues used by this and earlier SubmitBatches calls on this device.
/// Independent SubmitAsyncCompute work requires its own queue point or an explicit dependency.
struct FRHIFramePoint
{
	std::uint64_t DeviceId = 0;
	std::uint64_t Epoch = 0;
	[[nodiscard]] constexpr bool IsValid() const noexcept { return DeviceId && Epoch; }
};

enum class ERHISubmitStatus : std::uint8_t
{
	NotSubmitted,       ///< No device call was made.
	Rejected,           ///< Before consumption. Correct invalid arguments before retry.
	Failed,             ///< Backend failure with no confirmed accepted batch. Do not retry.
	Partial,            ///< At least one batch accepted before failure. Do not retry.
	PresentationFailed, ///< All batches accepted, presentation failed. Do not replay.
	Accepted,           ///< CPU submission succeeded. Check Presentation separately.
};

struct FRHISubmitResult
{
	ERHISubmitStatus Status = ERHISubmitStatus::NotSubmitted;
	ERHIPresentationResult Presentation = ERHIPresentationResult::NotRequested;
	FRHIFramePoint Frame{};
	[[nodiscard]] constexpr operator bool() const noexcept { return Status == ERHISubmitStatus::Accepted; }
};

struct FRHIHostBufferWrite
{
	FRHIBufferHandle Buffer{};
	std::span<const std::byte> Data{};
	std::uint64_t Offset = 0;
};

struct FRHICounters
{
	std::uint64_t ValidationErrors = 0;
	std::uint64_t ValidationWarnings = 0;
	std::uint64_t BlockingUploads = 0;
	std::uint64_t Readbacks = 0;
};

/// @brief One queue batch inside a multi-queue submission (`IRHI::SubmitBatches`).
///
/// Each of the two queues preserves submission order. WaitBatchIndex identifies the latest
/// required batch on the other queue, strictly earlier in the input span. Its completion
/// covers all earlier work on that queue. Resource state transitions remain explicit.
struct FRHISubmitBatch
{
	static constexpr std::uint32_t KInvalidBatchIndex = 0xFFFFFFFFu;

	ERHIQueueType                           Queue = ERHIQueueType::Graphics;
	std::span<const FRHICommandListHandle> CommandLists{};
	std::uint32_t                          WaitBatchIndex = KInvalidBatchIndex;
	FRHIPresentRequest                     Present{};
	/// A point from an earlier successful batch or standalone compute submission. The default
	/// {} is the only empty value. A cross-queue wait runs on the GPU. A later
	/// WaitBatchIndex on that source covers it. Same-queue order needs no extra
	/// wait. Explicit resource barriers remain the caller's responsibility.
	FRHIQueuePoint                         WaitFor{};
	/// Emit a GPU-waitable queue point at this batch's index in the output span.
	/// Exporting and waiting across independent queues requires bSupportsAsyncComputeBatches.
	bool                                   bExportPoint = false;
};

/// An opaque placement class, scoped to the initialized device. Only compare
/// for equality. Standalone resources must be allocated through CreateTexture
/// or CreateBuffer. A zero size means the query failed, never a fallback.
enum class ERHIHeapClass : std::uint64_t { Standalone = 0 };

struct FRHIMemoryRequirements
{
	std::uint64_t SizeBytes = 0;
	std::uint64_t Alignment = 1;
	ERHIHeapClass HeapClass = ERHIHeapClass::Standalone;
};

struct FRHIAliasingHeapTag {};
using FRHIAliasingHeapHandle = TRHIHandle<FRHIAliasingHeapTag>;

struct FRHITexturePlacement
{
	std::uint64_t     Offset = 0;
	FRHITextureDesc   Desc{};
	FRHITextureHandle Handle{};
};

struct FRHIBufferPlacement
{
	std::uint64_t    Offset = 0;
	FRHIBufferDesc   Desc{};
	FRHIBufferHandle Handle{};
};

/// @brief Read-only snapshot of RHI resource pools, memory footprint, and deferred-destroy backlog.
struct FRHIResourceInspectStats
{
	std::size_t   LiveBufferCount           = 0;
	std::uint64_t LiveBufferBytes           = 0;
	std::size_t   LiveTextureCount          = 0;
	std::uint64_t LiveTextureEstBytes       = 0;
	std::size_t   LiveGraphicsPsoCount      = 0;
	std::size_t   LiveComputePsoCount       = 0;
	std::size_t   LiveAliasingHeapCount     = 0;
	std::uint64_t LiveAliasingHeapBytes     = 0;
	std::size_t   DeferredDestroyPending    = 0;
	std::size_t   DeferredDestroyQuarantine = 0;
	std::size_t   BindlessOccupiedCount     = 0;

	/// Cumulative for this device, reset on initialization. Creates count successful
	/// publication of owned resources, including placed children later rolled back
	/// by a batch. Destroys count actual backend releases, including deferred ones.
	/// Borrowed swapchain images, private staging and placement probes are excluded.
	std::uint64_t BufferCreates   = 0;
	std::uint64_t BufferDestroys  = 0;
	std::uint64_t TextureCreates  = 0;
	std::uint64_t TextureDestroys = 0;
	std::uint64_t HeapCreates     = 0;
	std::uint64_t HeapDestroys    = 0;
	/// Temporary buffer/image objects actually created to query placement requirements.
	std::uint64_t PlacementProbes = 0;
};

struct FRHIValidationMessage
{
	bool        bIsError = false;
	std::string IdName;
	std::string Message;
};

// ── Device service ──────────────────────────────────────────────────────────────────────────

/// Resource-only service for render features. Register the ResourceAccess()
/// view of the same backend instance. Service leases protect module lifetime,
/// not device lifetime. Join all resource users before shutting down the device.
class IRHIResources
{
protected:
	~IRHIResources() = default;

public:
	// ── Resources ──────────────────────────────────────────────────────────────────────────

	virtual FRHIBufferHandle          CreateBuffer(const FRHIBufferDesc& Desc) = 0;
	void DestroyBuffer(FRHIBufferHandle Buffer) noexcept { DestroyResources({}, { &Buffer, 1 }); }
	/// Synchronous host write to a CpuToGpu buffer. The caller must retire prior GPU
	/// users of the range. No implicit staging, command submission or GPU wait.
	/// To populate a device-only buffer record CopyBuffer from a host buffer.
	/// Applies writes in order. Stops on the first failure. Previous writes remain visible.
	virtual bool WriteHostBuffers(std::span<const FRHIHostBufferWrite> Writes) = 0;
	bool WriteHostBuffer(FRHIBufferHandle Buffer, std::span<const std::byte> Data, std::uint64_t DstOffset = 0)
	{
		const FRHIHostBufferWrite Write{Buffer, Data, DstOffset};
		return WriteHostBuffers({&Write, 1});
	}
	[[nodiscard]] virtual std::uint64_t GetBufferDeviceAddress(FRHIBufferHandle Buffer) const noexcept = 0;

	virtual FRHITextureHandle         CreateTexture(const FRHITextureDesc& Desc) = 0;
	void DestroyTexture(FRHITextureHandle Texture) noexcept { DestroyResources({ &Texture, 1 }, {}); }
	/// Retire caller-owned textures and buffers under the same deferred destruction
	/// rules as individual destroys. The spans need only live until this call returns.
	virtual void DestroyResources(std::span<const FRHITextureHandle> Textures,
		std::span<const FRHIBufferHandle> Buffers) noexcept = 0;
	/// Blocking, tightly packed whole-image upload. Requires a single-sample,
	/// single-mip 2D color texture with Sampled and TransferDst usage. Replaces all
	/// contents and leaves ShaderRead state. Finish prior users first. For partial,
	/// layered or mip uploads record CopyBufferToTexture with explicit transitions.
	virtual bool                      UploadTextureBlocking(FRHITextureHandle Texture,
		std::span<const std::byte> PixelData) = 0;

	[[nodiscard]] virtual ERHIDeviceFault GetDeviceFault() const noexcept = 0;


	[[nodiscard]] bool HasPresentationSurface() const noexcept
	{
		return GetSwapchainInfo().Surface == ERHISurfaceStatus::Attached;
	}
	[[nodiscard]] virtual bool                    IsInitialized() const noexcept = 0;
	/// Read once when several fields must agree across concurrent resize or detach.
	/// Each individual convenience query takes a new snapshot.
	[[nodiscard]] virtual FRHISwapchainInfo       GetSwapchainInfo() const noexcept = 0;
	[[nodiscard]] ERHIFormat           GetSwapchainFormat() const noexcept { return GetSwapchainInfo().Format; }
	[[nodiscard]] FRHIExtent2D         GetSwapchainExtent() const noexcept { return GetSwapchainInfo().Extent; }
	[[nodiscard]] ERHISurfaceTransform GetSwapchainTransform() const noexcept { return GetSwapchainInfo().Transform; }
	/// Immutable between successful initialization and quiescent device shutdown.
	[[nodiscard]] virtual const FRHICapabilities& GetCapabilities() const noexcept = 0;
	/// Individual counters may advance independently.
	[[nodiscard]] virtual FRHICounters GetCounters() const noexcept = 0;

	[[nodiscard]] virtual std::uint64_t GetCurrentFrameEpoch() const noexcept = 0;
	[[nodiscard]] virtual std::uint32_t GetMaxGpuIntervalsPerSlot() const noexcept = 0;
};

/// @brief Backend-agnostic RHI service.
///
/// Threading & lifecycle contract:
///   - All queue / swapchain / resource lifecycle calls serialize on the RHI's dedicated server thread
///     (`FThreadedServer` owned by the RHI module via `Runtime/Async`).
///   - `AcquireCommandList(Slot, ParallelWorkerSlot)` supports parallel recording on distinct worker slots.
///     First use may allocate a backend command pool or list on that worker.
///   - Completion queries are safe from any thread while the device is live. They can
///     sample the driver but never wait for GPU work or dispatch to the server. As with
///     recording, the device owner must quiesce callers before explicit device shutdown.
///     Cached swapchain queries are thread-safe and never dispatch to the server.
///   - Presentation uses `HAL::FWindowSurface`. When the surface reports `Revoking` or `Lost` (including
///     while idle), the RHI stops issuing images. After any already acquired images are released it
///     drains presentation and drops the surface lease without waiting for another frame.
///   - RequestStop rejects new work and drives watcher shutdown and GPU drain asynchronously.
///     Borrowers must finish recording and release all references. Only final Shutdown after the
///     last lease destroys the pools, device and surface. Explicit ShutdownDevice requires quiescence.
class IRHI : private IRHIResources
{
protected:
	virtual ~IRHI() = default;

public:
	[[nodiscard]] IRHIResources& ResourceAccess() noexcept { return *this; }
	[[nodiscard]] const IRHIResources& ResourceAccess() const noexcept { return *this; }
	using IRHIResources::CreateBuffer;
	using IRHIResources::DestroyBuffer;
	using IRHIResources::WriteHostBuffers;
	using IRHIResources::WriteHostBuffer;
	using IRHIResources::GetBufferDeviceAddress;
	using IRHIResources::CreateTexture;
	using IRHIResources::DestroyTexture;
	using IRHIResources::DestroyResources;
	using IRHIResources::UploadTextureBlocking;
	using IRHIResources::GetDeviceFault;
	using IRHIResources::HasPresentationSurface;
	using IRHIResources::IsInitialized;
	using IRHIResources::GetSwapchainInfo;
	using IRHIResources::GetSwapchainFormat;
	using IRHIResources::GetSwapchainExtent;
	using IRHIResources::GetSwapchainTransform;
	using IRHIResources::GetCapabilities;
	using IRHIResources::GetCounters;
	using IRHIResources::GetCurrentFrameEpoch;
	using IRHIResources::GetMaxGpuIntervalsPerSlot;

	// ── Lifetime & Presentation Surface ────────────────────────────────────────────────────

	/// @brief Initializes the GPU device (headless if `Desc.Surface` is empty; windowed otherwise).
	///        When initialized with a surface, RHI assumes ownership of `Desc.Surface` and monitors
	///        its revocation / loss / resize automatically. Repeated initialization
	///        fails without changing the live device, including for matching parameters.
	virtual bool Initialize(FRHIInitDesc&& Desc) = 0;

	/// @brief Shuts down the GPU device, releases all GPU objects, and resets any held `FWindowSurface`.
	/// Only the device owner may call this. First join every recording task and release all lists.
	virtual void ShutdownDevice() = 0;

	/// Attach a valid surface to a presentation-capable detached device. Never replaces
	/// an existing attachment. Detach explicitly before attaching another generation.
	/// Consumes the candidate even on failure. A rejected lease is released before return.
	virtual bool AttachSurface(HAL::FWindowSurface&& Surface) = 0;
	/// Stop issuing images. Detaching lasts until outstanding images are returned.
	/// Unsupported denotes a device initialized without presentation support.
	virtual ERHISurfaceStatus DetachSurface() = 0;
	virtual void SetVSync(bool Enabled) noexcept = 0;

	/// @brief Either zero dimension pauses presentation until both are explicitly nonzero.
	virtual bool Resize(std::uint32_t Width, std::uint32_t Height) = 0;

	/// @brief Waits until all queued GPU work on every queue has completed.
	/// Returns false on failure. Only success permits releasing in-flight resources.
	virtual bool WaitIdle() = 0;
	virtual FRHIPipelineHandle        CreateGraphicsPipeline(const FRHIGraphicsPipelineDesc& Desc) = 0;
	virtual void                      DestroyPipeline(FRHIPipelineHandle Pipeline) = 0;

	[[nodiscard]] virtual std::uint32_t RegisterBindlessTexture(FRHITextureHandle Texture,
		ERHISamplerType Sampler = ERHISamplerType::LinearRepeat) = 0;
	virtual void                      UnregisterBindlessTexture(std::uint32_t BindlessIndex) = 0;

	virtual FRHIComputePipelineHandle CreateComputePipeline(const FRHIComputePipelineDesc& Desc) = 0;
	virtual void                      DestroyComputePipeline(FRHIComputePipelineHandle Pipeline) = 0;

	/// Synchronous staging reads. Finish independent compute writers before calling.
	/// Mapped GpuToCpu reads require prior completion. Other buffers require TransferSrc
	/// and a synchronous staging copy. For asynchronous transfers record CopyBuffer.
	virtual bool                      ReadbackBuffer(FRHIBufferHandle Buffer, std::span<std::byte> OutData,
		std::uint64_t SrcOffset = 0) = 0;
	/// Synchronous graphics staging read of a single-sample TransferSrc color texture.
	/// Restores CurrentState after the copy.
	/// WaitFor follows FRHISubmitBatch::WaitFor. Supply the latest independent
	/// compute access, or ensure it has completed. The GPU waits on that point
	/// before the first transition. For async readback record CopyTextureToBuffer.
	virtual bool                      ReadbackTexture(FRHITextureHandle Texture, std::uint32_t& OutWidth,
		std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8,
		ERHITextureState CurrentState = ERHITextureState::TransferSrc, FRHIQueuePoint WaitFor = {}) = 0;

	// ── GPU timestamps ─────────────────────────────────────────────────────────────────────

	/// Zero capacity means timing is unavailable. Read after reopening the
	/// slot. Unavailable values are distinct from a measured zero duration.
	[[nodiscard]] virtual std::uint32_t ReadGpuIntervals(std::size_t Slot,
		std::span<FRHIGpuInterval> Out) const = 0;

	// ── Frame execution / parallel recording ───────────────────────────────────────────────

	/// On failure no command list may be recorded for this slot. Check GetDeviceFault before retry.
	virtual bool             BeginFrameSlot(std::size_t Slot) = 0;
	/// @brief One caller per slot/worker/queue during an admitted frame. Unsupported queues
	///        return null. Submit only through the matching queue of the same frame slot.
	virtual IRHICommandList* AcquireCommandList(std::size_t Slot, std::size_t ParallelWorkerSlot,
		ERHIQueueType Queue = ERHIQueueType::Graphics) = 0;

	/// @brief Acquires the current swapchain backbuffer image for `Slot` so a pass can render directly
	///        to it without an extra full-screen present blit (crucial for mobile TBDR & 2D pipelines).
	/// @return A valid borrowed `FRHITextureHandle` representing the acquired swapchain image for this
	///         frame (`ColorAttachment` usage, initial state `Undefined`), or an invalid handle if
	///         headless / minimized / surface lost. The handle is automatically released on submit or
	///         `ReleaseSwapchainTexture(Slot)` and MUST NOT be passed to `DestroyTexture`.
	[[nodiscard]] virtual FRHITextureHandle AcquireSwapchainTexture(std::size_t Slot) = 0;

	/// @brief Abandon the acquired image and close this slot without presenting it.
	/// This may retire the swapchain. Use only when abandoning a frame before submit.
	virtual void ReleaseSwapchainTexture(std::size_t Slot) = 0;

	// ── Read-only state / validation diagnostics ───────────────────────────────────────────

	/// Thread-safe sampling without a GPU wait. Fields can advance independently
	/// under concurrent allocation and retirement. Compare deltas at stable boundaries.
	virtual void GetResourceInspectStats(FRHIResourceInspectStats& OutStats) const
	{
		OutStats = FRHIResourceInspectStats{};
	}

	/// @brief Copies up to the most recent validation errors/warnings captured by the backend.
	virtual void CopyRecentValidationMessages(std::vector<FRHIValidationMessage>& OutMessages) const
	{
		OutMessages.clear();
	}

	// ── Explicit frame-ordering epochs ─────────────────────────────────────────────────────

	/// Numeric watermarks are scoped to a live device. Only carry the complete point
	/// across device lifetimes. An unconfirmed query can be conservative under contention.
	[[nodiscard]] virtual FRHIFramePoint GetCompletedFramePoint() const noexcept = 0;
	[[nodiscard]] std::uint64_t GetCompletedFrameEpoch() const noexcept { return GetCompletedFramePoint().Epoch; }
	[[nodiscard]] bool IsFrameEpochComplete(FRHIFramePoint Point) const noexcept
	{
		const auto Complete = GetCompletedFramePoint();
		return Point.IsValid() && Point.DeviceId == Complete.DeviceId && Point.Epoch <= Complete.Epoch;
	}
	/// Independent of the completed prefix. A later slot may finish first.
	[[nodiscard]] virtual bool IsSlotComplete(std::size_t Slot) const noexcept = 0;
	/// Frame and worker counts are zero before initialization and after shutdown.
	[[nodiscard]] virtual std::size_t   GetFramesInFlight() const noexcept = 0;
	/// Valid recording indices are [0, GetParallelWorkerSlots()) on the initialized device.
	[[nodiscard]] virtual std::size_t   GetParallelWorkerSlots() const noexcept = 0;

	// ── Persistent pipeline cache ──────────────────────────────────────────────────────────

	/// Persist and restore opaque backend data unchanged. Invalid or incompatible
	/// blobs are rejected without clearing the live cache.
	virtual bool LoadPipelineCacheBytes(std::span<const std::byte> CacheBytes) = 0;
	virtual bool SavePipelineCacheBytes(std::vector<std::byte>& OutCacheBytes) = 0;
	virtual void GetPipelineCacheStats(FRHIPipelineCacheStats& OutStats) = 0;

	// ── Standalone compute ──────────────────────────────────────────────────────────────

	/// @brief Serialize acquisition, recording, result inspection and submit/discard on one
	/// driver. Release the pointer before the next acquisition once End fails, or immediately
	/// after submit or discard succeeds. A rejected submission leaves a valid list retryable.
	virtual IRHICommandList* AcquireAsyncComputeCommandList() = 0;
	/// @brief Abandon an unsubmitted standalone recording after all pointer access has stopped.
	/// Neither frame command lists nor previously submitted work can be discarded here.
	virtual bool             DiscardAsyncComputeCommandList(FRHICommandListHandle CommandList) = 0;
	/// Return an issued point on success, an empty point otherwise. With no
	/// cross-queue support it is waitable only on the issuing queue.
	virtual bool SubmitAsyncCompute(FRHICommandListHandle CommandList, FRHIQueuePoint& OutPoint) = 0;
	/// False for foreign, malformed, unissued or incomplete points. Check GetDeviceFault
	/// to distinguish a failed device. Never releases references from the calling thread.
	[[nodiscard]] virtual bool IsQueuePointComplete(FRHIQueuePoint Point) const noexcept = 0;

	/// @brief Submit an admitted frame. A graphics-only or empty frame uses this same path.
	/// Explicit async batches require bSupportsAsyncComputeBatches. Slot completion includes
	/// every queue. At most the last graphics batch may request presentation. The caller
	/// declares all dependencies and final texture states. CPU validation failure leaves
	/// executable lists retryable within the admitted slot. Supply one output per batch
	/// when exporting any points. Only exported indices of a successful call are written.
	/// A backend failure can follow partial GPU acceptance. Consult this result before retry.
	[[nodiscard]] virtual FRHISubmitResult SubmitBatches(std::size_t Slot,
		std::span<const FRHISubmitBatch> Batches, std::span<FRHIQueuePoint> Outputs = {}) = 0;

	// ── Intra-frame transient aliasing heaps (placed resources) ─────────────────

	[[nodiscard]] virtual FRHIMemoryRequirements GetTextureMemoryRequirements(
		const FRHITextureDesc& Desc) = 0;
	[[nodiscard]] virtual FRHIMemoryRequirements GetBufferMemoryRequirements(
		const FRHIBufferDesc& Desc) = 0;
	/// Combine only equal non-Standalone classes. Supply the span size and
	/// maximum power-of-two alignment. Offsets must satisfy each resource's
	/// alignment and fit within the heap. The caller orders overlapping uses.
	[[nodiscard]] virtual FRHIAliasingHeapHandle CreateAliasingHeap(
		const FRHIMemoryRequirements& Requirements) = 0;
	virtual void                                 DestroyAliasingHeap(FRHIAliasingHeapHandle Heap) noexcept = 0;
	/// Synchronous placement in one heap. All output handles must be {} on entry.
	/// A nonempty output rejects the entire request without modifying any entry.
	/// On failure all resources created by this call are retired and outputs reset.
	[[nodiscard]] virtual bool CreateAliasedResources(FRHIAliasingHeapHandle Heap,
		std::span<FRHITexturePlacement> Textures, std::span<FRHIBufferPlacement> Buffers) = 0;
	[[nodiscard]] FRHITextureHandle CreateAliasedTexture(FRHIAliasingHeapHandle Heap,
		std::uint64_t HeapOffset, const FRHITextureDesc& Desc)
	{
		FRHITexturePlacement Item{ HeapOffset, Desc, {} };
		return CreateAliasedResources(Heap, { &Item, 1 }, {}) ? Item.Handle : FRHITextureHandle{};
	}
	[[nodiscard]] FRHIBufferHandle CreateAliasedBuffer(FRHIAliasingHeapHandle Heap,
		std::uint64_t HeapOffset, const FRHIBufferDesc& Desc)
	{
		FRHIBufferPlacement Item{ HeapOffset, Desc, {} };
		return CreateAliasedResources(Heap, {}, { &Item, 1 }) ? Item.Handle : FRHIBufferHandle{};
	}
};

/// @brief Acquires a lifetime-protected lease on the RHI service.
[[nodiscard]] inline TServiceLease<IRHI> GetRHI(const FServiceRegistry& Services = GetServiceRegistry())
{
	return Services.Acquire<IRHI>();
}

} // namespace Maho
