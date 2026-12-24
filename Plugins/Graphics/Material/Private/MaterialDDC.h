// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Two-level content-addressed SPIR-V DDC (in-memory + optional VFS `/Saved/MaterialDDC`).
#pragma once

#include <Material/MaterialShaderABI.h>

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace Maho
{
class FServiceRegistry;
}

namespace Maho::MaterialDetail
{

struct FMaterialDdcHeader
{
	std::uint32_t Magic                = 0x5650534Du; ///< "MSPV"
	std::uint32_t Version              = 2u;
	std::uint32_t CoordinateConvention = KMaterialCoordinateConvention;
	std::uint32_t CompilerVersion      = KMaterialCompilerVersion;
	std::uint32_t WordCount            = 0;
	std::uint32_t Checksum             = 0; ///< FNV-1a 32 over SPIR-V words
	std::uint32_t Reserved[2]          = {};
};

static_assert(sizeof(FMaterialDdcHeader) == 32, "FMaterialDdcHeader must be 32 bytes");

struct FMaterialDdcCounters
{
	std::uint64_t Hits         = 0;
	std::uint64_t Misses       = 0;
	std::uint64_t DiskWrites   = 0;
	std::uint64_t InvalidBlobs = 0;
};

struct FMaterialHash128KeyHash
{
	[[nodiscard]] std::size_t operator()(const FMaterialHash128& Key) const noexcept
	{
		const std::uint64_t Mixed = (Key.High * 0x9E3779B97F4A7C15ull)
			^ (Key.Low + 0x7F4A7C159E3779B9ull + (Key.High << 6u) + (Key.High >> 2u));
		return static_cast<std::size_t>(Mixed ^ (Mixed >> 32u));
	}
};

class FMaterialDdc
{
public:
	void Initialize(const FServiceRegistry* InServices, std::string InDirectory);
	std::size_t ClearMemory();
	void        Reset();

	[[nodiscard]] bool Load(const FMaterialHash128& Key, std::vector<std::uint32_t>& OutSpirv);
	void               Store(const FMaterialHash128& Key, std::span<const std::uint32_t> Spirv);

	[[nodiscard]] FMaterialDdcCounters GetCounters() const;
	[[nodiscard]] std::size_t          GetMemoryEntryCount() const;

private:
	[[nodiscard]] std::string MakeVirtualPath(const FMaterialHash128& Key) const;

	mutable std::mutex                                                                Lock;
	std::unordered_map<FMaterialHash128, std::vector<std::uint32_t>, FMaterialHash128KeyHash> Memory;
	const FServiceRegistry*                                                           Services  = nullptr;
	std::string                                                                       Directory = "/Saved/MaterialDDC";
	FMaterialDdcCounters                                                              Counters{};
};

} // namespace Maho::MaterialDetail
