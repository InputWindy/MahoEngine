// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Implementation of the two-level SPIR-V DDC (memory + VFS lease).

#include "MaterialDDC.h"

#include <VFS/IVFS.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace Maho::MaterialDetail
{

namespace
{

[[nodiscard]] std::uint32_t Checksum32(std::span<const std::uint32_t> Words) noexcept
{
	std::uint32_t Hash = 2166136261u;
	for (const std::uint32_t Word : Words)
	{
		Hash ^= Word & 0xFFu;
		Hash *= 16777619u;
		Hash ^= (Word >> 8u) & 0xFFu;
		Hash *= 16777619u;
		Hash ^= (Word >> 16u) & 0xFFu;
		Hash *= 16777619u;
		Hash ^= (Word >> 24u) & 0xFFu;
		Hash *= 16777619u;
	}
	return Hash;
}

} // namespace

void FMaterialDdc::Initialize(const FServiceRegistry* InServices, std::string InDirectory)
{
	const std::lock_guard Guard(Lock);
	Services  = InServices;
	Directory = InDirectory.empty() ? std::string("/Saved/MaterialDDC") : std::move(InDirectory);
}

std::size_t FMaterialDdc::ClearMemory()
{
	const std::lock_guard Guard(Lock);
	const std::size_t     Dropped = Memory.size();
	Memory.clear();
	return Dropped;
}

void FMaterialDdc::Reset()
{
	const std::lock_guard Guard(Lock);
	Memory.clear();
	Services = nullptr;
	Counters = FMaterialDdcCounters{};
}

std::string FMaterialDdc::MakeVirtualPath(const FMaterialHash128& Key) const
{
	return Directory + "/" + Key.ToHexString() + ".mspirv";
}

bool FMaterialDdc::Load(const FMaterialHash128& Key, std::vector<std::uint32_t>& OutSpirv)
{
	OutSpirv.clear();

	const FServiceRegistry* LocalServices = nullptr;
	std::string             VirtualPath;
	{
		const std::lock_guard Guard(Lock);
		const auto            It = Memory.find(Key);
		if (It != Memory.end() && !It->second.empty())
		{
			OutSpirv = It->second;
			++Counters.Hits;
			return true;
		}
		LocalServices = Services;
		if (LocalServices != nullptr)
		{
			VirtualPath = MakeVirtualPath(Key);
		}
	}

	if (LocalServices != nullptr)
	{
		if (auto Vfs = GetVFS(*LocalServices))
		{
			std::vector<std::byte> Bytes;
			if (Vfs->ReadFile(VirtualPath, Bytes) && Bytes.size() > sizeof(FMaterialDdcHeader))
			{
				FMaterialDdcHeader Header{};
				std::memcpy(&Header, Bytes.data(), sizeof(Header));
				const std::size_t PayloadBytes  = Bytes.size() - sizeof(FMaterialDdcHeader);
				const std::size_t ExpectedBytes = static_cast<std::size_t>(Header.WordCount) * sizeof(std::uint32_t);
				const bool        bSane         = Header.Magic == 0x5650534Du
					&& Header.Version == 3u && Header.Key == Key
					&& Header.CoordinateConvention == KMaterialCoordinateConvention
					&& Header.CompilerVersion == KMaterialCompilerVersion
					&& Header.WordCount >= 5u
					&& PayloadBytes % sizeof(std::uint32_t) == 0u
					&& PayloadBytes / sizeof(std::uint32_t) == Header.WordCount;

				if (bSane)
				{
					std::vector<std::uint32_t> Words(Header.WordCount);
					std::memcpy(Words.data(), Bytes.data() + sizeof(FMaterialDdcHeader), ExpectedBytes);
					if (Words.front() == 0x07230203u && Checksum32(Words) == Header.Checksum)
					{
						const std::lock_guard Guard(Lock);
						Memory[Key] = Words;
						OutSpirv    = std::move(Words);
						++Counters.Hits;
						return true;
					}
				}

				const std::lock_guard Guard(Lock);
				++Counters.InvalidBlobs;
			}
		}
	}

	const std::lock_guard Guard(Lock);
	++Counters.Misses;
	return false;
}

void FMaterialDdc::Store(const FMaterialHash128& Key, std::span<const std::uint32_t> Spirv)
{
	if (Spirv.size() < 5u || Spirv.front() != 0x07230203u)
	{
		return;
	}

	const FServiceRegistry* LocalServices = nullptr;
	std::string             VirtualPath;
	{
		const std::lock_guard Guard(Lock);
		Memory[Key]   = std::vector<std::uint32_t>(Spirv.begin(), Spirv.end());
		LocalServices = Services;
		if (LocalServices != nullptr)
		{
			VirtualPath = MakeVirtualPath(Key);
		}
	}

	if (LocalServices == nullptr)
	{
		return;
	}

	if (auto Vfs = GetVFS(*LocalServices))
	{
		FMaterialDdcHeader Header{};
		Header.Key       = Key;
		Header.WordCount = static_cast<std::uint32_t>(Spirv.size());
		Header.Checksum  = Checksum32(Spirv);

		std::vector<std::byte> Bytes(sizeof(Header) + Spirv.size() * sizeof(std::uint32_t));
		std::memcpy(Bytes.data(), &Header, sizeof(Header));
		std::memcpy(Bytes.data() + sizeof(Header), Spirv.data(), Spirv.size() * sizeof(std::uint32_t));

		if (Vfs->WriteFile(VirtualPath, std::span<const std::byte>(Bytes)))
		{
			const std::lock_guard Guard(Lock);
			++Counters.DiskWrites;
		}
	}
}

FMaterialDdcCounters FMaterialDdc::GetCounters() const
{
	const std::lock_guard Guard(Lock);
	return Counters;
}

std::size_t FMaterialDdc::GetMemoryEntryCount() const
{
	const std::lock_guard Guard(Lock);
	return Memory.size();
}

} // namespace Maho::MaterialDetail
