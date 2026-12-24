// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Reflection registration and JSON / Binary (MARC) serialization for `FMaterialAsset` and
///        `FMaterialInstanceAsset` via `IReflectRegistry` and `IArchiveService`.
#pragma once

#include <Material/MaterialIR.h>
#include <Material/MaterialPsoCache.h>
#include <Material/MaterialTypes.h>

#include <cstddef>
#include <span>
#include <vector>

namespace Maho
{
class FServiceRegistry;
}

namespace Maho::MaterialDetail
{

class FMaterialCodec
{
public:
	/// @brief Registers Material IR types with `IReflectRegistry` (no-op if Reflect is not installed).
	bool RegisterReflectionTypes(const FServiceRegistry& Services);

	/// @brief Unregisters every type registered by this codec (called during module shutdown/rollback).
	void UnregisterReflectionTypes(const FServiceRegistry& Services) noexcept;

	[[nodiscard]] bool SerializeMaterial(const FServiceRegistry& Services, const FMaterialAsset& Asset,
		EMaterialCodecFormat Format, std::vector<std::byte>& OutBytes) const;
	[[nodiscard]] bool DeserializeMaterial(const FServiceRegistry& Services, FMaterialAsset& OutAsset,
		EMaterialCodecFormat Format, std::span<const std::byte> Bytes) const;

	[[nodiscard]] bool SerializeInstance(const FServiceRegistry& Services,
		const FMaterialInstanceAsset& Asset, EMaterialCodecFormat Format,
		std::vector<std::byte>& OutBytes) const;
	[[nodiscard]] bool DeserializeInstance(const FServiceRegistry& Services,
		FMaterialInstanceAsset& OutAsset, EMaterialCodecFormat Format,
		std::span<const std::byte> Bytes) const;

	[[nodiscard]] bool SerializePsoCollection(const FServiceRegistry& Services,
		const FMaterialPsoCollection& Collection, EMaterialCodecFormat Format,
		std::vector<std::byte>& OutBytes) const;
	[[nodiscard]] bool DeserializePsoCollection(const FServiceRegistry& Services,
		FMaterialPsoCollection& OutCollection, EMaterialCodecFormat Format,
		std::span<const std::byte> Bytes) const;

private:
	std::vector<const void*> RegisteredTypeIds;
};

} // namespace Maho::MaterialDetail
