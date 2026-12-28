// Adapted from Maho2 RHI (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once
#include <RHI/IRHI.h>
#include <bit>
#include <initializer_list>

namespace Maho::RHI
{
// One tightly packed transfer format table for resource producers, budget
// admission and RHI copies. Zero signals unsupported or unrepresentable.
// No driver calls or hidden temporary resources.
[[nodiscard]] constexpr std::uint32_t GetFormatBytesPerPixel(ERHIFormat Format) noexcept
{
	switch (Format)
	{
	case ERHIFormat::R8G8B8A8_UNorm:
	case ERHIFormat::R8G8B8A8_SRGB:
	case ERHIFormat::B8G8R8A8_UNorm:
	case ERHIFormat::B8G8R8A8_SRGB:
		return 4;
	case ERHIFormat::R16G16B16A16_SFloat:
		return 8;
	case ERHIFormat::R8_UNorm:
		return 1;
	case ERHIFormat::R16_SFloat:
		return 2;
	case ERHIFormat::R32_SFloat:
		return 4;
	case ERHIFormat::R16G16_SFloat:
		return 4;
	case ERHIFormat::R32_UInt:
		return 4; // VT page table entry / packed index
	case ERHIFormat::R32G32_UInt:
		return 8; // visibility buffer {InstanceId, PackedTri}
	case ERHIFormat::D32_SFloat:
	case ERHIFormat::D24_UNorm_S8_UInt:
	case ERHIFormat::Unknown:
	default: // Compressed formats use GetFormatBlockBytes, never plain pixels.
		return 0;
	}
}

[[nodiscard]] constexpr bool IsBCCompressedFormat(ERHIFormat Format) noexcept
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

[[nodiscard]] constexpr bool IsETC2CompressedFormat(ERHIFormat Format) noexcept
{
	return Format == ERHIFormat::ETC2_R8G8B8A8_UNorm || Format == ERHIFormat::ETC2_R8G8B8A8_SRGB;
}

[[nodiscard]] constexpr bool IsASTCCompressedFormat(ERHIFormat Format) noexcept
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
[[nodiscard]] constexpr bool IsBlockCompressedFormat(ERHIFormat Format) noexcept
{
	return IsBCCompressedFormat(Format) || IsETC2CompressedFormat(Format) || IsASTCCompressedFormat(Format);
}

/// @brief Bytes of ONE texel block (`8` for BC1, `16` for BC5/BC7/ETC2-RGBA/ASTC, `0` for uncompressed).
[[nodiscard]] constexpr std::uint32_t GetFormatBlockBytes(ERHIFormat Format) noexcept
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
[[nodiscard]] constexpr std::uint32_t GetFormatBlockEdge(ERHIFormat Format) noexcept
{
	if (Format == ERHIFormat::ASTC_6x6_UNorm || Format == ERHIFormat::ASTC_6x6_SRGB)
	{
		return 6u;
	}
	return IsBlockCompressedFormat(Format) ? 4u : 1u;
}

/// @brief Bytes of ONE tightly packed row of `WidthTexels` texels of `Format`.
[[nodiscard]] constexpr std::uint64_t GetFormatRowBytes(ERHIFormat Format,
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
[[nodiscard]] constexpr std::uint64_t GetFormatLinearSize(ERHIFormat Format, std::uint32_t Width,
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
	auto Bytes = RowBytes;
	for (const auto Factor : {Rows, std::uint64_t{Depth}, std::uint64_t{LayerCount}})
	{
		if (Bytes > UINT64_MAX / Factor) return 0;
		Bytes *= Factor;
	}
	return Bytes;
}

// Complete, tightly packed 2D color mip chain. Excludes sparse/heap
// alignment and allocator overhead. Depth has a separate copy contract.
[[nodiscard]] constexpr std::uint64_t Texture2DPayloadBytes(const FRHITextureDesc& Desc) noexcept
{
	if (Desc.Dimension != ERHITextureDimension::Texture2D || Desc.ArrayLayers != 1
		|| Desc.Depth != 1 || Desc.SampleCount != ERHISampleCount::Count1
		|| !Desc.Width || !Desc.Height || !Desc.MipLevels
		|| Desc.MipLevels > static_cast<unsigned>(std::bit_width(Desc.Width | Desc.Height))) return 0;
	std::uint64_t Total = 0;
	auto Width = Desc.Width, Height = Desc.Height;
	for (unsigned Level = 0; Level < Desc.MipLevels; ++Level)
	{
		const auto Bytes = GetFormatLinearSize(Desc.Format, Width, Height, 1, 1);
		if (!Bytes || Total > UINT64_MAX - Bytes) return 0;
		Total += Bytes;
		if (Width > 1) Width >>= 1;
		if (Height > 1) Height >>= 1;
	}
	return Total;
}
} // namespace Maho::RHI
