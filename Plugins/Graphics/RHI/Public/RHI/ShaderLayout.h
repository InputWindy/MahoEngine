// Adapted from Maho2 RHI (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <cstdint>

namespace Maho
{

/// Logical slots are zero-based in each resource class. A count describes the
/// range [0, count), including any holes left by a shader variant.
inline constexpr std::uint32_t KMaxUniformBindings        = 4;
inline constexpr std::uint32_t KMaxSampledTextureBindings = 16;
inline constexpr std::uint32_t KMaxStorageBufferBindings  = 8;
inline constexpr std::uint32_t KMaxStorageImageBindings   = 4;

/// Shared by graphics and compute. Only the packed constant range is copied
/// to the GPU. All handles stay on the CPU.
struct FShaderLayout
{
	std::uint32_t PushConstantBytes          = 0;
	std::uint32_t UniformBindingCount        = 0;
	std::uint32_t SampledTextureBindingCount = 0;
	std::uint32_t StorageBufferBindingCount  = 0;
	std::uint32_t StorageImageBindingCount   = 0;
	bool          bUseBindless               = false;

	[[nodiscard]] constexpr bool operator==(const FShaderLayout&) const noexcept = default;
};

} // namespace Maho
