// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <vector>

namespace Maho
{
/// @brief Opaque 8-byte backend-agnostic texture handle (`Generation == 0` means invalid).
///
/// Mirrors Maho2's `FRHITextureHandle` `{Index, Generation}` layout without coupling `UI` to any
/// rendering or RHI module. A future UI rendering backend translates this value to its own texture.
struct FUITextureHandle
{
	std::uint32_t Index      = 0u;
	std::uint32_t Generation = 0u;

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return Generation != 0u;
	}

	[[nodiscard]] constexpr bool operator==(const FUITextureHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FUITextureHandle&) const noexcept = default;
};

static_assert(sizeof(FUITextureHandle) == 8 && std::is_trivially_copyable_v<FUITextureHandle>,
	"FUITextureHandle must stay an 8-byte trivially copyable value handle");
struct FUIDrawVertex
{
	float X, Y, U, V;
	std::uint32_t Color; // Straight alpha, R in the low byte.
};

struct FUIDrawAtlas
{
	std::uint64_t Revision = 0;
	std::uint32_t Width = 0, Height = 0;
	std::vector<std::byte> RGBA;
};

struct FUIDrawCommand
{
	std::uint32_t FirstIndex = 0, IndexCount = 0;
	float Left = 0, Top = 0, Right = 0, Bottom = 0;
	FUITextureHandle Image{}; // Valid for application textures, otherwise use AtlasIndex.
	std::uint32_t AtlasIndex = 0;
};

/// Immutable CPU output, independent of the next update. Coordinates and clip boundaries
/// are in client units, indices absolute. Revisions are unique within one producer context.
struct FUIDrawPacket
{
	std::uint64_t Revision = 0;
	float Width = 0, Height = 0;
	std::vector<FUIDrawVertex> Vertices;
	std::vector<std::uint32_t> Indices;
	std::vector<FUIDrawCommand> Commands;
	std::vector<std::shared_ptr<const FUIDrawAtlas>> Atlases;
};

/// Publish only after the last write. The host owns both packet and atlas control
/// blocks. Neither strong nor weak references may depend on a backend module.
/// Projects select a snapshot per graph through the render blackboard.
using FUIDrawSnapshot = std::shared_ptr<const FUIDrawPacket>;

} // namespace Maho
