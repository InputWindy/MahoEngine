// Adapted from Maho2 RHI (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <RHI/ShaderLayout.h>

#include <array>
#include <cstddef>

/// Mapping shared by the SPIR-V emitter and its matching device backend.
/// This target-specific header is deliberately separate from IRHI.
namespace Maho::SpirVBindings
{

inline constexpr std::uint32_t ResourceSet = 0;
inline constexpr std::uint32_t BindlessSet = 1;
inline constexpr std::uint32_t BindlessTexture = 0;

[[nodiscard]] constexpr std::uint32_t Uniform(std::uint32_t Slot) noexcept
{
	return Slot;
}

[[nodiscard]] constexpr std::uint32_t SampledTexture(std::uint32_t Slot) noexcept
{
	return Uniform(KMaxUniformBindings) + Slot;
}

[[nodiscard]] constexpr std::uint32_t StorageBuffer(std::uint32_t Slot) noexcept
{
	return SampledTexture(KMaxSampledTextureBindings) + Slot;
}

[[nodiscard]] constexpr std::uint32_t StorageImage(std::uint32_t Slot) noexcept
{
	return StorageBuffer(KMaxStorageBufferBindings) + Slot;
}

inline constexpr std::uint32_t BindingCount = StorageImage(KMaxStorageImageBindings);

/// Visit direct DescriptorSet/Binding decoration pairs in the optimized modules
/// produced by ShaderCompiler. Decorations may arrive in either order. A mutable
/// module permits remapping the binding operand in place. A three-argument
/// visitor also receives the variable ID. An omitted stage is empty.
/// This is a bounded lookup for our descriptor ABI, not general shader reflection.
template<class Words, class Visitor>
[[nodiscard]] bool VisitBindings(Words& Code, Visitor&& Visit)
{
	if (Code.empty()) return true;
	if (Code.size() < 5 || Code[0] != 0x07230203u || !Code[3] || Code[4]) return false;

	constexpr std::uint32_t Decorate = 71, DecorationGroup = 73, Binding = 33, DescriptorSet = 34;
	struct FResource
	{
		std::uint32_t Id = 0;
		std::uint32_t Set = UINT32_MAX;
		std::size_t BindingWord = 0;
	};
	// One variable per slot and at most one bindless array in this stage.
	std::array<FResource, BindingCount + 1> Resources{};
	std::size_t Count = 0;
	for (std::size_t I = 5; I < Code.size();)
	{
		const auto Length = Code[I] >> 16;
		const auto Op = Code[I] & 0xffffu;
		if (!Length || Length > Code.size() - I || Op == DecorationGroup) return false;
		if (Op == Decorate && Length >= 3 && (Code[I + 2] == Binding || Code[I + 2] == DescriptorSet))
		{
			if (Length != 4 || !Code[I + 1] || Code[I + 1] >= Code[3]) return false;
			const auto Id = Code[I + 1];
			std::size_t Slot = 0;
			while (Slot < Count && Resources[Slot].Id != Id) ++Slot;
			if (Slot == Count)
			{
				if (Count == Resources.size()) return false;
				Resources[Count++].Id = Id;
			}
			auto& Resource = Resources[Slot];
			if (Code[I + 2] == Binding)
			{
				if (Resource.BindingWord) return false;
				Resource.BindingWord = I + 3;
			}
			else
			{
				if (Resource.Set != UINT32_MAX || Code[I + 3] == UINT32_MAX) return false;
				Resource.Set = Code[I + 3];
			}
		}
		I += Length;
	}
	for (std::size_t I = 0; I < Count; ++I)
	{
		const auto& Resource = Resources[I];
		if (!Resource.BindingWord || Resource.Set == UINT32_MAX) return false;
		auto& Index = Code[Resource.BindingWord];
		if constexpr (requires { Visit(Resource.Set, Index, Resource.Id); })
		{
			if (!Visit(Resource.Set, Index, Resource.Id)) return false;
		}
		else if (!Visit(Resource.Set, Index)) return false;
	}
	return true;
}

} // namespace Maho::SpirVBindings
