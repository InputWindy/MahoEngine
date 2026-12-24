// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Zero-dependency standards-compliant RGBA8 PNG writer (uncompressed zlib stored blocks + CRC32 + Adler32)
///        and pixel health analyzer for `MahoInspect` render-target diagnostics.
#pragma once

#include <Inspect/InspectTypes.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <vector>

namespace Maho::InspectDetail
{

[[nodiscard]] inline std::uint32_t ComputeCrc32(const std::uint8_t* Data, std::size_t Len) noexcept
{
	std::uint32_t Crc = 0xFFFFFFFFu;
	for (std::size_t I = 0; I < Len; ++I)
	{
		Crc ^= Data[I];
		for (int Bit = 0; Bit < 8; ++Bit)
		{
			Crc = (Crc & 1u) ? ((Crc >> 1u) ^ 0xEDB88320u) : (Crc >> 1u);
		}
	}
	return ~Crc;
}

inline void AppendBe32(std::vector<std::uint8_t>& Out, std::uint32_t V)
{
	Out.push_back(static_cast<std::uint8_t>((V >> 24u) & 0xFFu));
	Out.push_back(static_cast<std::uint8_t>((V >> 16u) & 0xFFu));
	Out.push_back(static_cast<std::uint8_t>((V >> 8u) & 0xFFu));
	Out.push_back(static_cast<std::uint8_t>(V & 0xFFu));
}

inline void AppendPngChunk(std::vector<std::uint8_t>& Out, const char Type[4],
	const std::uint8_t* Payload, std::size_t PayloadLen)
{
	AppendBe32(Out, static_cast<std::uint32_t>(PayloadLen));
	const std::size_t TypeStart = Out.size();
	Out.push_back(static_cast<std::uint8_t>(Type[0]));
	Out.push_back(static_cast<std::uint8_t>(Type[1]));
	Out.push_back(static_cast<std::uint8_t>(Type[2]));
	Out.push_back(static_cast<std::uint8_t>(Type[3]));
	if (PayloadLen > 0u)
	{
		Out.insert(Out.end(), Payload, Payload + PayloadLen);
	}
	const std::uint32_t Crc = ComputeCrc32(Out.data() + TypeStart, 4u + PayloadLen);
	AppendBe32(Out, Crc);
}

[[nodiscard]] inline bool WriteRgba8PngAndAnalyze(std::uint32_t Width, std::uint32_t Height,
	const std::byte* Rgba8Pixels, std::size_t ByteCount,
	const std::filesystem::path& OutputPngPath,
	FInspectPixelHealth& OutHealth)
{
	OutHealth = FInspectPixelHealth{};
	if (Width == 0u || Height == 0u || Rgba8Pixels == nullptr)
	{
		return false;
	}
	const std::uint64_t PixelCount = static_cast<std::uint64_t>(Width) * static_cast<std::uint64_t>(Height);
	const std::uint64_t NeededBytes = PixelCount * 4ull;
	if (ByteCount < NeededBytes)
	{
		return false;
	}

	const auto* Bytes = reinterpret_cast<const std::uint8_t*>(Rgba8Pixels);
	double SumR = 0.0, SumG = 0.0, SumB = 0.0, SumA = 0.0;
	std::uint8_t MinLuma = 255u;
	std::uint8_t MaxLuma = 0u;
	std::uint64_t ZeroPixels = 0u;
	const std::uint8_t FirstR = Bytes[0], FirstG = Bytes[1], FirstB = Bytes[2], FirstA = Bytes[3];
	bool bUniform = true;

	for (std::uint64_t I = 0; I < PixelCount; ++I)
	{
		const std::uint8_t R = Bytes[I * 4u + 0u];
		const std::uint8_t G = Bytes[I * 4u + 1u];
		const std::uint8_t B = Bytes[I * 4u + 2u];
		const std::uint8_t A = Bytes[I * 4u + 3u];
		SumR += R;
		SumG += G;
		SumB += B;
		SumA += A;
		const std::uint8_t Luma = static_cast<std::uint8_t>((77u * R + 150u * G + 29u * B) >> 8u);
		if (Luma < MinLuma) { MinLuma = Luma; }
		if (Luma > MaxLuma) { MaxLuma = Luma; }
		if (R == 0u && G == 0u && B == 0u) { ++ZeroPixels; }
		if (bUniform && (R != FirstR || G != FirstG || B != FirstB || A != FirstA))
		{
			bUniform = false;
		}
	}

	OutHealth.Width          = Width;
	OutHealth.Height         = Height;
	OutHealth.MeanR          = SumR / static_cast<double>(PixelCount);
	OutHealth.MeanG          = SumG / static_cast<double>(PixelCount);
	OutHealth.MeanB          = SumB / static_cast<double>(PixelCount);
	OutHealth.MeanA          = SumA / static_cast<double>(PixelCount);
	OutHealth.MinLuma        = MinLuma;
	OutHealth.MaxLuma        = MaxLuma;
	OutHealth.ZeroPixelCount = ZeroPixels;
	OutHealth.bIsAllBlack    = (ZeroPixels == PixelCount);
	OutHealth.bIsUniform     = bUniform;

	if (OutputPngPath.empty())
	{
		return true;
	}

	// Build raw PNG scanlines (filter byte 0 + RGBA bytes per row).
	const std::size_t RowBytes = static_cast<std::size_t>(Width) * 4u;
	std::vector<std::uint8_t> Raw;
	Raw.reserve(static_cast<std::size_t>(Height) * (1u + RowBytes));
	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		Raw.push_back(0u); // Filter type 0 (None)
		const std::uint8_t* RowPtr = Bytes + static_cast<std::size_t>(Y) * RowBytes;
		Raw.insert(Raw.end(), RowPtr, RowPtr + RowBytes);
	}

	// Wrap Raw in a valid RFC-1950 zlib stream using uncompressed DEFLATE stored blocks (max 65535 bytes/block).
	std::vector<std::uint8_t> Zlib;
	Zlib.reserve(Raw.size() + (Raw.size() / 65535u + 2u) * 5u + 6u);
	Zlib.push_back(0x78u); // CMF: DEFLATE, 32K window
	Zlib.push_back(0x01u); // FLG: FCHECK valid, no dict, fastest

	std::uint32_t AdlerA = 1u;
	std::uint32_t AdlerB = 0u;
	for (const std::uint8_t V : Raw)
	{
		AdlerA = (AdlerA + V) % 65521u;
		AdlerB = (AdlerB + AdlerA) % 65521u;
	}

	std::size_t Offset = 0u;
	while (Offset < Raw.size())
	{
		const std::size_t ChunkLen = std::min<std::size_t>(65535u, Raw.size() - Offset);
		const bool bFinal = (Offset + ChunkLen >= Raw.size());
		Zlib.push_back(bFinal ? 0x01u : 0x00u);
		const std::uint16_t Len16  = static_cast<std::uint16_t>(ChunkLen);
		const std::uint16_t NLen16 = static_cast<std::uint16_t>(~Len16);
		Zlib.push_back(static_cast<std::uint8_t>(Len16 & 0xFFu));
		Zlib.push_back(static_cast<std::uint8_t>((Len16 >> 8u) & 0xFFu));
		Zlib.push_back(static_cast<std::uint8_t>(NLen16 & 0xFFu));
		Zlib.push_back(static_cast<std::uint8_t>((NLen16 >> 8u) & 0xFFu));
		Zlib.insert(Zlib.end(), Raw.data() + Offset, Raw.data() + Offset + ChunkLen);
		Offset += ChunkLen;
	}
	AppendBe32(Zlib, (AdlerB << 16u) | AdlerA);

	std::vector<std::uint8_t> Png;
	Png.reserve(64u + Zlib.size());
	static constexpr std::uint8_t KSignature[8] = { 137u, 80u, 78u, 71u, 13u, 10u, 26u, 10u };
	Png.insert(Png.end(), KSignature, KSignature + 8u);

	std::vector<std::uint8_t> Ihdr;
	Ihdr.reserve(13u);
	AppendBe32(Ihdr, Width);
	AppendBe32(Ihdr, Height);
	Ihdr.push_back(8u); // Bit depth 8
	Ihdr.push_back(6u); // Color type 6 (Truecolor with alpha)
	Ihdr.push_back(0u); // Compression method
	Ihdr.push_back(0u); // Filter method
	Ihdr.push_back(0u); // Interlace method
	AppendPngChunk(Png, "IHDR", Ihdr.data(), Ihdr.size());
	AppendPngChunk(Png, "IDAT", Zlib.data(), Zlib.size());
	AppendPngChunk(Png, "IEND", nullptr, 0u);

	std::error_code Ec;
	if (OutputPngPath.has_parent_path())
	{
		std::filesystem::create_directories(OutputPngPath.parent_path(), Ec);
	}
	std::ofstream File(OutputPngPath, std::ios::binary | std::ios::trunc);
	if (!File)
	{
		return false;
	}
	File.write(reinterpret_cast<const char*>(Png.data()), static_cast<std::streamsize>(Png.size()));
	if (!File.good())
	{
		return false;
	}
	OutHealth.SavedPngPath = OutputPngPath.generic_string();
	return true;
}

} // namespace Maho::InspectDetail
