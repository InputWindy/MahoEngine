// Adapted from Maho2 RHI (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Internal Vulkan-side type mappings for the anonymous `RHI.dll` backend: format / usage /
///        render-state translation and the single image-barrier recorder that both tiers share.
/// @note This header is PRIVATE to the plugin. It is the one place `vulkan/vulkan.h` is pulled in for
///       the mapping layer, and it never leaks across the module boundary (`Public/RHI/IRHI.h` is the
///       only header a consumer sees).
/// @note The mappings carry the single Vulkan 1.3 Synchronization2 (`VkPipelineStageFlags2` /
///        `VkAccessFlags2`) spelling of every `ERHITextureState` / `ERHIBufferState`; there is no
///        second dialect to keep in sync.
#pragma once

#if defined(_MSC_VER)
#	pragma warning(push, 0)
#endif
#include <vulkan/vulkan.h>
#if defined(_MSC_VER)
#	pragma warning(pop)
#endif

#include <RHI/IRHI.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace Maho::RHI
{

/// @brief Color attachments a single `BeginRendering` may bind (mirrors `KMaxRHIColorAttachments`).
inline constexpr std::uint32_t KMaxColorAttachments = KMaxRHIColorAttachments;

/// @brief Hard ceiling for the single-sourced `K` (`r.FramesInFlight`); keeps fixed-size bookkeeping
///        honest without a heap allocation per slot.
inline constexpr std::size_t KMaxFramesInFlight = 16;

/// @brief Timestamp queries ONE ring slot owns (`IRHI::GetMaxTimestampQueriesPerSlot`).
///
/// 512 covers up to 256 passes per frame at two queries per pass.
inline constexpr std::uint32_t KMaxTimestampQueriesPerSlot = 512;

// ----------------------------------------------------------------------------------------------

/// @brief `ERHIFormat` -> `VkFormat` (unknown maps to `VK_FORMAT_UNDEFINED`).
[[nodiscard]] inline VkFormat ToVkFormat(ERHIFormat Format) noexcept
{
	switch (Format)
	{
	case ERHIFormat::R8G8B8A8_UNorm:      return VK_FORMAT_R8G8B8A8_UNORM;
	case ERHIFormat::R8G8B8A8_SRGB:       return VK_FORMAT_R8G8B8A8_SRGB;
	case ERHIFormat::B8G8R8A8_UNorm:      return VK_FORMAT_B8G8R8A8_UNORM;
	case ERHIFormat::B8G8R8A8_SRGB:       return VK_FORMAT_B8G8R8A8_SRGB;
	case ERHIFormat::R16G16B16A16_SFloat: return VK_FORMAT_R16G16B16A16_SFLOAT;
	case ERHIFormat::D32_SFloat:          return VK_FORMAT_D32_SFLOAT;
	case ERHIFormat::D24_UNorm_S8_UInt:   return VK_FORMAT_D24_UNORM_S8_UINT;
	case ERHIFormat::R8_UNorm:            return VK_FORMAT_R8_UNORM;
	case ERHIFormat::R16_SFloat:          return VK_FORMAT_R16_SFLOAT;
	case ERHIFormat::R32_SFloat:          return VK_FORMAT_R32_SFLOAT;
	case ERHIFormat::R16G16_SFloat:       return VK_FORMAT_R16G16_SFLOAT;
	case ERHIFormat::R32_UInt:            return VK_FORMAT_R32_UINT;
	case ERHIFormat::R32G32_UInt:         return VK_FORMAT_R32G32_UINT;
	case ERHIFormat::BC1_UNorm:           return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
	case ERHIFormat::BC1_SRGB:            return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
	case ERHIFormat::BC5_UNorm:           return VK_FORMAT_BC5_UNORM_BLOCK;
	case ERHIFormat::BC7_UNorm:           return VK_FORMAT_BC7_UNORM_BLOCK;
	case ERHIFormat::ETC2_R8G8B8A8_UNorm: return VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK;
	case ERHIFormat::ETC2_R8G8B8A8_SRGB:  return VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK;
	case ERHIFormat::ASTC_4x4_UNorm:      return VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
	case ERHIFormat::ASTC_4x4_SRGB:       return VK_FORMAT_ASTC_4x4_SRGB_BLOCK;
	case ERHIFormat::ASTC_6x6_UNorm:      return VK_FORMAT_ASTC_6x6_UNORM_BLOCK;
	case ERHIFormat::ASTC_6x6_SRGB:       return VK_FORMAT_ASTC_6x6_SRGB_BLOCK;
	case ERHIFormat::Unknown:             break;
	}
	return VK_FORMAT_UNDEFINED;
}

// ----------------------------------------------------------------------------------------------
///        (in particular, sRGB-ness is never inferred from an `_UNORM` sibling).
[[nodiscard]] inline ERHIFormat FromVkFormat(VkFormat Format) noexcept
{
	switch (Format)
	{
	case VK_FORMAT_R8G8B8A8_UNORM:      return ERHIFormat::R8G8B8A8_UNorm;
	case VK_FORMAT_R8G8B8A8_SRGB:       return ERHIFormat::R8G8B8A8_SRGB;
	case VK_FORMAT_B8G8R8A8_UNORM:      return ERHIFormat::B8G8R8A8_UNorm;
	case VK_FORMAT_B8G8R8A8_SRGB:       return ERHIFormat::B8G8R8A8_SRGB;
	case VK_FORMAT_R16G16B16A16_SFLOAT: return ERHIFormat::R16G16B16A16_SFloat;
	case VK_FORMAT_D32_SFLOAT:          return ERHIFormat::D32_SFloat;
	case VK_FORMAT_D24_UNORM_S8_UINT:   return ERHIFormat::D24_UNorm_S8_UInt;
	case VK_FORMAT_R8_UNORM:            return ERHIFormat::R8_UNorm;
	case VK_FORMAT_R16_SFLOAT:          return ERHIFormat::R16_SFloat;
	case VK_FORMAT_R32_SFLOAT:          return ERHIFormat::R32_SFloat;
	case VK_FORMAT_R16G16_SFLOAT:       return ERHIFormat::R16G16_SFloat;
	case VK_FORMAT_R32_UINT:            return ERHIFormat::R32_UInt;
	case VK_FORMAT_R32G32_UINT:         return ERHIFormat::R32G32_UInt;
	case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return ERHIFormat::BC1_UNorm;
	case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:  return ERHIFormat::BC1_SRGB;
	case VK_FORMAT_BC5_UNORM_BLOCK:      return ERHIFormat::BC5_UNorm;
	case VK_FORMAT_BC7_UNORM_BLOCK:      return ERHIFormat::BC7_UNorm;
	case VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK: return ERHIFormat::ETC2_R8G8B8A8_UNorm;
	case VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK:  return ERHIFormat::ETC2_R8G8B8A8_SRGB;
	case VK_FORMAT_ASTC_4x4_UNORM_BLOCK:      return ERHIFormat::ASTC_4x4_UNorm;
	case VK_FORMAT_ASTC_4x4_SRGB_BLOCK:       return ERHIFormat::ASTC_4x4_SRGB;
	case VK_FORMAT_ASTC_6x6_UNORM_BLOCK:      return ERHIFormat::ASTC_6x6_UNorm;
	case VK_FORMAT_ASTC_6x6_SRGB_BLOCK:       return ERHIFormat::ASTC_6x6_SRGB;
	default:                            break;
	}
	return ERHIFormat::Unknown;
}

/// @brief True for the two UNSIGNED INTEGER colour formats (`R32_UInt` / `R32G32_UInt`).
///
/// Two rules hang off this predicate and nowhere else, which is exactly why it lives next to the format
/// table instead of being re-derived at each call site:
///   - a Vulkan colour attachment with an integer format may NOT be blended, so `CreateGraphicsPipeline`
///     forces `blendEnable = VK_FALSE` regardless of what the caller asked for;
///   - its clear value is the UNION's `uint32` arm, not the `float32` one (see `BeginRendering`).
///
/// @note Deliberately NOT "a format whose components are integers": `D24_UNorm_S8_UInt` is a depth
///       format, and a UNORM format is filtered / blended like a float one.
[[nodiscard]] inline bool IsIntegerColorFormat(ERHIFormat Format) noexcept
{
	return Format == ERHIFormat::R32_UInt || Format == ERHIFormat::R32G32_UInt;
}

/// @brief Bytes per pixel of the colour formats a CPU-side pixel copy can address (`0` == this format
///        cannot be filled from / copied to host pixel data at all, e.g. a depth format).
///
/// ONE table for BOTH upload paths, which is why it is declared here (a shared format property that
/// every RHI translation unit already sees) rather than being re-derived at each call site:
///   - `IRHI::UploadTexture` (blocking one-shot: staging + fence) sizes the pixel span with it;
///   - `IRHICommandList::CopyBufferToTexture` (frame-recorded, zero WaitIdle) sizes the recorded
///     `VkBufferImageCopy` and enforces the texel-block alignment of its source offset with it.
/// The definition lives in `VulkanResources.cpp`, next to the upload machinery that owns the rule.
///
/// @note The two integer formats answer `4` / `8` here but are deliberately NOT in
///       `IsCapturableRgba8Format`: a `R32_UInt` page table copied out as "RGBA8" would hand a caller
///       four meaningless bytes per entry. Bytes-per-pixel is a SIZE answer, never an "is an image" one.
[[nodiscard]] std::uint32_t GetFormatBytesPerPixel(ERHIFormat Format) noexcept;

// ── Block-compressed (BCn) addressing (Wave 2C / W2C.3) ─────────────────────────────────────
//
// A BCn format has no "bytes per pixel": its addressable unit is a 4x4 TEXEL BLOCK. Every site that
// turns an extent into a byte count (the blocking `UploadTexture`, the frame-recorded
// `CopyBufferToTexture` / `CopyTextureToBuffer`, and the offset alignment each of them enforces) goes
// through the four helpers below, so the three paths can never disagree about a compressed row — the
// exact class of bug that produces a squashed / striped texture with every draw issued correctly.

[[nodiscard]] inline bool IsBCCompressedFormat(ERHIFormat Format) noexcept
{
	switch (Format)
	{
	case ERHIFormat::BC1_UNorm:
	case ERHIFormat::BC1_SRGB:
	case ERHIFormat::BC5_UNorm:
	case ERHIFormat::BC7_UNorm:
		return true;
	default:
		break;
	}
	return false;
}

[[nodiscard]] inline bool IsETC2CompressedFormat(ERHIFormat Format) noexcept
{
	return Format == ERHIFormat::ETC2_R8G8B8A8_UNorm || Format == ERHIFormat::ETC2_R8G8B8A8_SRGB;
}

[[nodiscard]] inline bool IsASTCCompressedFormat(ERHIFormat Format) noexcept
{
	switch (Format)
	{
	case ERHIFormat::ASTC_4x4_UNorm:
	case ERHIFormat::ASTC_4x4_SRGB:
	case ERHIFormat::ASTC_6x6_UNorm:
	case ERHIFormat::ASTC_6x6_SRGB:
		return true;
	default:
		break;
	}
	return false;
}

/// @brief `true` for any block-compressed format (BCn / ETC2 / ASTC).
[[nodiscard]] inline bool IsBlockCompressedFormat(ERHIFormat Format) noexcept
{
	return IsBCCompressedFormat(Format) || IsETC2CompressedFormat(Format) || IsASTCCompressedFormat(Format);
}

/// @brief Bytes of ONE texel block (`8` for BC1, `16` for BC5/BC7/ETC2-RGBA/ASTC, `0` for uncompressed).
[[nodiscard]] inline std::uint32_t GetFormatBlockBytes(ERHIFormat Format) noexcept
{
	switch (Format)
	{
	case ERHIFormat::BC1_UNorm:
	case ERHIFormat::BC1_SRGB:
		return 8;
	case ERHIFormat::BC5_UNorm:
	case ERHIFormat::BC7_UNorm:
	case ERHIFormat::ETC2_R8G8B8A8_UNorm:
	case ERHIFormat::ETC2_R8G8B8A8_SRGB:
	case ERHIFormat::ASTC_4x4_UNorm:
	case ERHIFormat::ASTC_4x4_SRGB:
	case ERHIFormat::ASTC_6x6_UNorm:
	case ERHIFormat::ASTC_6x6_SRGB:
		return 16;
	default:
		break;
	}
	return 0;
}

/// @brief Texel-block edge of the format's addressing unit (`6` for ASTC 6x6, `4` for BCn/ETC2/ASTC 4x4, `1` otherwise).
[[nodiscard]] inline std::uint32_t GetFormatBlockEdge(ERHIFormat Format) noexcept
{
	if (Format == ERHIFormat::ASTC_6x6_UNorm || Format == ERHIFormat::ASTC_6x6_SRGB)
	{
		return 6u;
	}
	return IsBlockCompressedFormat(Format) ? 4u : 1u;
}

/// @brief Bytes of ONE tightly packed row of `WidthTexels` texels of `Format`.
[[nodiscard]] inline std::uint64_t GetFormatRowBytes(ERHIFormat Format,
	std::uint32_t WidthTexels) noexcept
{
	if (WidthTexels == 0)
	{
		return 0;
	}
	if (IsBlockCompressedFormat(Format))
	{
		const std::uint64_t Edge   = static_cast<std::uint64_t>(GetFormatBlockEdge(Format));
		const std::uint64_t Blocks = (static_cast<std::uint64_t>(WidthTexels) + Edge - 1u) / Edge;
		return Blocks * static_cast<std::uint64_t>(GetFormatBlockBytes(Format));
	}
	return static_cast<std::uint64_t>(WidthTexels)
		* static_cast<std::uint64_t>(GetFormatBytesPerPixel(Format));
}

/// @brief Bytes of a tightly packed `Width x Height x Depth` region repeated for `LayerCount` layers.
[[nodiscard]] inline std::uint64_t GetFormatLinearSize(ERHIFormat Format, std::uint32_t Width,
	std::uint32_t Height, std::uint32_t Depth, std::uint32_t LayerCount) noexcept
{
	if (Width == 0 || Height == 0 || Depth == 0 || LayerCount == 0)
	{
		return 0;
	}

	const std::uint64_t RowBytes = GetFormatRowBytes(Format, Width);
	if (RowBytes == 0)
	{
		return 0;
	}

	const std::uint64_t Edge = static_cast<std::uint64_t>(GetFormatBlockEdge(Format));
	const std::uint64_t Rows = IsBlockCompressedFormat(Format)
		? (static_cast<std::uint64_t>(Height) + Edge - 1u) / Edge
		: static_cast<std::uint64_t>(Height);
	return RowBytes * Rows * static_cast<std::uint64_t>(Depth)
		* static_cast<std::uint64_t>(LayerCount);
}

/// @brief The offset alignment a buffer -> image copy must honour for `Format`.
///
/// `VkBufferImageCopy::bufferOffset` has to be a multiple of the format's texel BLOCK size, so this is
/// the block byte count for BCn and the bytes-per-pixel otherwise. A caller that used "bytes per
/// pixel" for a BC format would divide by `0`; a caller that used it for the alignment would reject
/// every legal 8-byte-aligned BC1 offset.
[[nodiscard]] inline std::uint32_t GetFormatTexelBlockBytes(ERHIFormat Format) noexcept
{
	if (IsBlockCompressedFormat(Format))
	{
		return GetFormatBlockBytes(Format);
	}
	return GetFormatBytesPerPixel(Format);
}

/// @brief True for the two depth formats the RHI exposes.
[[nodiscard]] inline bool IsDepthFormat(ERHIFormat Format) noexcept
{
	return Format == ERHIFormat::D32_SFloat || Format == ERHIFormat::D24_UNorm_S8_UInt;
}

/// @brief Aspect mask for barriers / image views: depth formats carry the depth aspect, and the
///        combined depth-stencil format carries BOTH (a barrier must cover every aspect it owns).
[[nodiscard]] inline VkImageAspectFlags GetAspectFlags(ERHIFormat Format) noexcept
{
	switch (Format)
	{
	case ERHIFormat::D32_SFloat:        return VK_IMAGE_ASPECT_DEPTH_BIT;
	case ERHIFormat::D24_UNorm_S8_UInt: return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
	default:                            return VK_IMAGE_ASPECT_COLOR_BIT;
	}
}

[[nodiscard]] inline VkImageUsageFlags ToVkImageUsage(ERHITextureUsage Usage) noexcept
{
	VkImageUsageFlags Flags = 0;
	const std::uint32_t Bits = static_cast<std::uint32_t>(Usage);
	if ((Bits & static_cast<std::uint32_t>(ERHITextureUsage::ColorAttachment)) != 0)
	{
		Flags |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	}
	if ((Bits & static_cast<std::uint32_t>(ERHITextureUsage::DepthStencilAttachment)) != 0)
	{
		Flags |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
	}
	if ((Bits & static_cast<std::uint32_t>(ERHITextureUsage::Sampled)) != 0)
	{
		Flags |= VK_IMAGE_USAGE_SAMPLED_BIT;
	}
	if ((Bits & static_cast<std::uint32_t>(ERHITextureUsage::TransferSrc)) != 0)
	{
		Flags |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	}
	if ((Bits & static_cast<std::uint32_t>(ERHITextureUsage::TransferDst)) != 0)
	{
		Flags |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	}
	if ((Bits & static_cast<std::uint32_t>(ERHITextureUsage::Storage)) != 0)
	{
		Flags |= VK_IMAGE_USAGE_STORAGE_BIT;
	}
	// Vulkan spec VUID-VkImageCreateInfo-usage-00963: TRANSIENT_ATTACHMENT_BIT may only be combined
	// with attachment usages (COLOR / DEPTH_STENCIL / INPUT). Silently strip it if caller also asked
	// for Sampled / Transfer / Storage so callers don't trigger a validation error on fallback paths.
	if ((Bits & static_cast<std::uint32_t>(ERHITextureUsage::Transient)) != 0)
	{
		constexpr VkImageUsageFlags KNonTransientMask = VK_IMAGE_USAGE_SAMPLED_BIT
			| VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
		if ((Flags & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) != 0
			&& (Flags & KNonTransientMask) == 0)
		{
			Flags |= VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
		}
	}
	return Flags;
}

[[nodiscard]] inline VkBufferUsageFlags ToVkBufferUsage(ERHIBufferUsage Usage) noexcept
{
	VkBufferUsageFlags Flags = 0;
	const std::uint32_t Bits = static_cast<std::uint32_t>(Usage);
	if ((Bits & static_cast<std::uint32_t>(ERHIBufferUsage::Vertex)) != 0)
	{
		Flags |= VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
	}
	if ((Bits & static_cast<std::uint32_t>(ERHIBufferUsage::Index)) != 0)
	{
		Flags |= VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
	}
	if ((Bits & static_cast<std::uint32_t>(ERHIBufferUsage::Uniform)) != 0)
	{
		Flags |= VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
	}
	if ((Bits & static_cast<std::uint32_t>(ERHIBufferUsage::Storage)) != 0)
	{
		Flags |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	}
	if ((Bits & static_cast<std::uint32_t>(ERHIBufferUsage::TransferSrc)) != 0)
	{
		Flags |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
	}
	if ((Bits & static_cast<std::uint32_t>(ERHIBufferUsage::TransferDst)) != 0)
	{
		Flags |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	}
	if ((Bits & static_cast<std::uint32_t>(ERHIBufferUsage::Indirect)) != 0)
	{
		Flags |= VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
	}
	return Flags;
}

[[nodiscard]] inline VkCompareOp ToVkCompareOp(ERHICompareOp Op) noexcept
{
	switch (Op)
	{
	case ERHICompareOp::Always:         return VK_COMPARE_OP_ALWAYS;
	case ERHICompareOp::Less:           return VK_COMPARE_OP_LESS;
	case ERHICompareOp::LessOrEqual:    return VK_COMPARE_OP_LESS_OR_EQUAL;
	case ERHICompareOp::Greater:        return VK_COMPARE_OP_GREATER;
	case ERHICompareOp::GreaterOrEqual: return VK_COMPARE_OP_GREATER_OR_EQUAL;
	case ERHICompareOp::Equal:          return VK_COMPARE_OP_EQUAL;
	case ERHICompareOp::NotEqual:       return VK_COMPARE_OP_NOT_EQUAL;
	case ERHICompareOp::Never:          return VK_COMPARE_OP_NEVER;
	}
	return VK_COMPARE_OP_ALWAYS;
}

[[nodiscard]] inline VkStencilOp ToVkStencilOp(ERHIStencilOp Op) noexcept
{
	switch (Op)
	{
	case ERHIStencilOp::Keep:              return VK_STENCIL_OP_KEEP;
	case ERHIStencilOp::Zero:              return VK_STENCIL_OP_ZERO;
	case ERHIStencilOp::Replace:           return VK_STENCIL_OP_REPLACE;
	case ERHIStencilOp::IncrementAndClamp: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
	case ERHIStencilOp::DecrementAndClamp: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
	case ERHIStencilOp::Invert:            return VK_STENCIL_OP_INVERT;
	case ERHIStencilOp::IncrementAndWrap:  return VK_STENCIL_OP_INCREMENT_AND_WRAP;
	case ERHIStencilOp::DecrementAndWrap:  return VK_STENCIL_OP_DECREMENT_AND_WRAP;
	}
	return VK_STENCIL_OP_KEEP;
}

[[nodiscard]] inline VkStencilOpState ToVkStencilOpState(const FRHIStencilFaceState& Face) noexcept
{
	VkStencilOpState Out{};
	Out.failOp      = ToVkStencilOp(Face.FailOp);
	Out.passOp      = ToVkStencilOp(Face.PassOp);
	Out.depthFailOp = ToVkStencilOp(Face.DepthFailOp);
	Out.compareOp   = ToVkCompareOp(Face.CompareOp);
	Out.compareMask = Face.CompareMask;
	Out.writeMask   = Face.WriteMask;
	Out.reference   = Face.Reference;
	return Out;
}

[[nodiscard]] inline VkSampleCountFlagBits ToVkSampleCount(ERHISampleCount Samples) noexcept
{
	switch (Samples)
	{
	case ERHISampleCount::Count1: return VK_SAMPLE_COUNT_1_BIT;
	case ERHISampleCount::Count2: return VK_SAMPLE_COUNT_2_BIT;
	case ERHISampleCount::Count4: return VK_SAMPLE_COUNT_4_BIT;
	case ERHISampleCount::Count8: return VK_SAMPLE_COUNT_8_BIT;
	}
	return VK_SAMPLE_COUNT_1_BIT;
}

[[nodiscard]] inline VkPrimitiveTopology ToVkTopology(ERHIPrimitiveTopology Topology) noexcept
{
	switch (Topology)
	{
	case ERHIPrimitiveTopology::TriangleList:  return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	case ERHIPrimitiveTopology::TriangleStrip: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
	case ERHIPrimitiveTopology::LineList:      return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
	case ERHIPrimitiveTopology::LineStrip:     return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
	case ERHIPrimitiveTopology::PointList:     return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
	}
	return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

[[nodiscard]] inline VkPolygonMode ToVkPolygonMode(ERHIPolygonMode Mode) noexcept
{
	return Mode == ERHIPolygonMode::Wireframe ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
}

[[nodiscard]] inline bool HasStencilAspect(ERHIFormat Format) noexcept
{
	return Format == ERHIFormat::D24_UNorm_S8_UInt;
}

[[nodiscard]] inline VkCullModeFlags ToVkCullMode(ERHICullMode Mode) noexcept
{
	switch (Mode)
	{
	case ERHICullMode::None:  return VK_CULL_MODE_NONE;
	case ERHICullMode::Back:  return VK_CULL_MODE_BACK_BIT;
	case ERHICullMode::Front: return VK_CULL_MODE_FRONT_BIT;
	}
	return VK_CULL_MODE_NONE;
}

[[nodiscard]] inline VkFrontFace ToVkFrontFace(ERHIFrontFace Face) noexcept
{
	return Face == ERHIFrontFace::Clockwise ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
}

[[nodiscard]] inline VkAttachmentLoadOp ToVkLoadOp(ERHILoadOp Op) noexcept
{
	switch (Op)
	{
	case ERHILoadOp::Load:     return VK_ATTACHMENT_LOAD_OP_LOAD;
	case ERHILoadOp::Clear:    return VK_ATTACHMENT_LOAD_OP_CLEAR;
	case ERHILoadOp::DontCare: return VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	}
	return VK_ATTACHMENT_LOAD_OP_DONT_CARE;
}

[[nodiscard]] inline VkAttachmentStoreOp ToVkStoreOp(ERHIStoreOp Op) noexcept
{
	return Op == ERHIStoreOp::Store ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
}

[[nodiscard]] inline VkFormat ToVkVertexFormat(ERHIVertexFormat Format) noexcept
{
	switch (Format)
	{
	case ERHIVertexFormat::Float2: return VK_FORMAT_R32G32_SFLOAT;
	case ERHIVertexFormat::Float3: return VK_FORMAT_R32G32B32_SFLOAT;
	case ERHIVertexFormat::Float4: return VK_FORMAT_R32G32B32A32_SFLOAT;
	case ERHIVertexFormat::UInt32: return VK_FORMAT_R32_UINT;
	case ERHIVertexFormat::UNorm16x4: return VK_FORMAT_R16G16B16A16_UNORM;
	case ERHIVertexFormat::SNorm16x2: return VK_FORMAT_R16G16_SNORM;
	case ERHIVertexFormat::UNorm16x2: return VK_FORMAT_R16G16_UNORM;
	case ERHIVertexFormat::Half2: return VK_FORMAT_R16G16_SFLOAT;
	}
	return VK_FORMAT_UNDEFINED;
}

[[nodiscard]] inline std::uint32_t GetVertexFormatSize(ERHIVertexFormat Format) noexcept
{
	switch (Format)
	{
	case ERHIVertexFormat::Float2: return 8;
	case ERHIVertexFormat::Float3: return 12;
	case ERHIVertexFormat::Float4: return 16;
	case ERHIVertexFormat::UInt32: return 4;
	case ERHIVertexFormat::UNorm16x4: return 8;
	case ERHIVertexFormat::SNorm16x2: return 4;
	case ERHIVertexFormat::UNorm16x2: return 4;
	case ERHIVertexFormat::Half2: return 4;
	}
	return 0;
}

// ----------------------------------------------------------------------------------------------

/// @brief One `ERHITextureState` expressed in the Vulkan 1.3 Synchronization2 dialect plus its layout.
struct FVulkanStateMapping
{
	VkPipelineStageFlags2 Stage2       = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
	VkAccessFlags2        Access2      = 0;
	VkImageLayout         Layout       = VK_IMAGE_LAYOUT_UNDEFINED;
};

/// @brief Maps all 8 `ERHITextureState` values. `Undefined` is deliberately a `TOP_OF_PIPE` /
///        zero-access superset, so "discard whatever was there" stays legal.
[[nodiscard]] inline FVulkanStateMapping MapTextureState(ERHITextureState State) noexcept
{
	FVulkanStateMapping Mapping{};
	switch (State)
	{
	case ERHITextureState::Undefined:
		Mapping.Stage2       = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
		Mapping.Access2      = 0;
		Mapping.Layout       = VK_IMAGE_LAYOUT_UNDEFINED;
		break;
	case ERHITextureState::ColorAttachment:
		Mapping.Stage2       = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
		Mapping.Access2      = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
		Mapping.Layout       = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		break;
	case ERHITextureState::DepthStencilAttachment:
		Mapping.Stage2       = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
		Mapping.Access2      = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		Mapping.Layout       = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		break;
	case ERHITextureState::DepthReadOnly:
		// Simultaneously allows early/late depth testing AND shader sampling (decals, soft particles, water).
		Mapping.Stage2       = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT
			| VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT
			| VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT
			| VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT
			| VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		Mapping.Access2      = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT;
		Mapping.Layout       = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
		break;
	case ERHITextureState::ShaderRead:
		// COMPUTE is part of the read stage on purpose: SSAO, volumetrics, bloom and the half-resolution
		// linear-depth pass all SAMPLE `Scene3DDepth` / `ShadowMap` from a dispatch. A mapping that only
		// named the vertex + fragment stages would leave the compute read unordered against the pass
		// that wrote the texture, and on a tile-based GPU that is a real read of stale contents.
		Mapping.Stage2       = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT
			| VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		Mapping.Access2      = VK_ACCESS_2_SHADER_READ_BIT;
		Mapping.Layout       = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		break;
	case ERHITextureState::TransferSrc:
		Mapping.Stage2       = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
		Mapping.Access2      = VK_ACCESS_2_TRANSFER_READ_BIT;
		Mapping.Layout       = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		break;
	case ERHITextureState::TransferDst:
		Mapping.Stage2       = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
		Mapping.Access2      = VK_ACCESS_2_TRANSFER_WRITE_BIT;
		Mapping.Layout       = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		break;
	case ERHITextureState::Present:
		Mapping.Stage2       = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
		Mapping.Access2      = 0;
		Mapping.Layout       = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
		break;
	case ERHITextureState::StorageWrite:
		// A storage image in GENERAL can also be read through the same descriptor.
		Mapping.Stage2       = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT
			| VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		Mapping.Access2      = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
		Mapping.Layout       = VK_IMAGE_LAYOUT_GENERAL;
		break;
	}
	return Mapping;
}

/// @brief One `ERHIBufferState` in the Synchronization2 dialect (buffers have no image layout).
struct FVulkanBufferStateMapping
{
	VkPipelineStageFlags2 Stage2       = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
	VkAccessFlags2        Access2      = 0;
};

/// @brief Maps all 8 `ERHIBufferState` values.
[[nodiscard]] inline FVulkanBufferStateMapping MapBufferState(ERHIBufferState State) noexcept
{
	FVulkanBufferStateMapping Mapping{};
	switch (State)
	{
	case ERHIBufferState::Undefined:
		Mapping.Stage2       = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
		Mapping.Access2      = 0;
		break;
	case ERHIBufferState::TransferDst:
		Mapping.Stage2       = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
		Mapping.Access2      = VK_ACCESS_2_TRANSFER_WRITE_BIT;
		break;
	case ERHIBufferState::TransferSrc:
		Mapping.Stage2       = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
		Mapping.Access2      = VK_ACCESS_2_TRANSFER_READ_BIT;
		break;
	case ERHIBufferState::ShaderRead:
		Mapping.Stage2       = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT
			| VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		Mapping.Access2      = VK_ACCESS_2_SHADER_READ_BIT;
		break;
	case ERHIBufferState::StorageReadWrite:
		Mapping.Stage2       = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT
			| VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		Mapping.Access2      = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
		break;
	case ERHIBufferState::VertexInput:
		Mapping.Stage2       = VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT;
		Mapping.Access2      = VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT;
		break;
	case ERHIBufferState::IndexInput:
		Mapping.Stage2       = VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT;
		Mapping.Access2      = VK_ACCESS_2_INDEX_READ_BIT;
		break;
	case ERHIBufferState::UniformRead:
		Mapping.Stage2       = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT
			| VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		Mapping.Access2      = VK_ACCESS_2_UNIFORM_READ_BIT;
		break;
	case ERHIBufferState::IndirectRead:
		Mapping.Stage2       = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
		Mapping.Access2      = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
		break;
	}
	return Mapping;
}

/// @brief Mask of Synchronization2 pipeline stages legal on a compute-only queue family.
inline constexpr VkPipelineStageFlags2 KComputeOnlyQueueStages =
	VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT
	| VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT
	| VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT
	| VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
	| VK_PIPELINE_STAGE_2_TRANSFER_BIT
	| VK_PIPELINE_STAGE_2_COPY_BIT
	| VK_PIPELINE_STAGE_2_CLEAR_BIT
	| VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT
	| VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;

// The timeline wait carries visibility from the producer queue. A local
// barrier must keep the image layout but cannot name graphics-only accesses
// on a compute family. Mixed scopes (e.g. depth sampling) retain shader reads.
template <typename TMapping>
[[nodiscard]] inline TMapping ScopeForQueue(TMapping Mapping, bool bComputeOnlyQueue) noexcept
{
	if (bComputeOnlyQueue)
	{
		Mapping.Stage2 &= KComputeOnlyQueueStages;
		Mapping.Access2 &= ~(VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT
			| VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
			| VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT);
		if (Mapping.Stage2 == 0)
		{
			// Execution scope only for a layout owned by a graphics access.
			Mapping.Stage2  = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
			Mapping.Access2 = 0;
		}
	}
	return Mapping;
}

/// @brief Dispatch table for dynamic-rendering / synchronization2 functions that differ between
///        Vulkan 1.3 Core, Vulkan 1.1/1.2 KHR extensions, and pure Vulkan 1.1 legacy fallback.
struct FVulkanDynamicFunctions
{
	PFN_vkCmdBeginRendering       CmdBeginRendering       = nullptr;
	PFN_vkCmdEndRendering         CmdEndRendering         = nullptr;
	PFN_vkCmdPipelineBarrier2     CmdPipelineBarrier2     = nullptr;
	PFN_vkQueueSubmit2            QueueSubmit2            = nullptr;
	bool                          bUseDynamicRendering    = false;
	bool                          bUseSync2               = false;
};

[[nodiscard]] inline VkPipelineStageFlags ToLegacyPipelineStages(VkPipelineStageFlags2 Stages2) noexcept
{
	VkPipelineStageFlags Out = 0;
	if ((Stages2 & VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT) != 0)              Out |= VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
	if ((Stages2 & VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT) != 0)            Out |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
	if ((Stages2 & VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT) != 0)             Out |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
	if ((Stages2 & VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT) != 0)            Out |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
	if ((Stages2 & VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT) != 0)          Out |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
	if ((Stages2 & VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT) != 0)     Out |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
	if ((Stages2 & VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT) != 0)      Out |= VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	if ((Stages2 & VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT) != 0)  Out |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	if ((Stages2 & VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT) != 0)           Out |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
	if ((Stages2 & (VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT
		| VK_PIPELINE_STAGE_2_CLEAR_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT)) != 0)
	{
		Out |= VK_PIPELINE_STAGE_TRANSFER_BIT;
	}
	if ((Stages2 & VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT) != 0)           Out |= VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
	if ((Stages2 & VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT) != 0)             Out |= VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
	return (Out != 0) ? Out : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
}

[[nodiscard]] inline VkAccessFlags ToLegacyAccessFlags(VkAccessFlags2 Access2) noexcept
{
	VkAccessFlags Out = 0;
	if ((Access2 & VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT) != 0)          Out |= VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
	if ((Access2 & VK_ACCESS_2_INDEX_READ_BIT) != 0)                     Out |= VK_ACCESS_INDEX_READ_BIT;
	if ((Access2 & VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT) != 0)          Out |= VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT;
	if ((Access2 & VK_ACCESS_2_UNIFORM_READ_BIT) != 0)                   Out |= VK_ACCESS_UNIFORM_READ_BIT;
	if ((Access2 & VK_ACCESS_2_SHADER_READ_BIT) != 0)                    Out |= VK_ACCESS_SHADER_READ_BIT;
	if ((Access2 & VK_ACCESS_2_SHADER_WRITE_BIT) != 0)                   Out |= VK_ACCESS_SHADER_WRITE_BIT;
	if ((Access2 & VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT) != 0)          Out |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
	if ((Access2 & VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT) != 0)         Out |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	if ((Access2 & VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT) != 0)  Out |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
	if ((Access2 & VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT) != 0) Out |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	if ((Access2 & VK_ACCESS_2_TRANSFER_READ_BIT) != 0)                  Out |= VK_ACCESS_TRANSFER_READ_BIT;
	if ((Access2 & VK_ACCESS_2_TRANSFER_WRITE_BIT) != 0)                 Out |= VK_ACCESS_TRANSFER_WRITE_BIT;
	return Out;
}

/// @brief Records one image layout transition with Vulkan 1.3 Synchronization2.
///
/// @param BaseMipLevel / LevelCount The subresource the barrier covers. They default to "every mip"
///        (the right thing for a whole-texture transition), and a mip-chain builder passes EXACTLY one
///        level because mip `i-1` is a transfer source while mip `i` is a transfer destination in the
///        same blit.
inline bool RecordImageBarrier(VkCommandBuffer CommandBuffer, VkImage Image,
	VkImageAspectFlags Aspect, ERHITextureState OldState, ERHITextureState NewState,
	std::uint32_t BaseMipLevel = 0, std::uint32_t LevelCount = VK_REMAINING_MIP_LEVELS,
	std::uint32_t BaseArrayLayer = 0, std::uint32_t LayerCount = VK_REMAINING_ARRAY_LAYERS,
	bool bComputeOnlyQueue = false, const FVulkanDynamicFunctions* DynFns = nullptr,
	VkPipelineStageFlags2 AcquireStage = 0)
{
	if (CommandBuffer == VK_NULL_HANDLE || Image == VK_NULL_HANDLE)
	{
		return false;
	}

	const auto Source      = ScopeForQueue(MapTextureState(OldState), bComputeOnlyQueue);
	const auto Destination = ScopeForQueue(MapTextureState(NewState), bComputeOnlyQueue);
	// Chain the initial layout transition to the WSI semaphore wait. A
	// TOP_OF_PIPE source alone would not intersect a later, narrow wait.
	const VkPipelineStageFlags2 SrcStage2 = Source.Stage2 | AcquireStage;
	const VkPipelineStageFlags2 DstStage2 = Destination.Stage2;

	if (DynFns != nullptr && DynFns->bUseSync2 && DynFns->CmdPipelineBarrier2 != nullptr)
	{
		VkImageMemoryBarrier2 Barrier{};
		Barrier.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
		Barrier.pNext               = nullptr;
		Barrier.srcStageMask        = SrcStage2;
		Barrier.srcAccessMask       = Source.Access2;
		Barrier.dstStageMask        = DstStage2;
		Barrier.dstAccessMask       = Destination.Access2;
		Barrier.oldLayout           = Source.Layout;
		Barrier.newLayout           = Destination.Layout;
		Barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		Barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		Barrier.image               = Image;
		Barrier.subresourceRange    = VkImageSubresourceRange{ Aspect, BaseMipLevel, LevelCount,
			BaseArrayLayer, LayerCount };

		VkDependencyInfo Dependency{};
		Dependency.sType                   = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
		Dependency.pNext                   = nullptr;
		Dependency.dependencyFlags         = 0;
		Dependency.imageMemoryBarrierCount = 1;
		Dependency.pImageMemoryBarriers    = &Barrier;
		DynFns->CmdPipelineBarrier2(CommandBuffer, &Dependency);
		return true;
	}

	// Vulkan 1.0 / 1.1 legacy barrier path (universal across all Android/iOS/Desktop drivers).
	VkImageMemoryBarrier Legacy{};
	Legacy.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	Legacy.pNext               = nullptr;
	Legacy.srcAccessMask       = ToLegacyAccessFlags(Source.Access2);
	Legacy.dstAccessMask       = ToLegacyAccessFlags(Destination.Access2);
	Legacy.oldLayout           = Source.Layout;
	Legacy.newLayout           = Destination.Layout;
	Legacy.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	Legacy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	Legacy.image               = Image;
	Legacy.subresourceRange    = VkImageSubresourceRange{ Aspect, BaseMipLevel, LevelCount,
		BaseArrayLayer, LayerCount };

	vkCmdPipelineBarrier(CommandBuffer,
		ToLegacyPipelineStages(SrcStage2),
		ToLegacyPipelineStages(DstStage2),
		0, 0, nullptr, 0, nullptr, 1, &Legacy);
	return true;
}

/// @brief Records the WHOLE mip chain generation for one image (both tiers).
///
/// Shared by `IRHICommandList::GenerateMipmaps` (recorded into a frame / pass list) and
/// `IRHI::GenerateTextureMipmaps` (a one-shot upload-thread list), so the two can never drift into two
/// subtly different barrier sequences.
///
/// @param MipLevels  `0` / `1` means "no chain": one `CurrentState -> FinalState` transition per call.
/// @note Every barrier names exactly one mip level (`LevelCount == 1`): mip `i-1` is
///       `TRANSFER_SRC_OPTIMAL` while mip `i` is `TRANSFER_DST_OPTIMAL` in the same blit, so a barrier
///       covering both at once would be a layout mismatch.
inline bool RecordMipmapChain(VkCommandBuffer CommandBuffer, VkImage Image,
	VkImageAspectFlags Aspect, std::uint32_t Width, std::uint32_t Height, std::uint32_t MipLevels,
	ERHITextureState CurrentState, ERHITextureState FinalState,
	const FVulkanDynamicFunctions* DynFns = nullptr)
{
	if (CommandBuffer == VK_NULL_HANDLE || Image == VK_NULL_HANDLE || Width == 0 || Height == 0)
	{
		return false;
	}

	const std::uint32_t Levels = (MipLevels == 0) ? 1u : MipLevels;
	if (Levels <= 1)
	{
		if (CurrentState != FinalState)
		{
			(void)RecordImageBarrier(CommandBuffer, Image, Aspect, CurrentState, FinalState,
				0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS, false, DynFns);
		}
		return true;
	}

	// Entry: mip 0 keeps its contents (they are the SOURCE of the chain), mips 1..N-1 have never been
	// written, so "discard whatever was there" is their correct source state.
	if (CurrentState != ERHITextureState::TransferDst)
	{
		(void)RecordImageBarrier(CommandBuffer, Image, Aspect, CurrentState,
			ERHITextureState::TransferDst, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS, false, DynFns);
	}
	for (std::uint32_t Mip = 1; Mip < Levels; ++Mip)
	{
		(void)RecordImageBarrier(CommandBuffer, Image, Aspect, ERHITextureState::Undefined,
			ERHITextureState::TransferDst, Mip, 1, 0, VK_REMAINING_ARRAY_LAYERS, false, DynFns);
	}

	for (std::uint32_t Mip = 1; Mip < Levels; ++Mip)
	{
		const std::uint32_t SourceWidth  = (std::max)(1u, Width >> (Mip - 1u));
		const std::uint32_t SourceHeight = (std::max)(1u, Height >> (Mip - 1u));
		const std::uint32_t DestWidth    = (std::max)(1u, Width >> Mip);
		const std::uint32_t DestHeight   = (std::max)(1u, Height >> Mip);

		(void)RecordImageBarrier(CommandBuffer, Image, Aspect, ERHITextureState::TransferDst,
			ERHITextureState::TransferSrc, Mip - 1u, 1, 0, VK_REMAINING_ARRAY_LAYERS, false, DynFns);

		VkImageBlit Blit{};
		Blit.srcSubresource = VkImageSubresourceLayers{ Aspect, Mip - 1u, 0, 1 };
		Blit.srcOffsets[0]  = VkOffset3D{ 0, 0, 0 };
		Blit.srcOffsets[1]  = VkOffset3D{ static_cast<std::int32_t>(SourceWidth),
			static_cast<std::int32_t>(SourceHeight), 1 };
		Blit.dstSubresource = VkImageSubresourceLayers{ Aspect, Mip, 0, 1 };
		Blit.dstOffsets[0]  = VkOffset3D{ 0, 0, 0 };
		Blit.dstOffsets[1]  = VkOffset3D{ static_cast<std::int32_t>(DestWidth),
			static_cast<std::int32_t>(DestHeight), 1 };
		vkCmdBlitImage(CommandBuffer, Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, Image,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Blit, VK_FILTER_LINEAR);

		// mip i-1 is finished: nothing will read it as a transfer source again.
		(void)RecordImageBarrier(CommandBuffer, Image, Aspect, ERHITextureState::TransferSrc, FinalState,
			Mip - 1u, 1, 0, VK_REMAINING_ARRAY_LAYERS, false, DynFns);
	}

	// The last level was only ever a destination, and no source read follows it.
	(void)RecordImageBarrier(CommandBuffer, Image, Aspect, ERHITextureState::TransferDst, FinalState,
		Levels - 1u, 1, 0, VK_REMAINING_ARRAY_LAYERS, false, DynFns);
	return true;
}

/// @brief Records a full-mip-0 blit from `Source` into `Destination` (different extents are scaled).
///
/// The caller owns both layouts (`TransferSrc` on the source, `TransferDst` on the destination): this
/// helper records the blit and nothing else, so it composes with an explicit transition sequence the
/// upper layer already derived.
inline bool RecordTextureBlit(VkCommandBuffer CommandBuffer, VkImage Source, VkImageAspectFlags SourceAspect,
	std::uint32_t SourceWidth, std::uint32_t SourceHeight, VkImage Destination,
	VkImageAspectFlags DestinationAspect, std::uint32_t DestinationWidth, std::uint32_t DestinationHeight,
	bool bLinearFilter)
{
	if (CommandBuffer == VK_NULL_HANDLE || Source == VK_NULL_HANDLE || Destination == VK_NULL_HANDLE
		|| SourceWidth == 0 || SourceHeight == 0 || DestinationWidth == 0 || DestinationHeight == 0)
	{
		return false;
	}

	VkImageBlit Blit{};
	Blit.srcSubresource = VkImageSubresourceLayers{ SourceAspect, 0, 0, 1 };
	Blit.srcOffsets[0]  = VkOffset3D{ 0, 0, 0 };
	Blit.srcOffsets[1]  = VkOffset3D{ static_cast<std::int32_t>(SourceWidth),
		static_cast<std::int32_t>(SourceHeight), 1 };
	Blit.dstSubresource = VkImageSubresourceLayers{ DestinationAspect, 0, 0, 1 };
	Blit.dstOffsets[0]  = VkOffset3D{ 0, 0, 0 };
	Blit.dstOffsets[1]  = VkOffset3D{ static_cast<std::int32_t>(DestinationWidth),
		static_cast<std::int32_t>(DestinationHeight), 1 };
	vkCmdBlitImage(CommandBuffer, Source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, Destination,
		VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Blit,
		bLinearFilter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
	return true;
}

/// @brief Records one BUFFER stage/access dependency (Synchronization2 or Vulkan 1.1 legacy fallback).
inline bool RecordBufferBarrier(VkCommandBuffer CommandBuffer, VkBuffer Buffer,
	ERHIBufferState OldState, ERHIBufferState NewState, bool bComputeOnlyQueue = false,
	const FVulkanDynamicFunctions* DynFns = nullptr)
{
	if (CommandBuffer == VK_NULL_HANDLE || Buffer == VK_NULL_HANDLE)
	{
		return false;
	}

	const auto Source      = ScopeForQueue(MapBufferState(OldState), bComputeOnlyQueue);
	const auto Destination = ScopeForQueue(MapBufferState(NewState), bComputeOnlyQueue);
	const VkPipelineStageFlags2 SrcStage2 = Source.Stage2;
	const VkPipelineStageFlags2 DstStage2 = Destination.Stage2;

	if (DynFns != nullptr && DynFns->bUseSync2 && DynFns->CmdPipelineBarrier2 != nullptr)
	{
		VkBufferMemoryBarrier2 Barrier{};
		Barrier.sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
		Barrier.pNext               = nullptr;
		Barrier.srcStageMask        = SrcStage2;
		Barrier.srcAccessMask       = Source.Access2;
		Barrier.dstStageMask        = DstStage2;
		Barrier.dstAccessMask       = Destination.Access2;
		Barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		Barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		Barrier.buffer              = Buffer;
		Barrier.offset              = 0;
		Barrier.size                = VK_WHOLE_SIZE;

		VkDependencyInfo Dependency{};
		Dependency.sType                    = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
		Dependency.pNext                    = nullptr;
		Dependency.dependencyFlags          = 0;
		Dependency.bufferMemoryBarrierCount = 1;
		Dependency.pBufferMemoryBarriers    = &Barrier;
		DynFns->CmdPipelineBarrier2(CommandBuffer, &Dependency);
		return true;
	}

	VkBufferMemoryBarrier Legacy{};
	Legacy.sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
	Legacy.pNext               = nullptr;
	Legacy.srcAccessMask       = ToLegacyAccessFlags(Source.Access2);
	Legacy.dstAccessMask       = ToLegacyAccessFlags(Destination.Access2);
	Legacy.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	Legacy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	Legacy.buffer              = Buffer;
	Legacy.offset              = 0;
	Legacy.size                = VK_WHOLE_SIZE;

	vkCmdPipelineBarrier(CommandBuffer,
		ToLegacyPipelineStages(SrcStage2),
		ToLegacyPipelineStages(DstStage2),
		0, 0, nullptr, 1, &Legacy, 0, nullptr);
	return true;
}

/// @brief Records a global execution + memory barrier for intra-frame aliased VMA heap reuse.
///        Flushes and invalidates prior writes across all valid stages on this queue before the
///        new placed resource accesses overlapping memory bytes.
inline bool RecordMemoryAliasingBarrier(VkCommandBuffer CommandBuffer, bool bComputeOnlyQueue = false,
	const FVulkanDynamicFunctions* DynFns = nullptr)
{
	if (CommandBuffer == VK_NULL_HANDLE)
	{
		return false;
	}

	const VkPipelineStageFlags2 Stage2 = bComputeOnlyQueue
		? (VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT
			| VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT)
		: VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
	const VkAccessFlags2 SrcAccess2 = VK_ACCESS_2_MEMORY_WRITE_BIT;
	const VkAccessFlags2 DstAccess2 = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;

	if (DynFns != nullptr && DynFns->bUseSync2 && DynFns->CmdPipelineBarrier2 != nullptr)
	{
		VkMemoryBarrier2 Barrier{};
		Barrier.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
		Barrier.pNext         = nullptr;
		Barrier.srcStageMask  = Stage2;
		Barrier.srcAccessMask = SrcAccess2;
		Barrier.dstStageMask  = Stage2;
		Barrier.dstAccessMask = DstAccess2;

		VkDependencyInfo Dependency{};
		Dependency.sType              = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
		Dependency.pNext              = nullptr;
		Dependency.dependencyFlags    = 0;
		Dependency.memoryBarrierCount = 1;
		Dependency.pMemoryBarriers    = &Barrier;
		DynFns->CmdPipelineBarrier2(CommandBuffer, &Dependency);
		return true;
	}

	VkMemoryBarrier Legacy{};
	Legacy.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	Legacy.pNext         = nullptr;
	Legacy.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
	Legacy.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;

	const VkPipelineStageFlags LegacyStage = ToLegacyPipelineStages(Stage2);
	vkCmdPipelineBarrier(CommandBuffer, LegacyStage, LegacyStage, 0, 1, &Legacy, 0, nullptr, 0, nullptr);
	return true;
}

} // namespace Maho::RHI
