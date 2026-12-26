// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Frozen deterministic GPU parameter layout and dynamic-capacity unified `MaterialParamSSBO` ABI.
///
/// Key invariants:
///   - A single storage buffer holds all material instances using an unbounded
///     `uint Words[]` std430 view, so resizing capacity at runtime NEVER requires recompiling shaders.
///   - Master parameter schemas are sorted by `(SpaceType, Name)` and packed tightly into `vec4` rows
///     with zero `vec3` holes; every offset is 32-bit (no 16-bit truncation).
///   - Each instance receives a 64-byte aligned `FMaterialGpuHeader` recording its exact base offsets
///     in the parameter, texture-reference, and custom-data regions.
#pragma once

#include <Material/MaterialIR.h>
#include <Material/MaterialTypes.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include <unordered_set>

namespace Maho
{

/// @brief Where one declared parameter resides inside an instance's slice of `MaterialParamSSBO`.
struct FMaterialParamSlot
{
	std::string             Name;
	EMaterialParamType      Type             = EMaterialParamType::Float;
	EMaterialParamSpaceType SpaceType        = EMaterialParamSpaceType::Uniform;
	std::uint32_t           Vec4Offset       = 0; ///< relative `vec4` index within the instance's param slice
	std::uint32_t           ComponentOffset  = 0; ///< `0..3` component within `Vec4Offset`
	std::uint32_t           TextureSlotIndex = KMaterialInvalidSlot;
	std::uint32_t           BoolBitIndex     = KMaterialInvalidSlot;
	std::uint32_t           CustomDataIndex  = KMaterialInvalidSlot; ///< `0..3` for `SpaceType::CustomData`

	[[nodiscard]] constexpr std::uint32_t GetComponentCount() const noexcept
	{
		switch (Type)
		{
		case EMaterialParamType::Float:  return 1u;
		case EMaterialParamType::Float2: return 2u;
		case EMaterialParamType::Float3: return 3u;
		case EMaterialParamType::Float4: return 4u;
		case EMaterialParamType::Int:    return 1u;
		case EMaterialParamType::Mat4:   return 16u;
		default:                         return 0u;
		}
	}

	[[nodiscard]] constexpr bool IsTexture() const noexcept
	{
		switch (Type)
		{
		case EMaterialParamType::Texture2D:
		case EMaterialParamType::TextureCube:
		case EMaterialParamType::Texture2DArray:
		case EMaterialParamType::VirtualTexture:
			return true;
		default:
			return false;
		}
	}
};

/// @brief Deterministic frozen layout of one Master Material (independent of declaration order).
struct FMaterialParamLayout
{
	std::vector<FMaterialParamSlot> Slots;
	std::uint32_t                   ParamVec4Count    = 0;
	std::uint32_t                   TextureParamCount = 0;
	std::uint32_t                   BoolParamCount    = 0;
	std::uint32_t                   StaticSwitchCount = 0;
	std::uint64_t                   LayoutHash        = 0; ///< FNV-1a 64 over canonical sorted slots

	[[nodiscard]] const FMaterialParamSlot* FindSlot(std::string_view SlotName) const noexcept
	{
		for (const FMaterialParamSlot& Slot : Slots)
		{
			if (Slot.Name == SlotName)
			{
				return &Slot;
			}
		}
		return nullptr;
	}

	[[nodiscard]] bool HasSlot(std::string_view SlotName) const noexcept
	{
		return FindSlot(SlotName) != nullptr;
	}
};

// ── GPU ABI structures (std430 / std140) ────────────────────────────────────────────────────

/// @brief Per-instance header in `MaterialParamSSBO`: exactly 64 bytes (16 uint32 words).
struct alignas(16) FMaterialGpuHeader
{
	std::uint32_t ParamVec4Offset  = 0; ///< Base `vec4` index in the ParamData region
	std::uint32_t ParamVec4Count   = 0; ///< Number of `vec4` rows owned by this instance
	std::uint32_t TextureRefOffset = 0; ///< Base `uint32` index in the TextureRef region
	std::uint32_t TextureRefCount  = 0; ///< Number of packed texture refs owned by this instance

	std::uint32_t CustomDataOffset = 0; ///< Base `vec4` index in the CustomData region (`InstanceIndex * 4`)
	std::uint32_t BoolBits         = 0; ///< Up to 32 dynamic `Bool` parameters
	std::uint32_t Flags            = 0; ///< Bit 0: Masked, Bit 1: Translucent, Bit 2: TwoSided
	std::uint32_t ShadingBinId     = 0; ///< Pipeline-assigned shading bin id

	float         AlphaClipValue   = 0.5f;
	std::uint32_t MaterialId       = 0; ///< Master material index
	std::uint32_t Generation       = 0; ///< Instance generation
	std::uint32_t Reserved0        = 0;

	std::uint32_t Reserved1        = 0;
	std::uint32_t Reserved2        = 0;
	std::uint32_t Reserved3        = 0;
	std::uint32_t Reserved4        = 0;
};

static_assert(sizeof(FMaterialGpuHeader) == 64 && alignof(FMaterialGpuHeader) == 16,
	"FMaterialGpuHeader must be exactly 64 bytes (16 uint32 words)");

/// @brief Region offsets (in `uint32` words!) of the single dynamic `MaterialParamSSBO`.
///        Pipelines embed this 32-byte block in their per-frame UBO or push constants so shaders
///        address headers, params, texture refs, and custom data without hard-coded array lengths.
struct alignas(16) FMaterialGlobalConstants
{
	std::uint32_t HeaderOffsetWords     = 0; ///< Always 0
	std::uint32_t ParamDataOffsetWords  = 0; ///< `ParamDataOffsetBytes / 4`
	std::uint32_t TextureRefOffsetWords = 0; ///< `TextureRefOffsetBytes / 4`
	std::uint32_t CustomDataOffsetWords = 0; ///< `CustomDataOffsetBytes / 4`

	std::uint32_t MaxInstances          = 0;
	std::uint32_t MaxParamVec4          = 0;
	std::uint32_t MaxTextureRefs        = 0;
	std::uint32_t LayoutMagic           = KMaterialLayoutMagic;
};

static_assert(sizeof(FMaterialGlobalConstants) == 32 && alignof(FMaterialGlobalConstants) == 16,
	"FMaterialGlobalConstants must be exactly 32 bytes (std140-safe)");

// ── Header-only deterministic layout builder (pure CPU, zero GPU) ───────────────────────────

[[nodiscard]] inline std::string MaterialParameterIdentifier(std::string_view Name)
{
	std::string Out;
	Out.reserve(Name.size() + 1u);
	for (const char Ch : Name)
	{
		const bool bAlpha = (Ch >= 'a' && Ch <= 'z') || (Ch >= 'A' && Ch <= 'Z');
		const bool bDigit = (Ch >= '0' && Ch <= '9');
		Out.push_back((bAlpha || bDigit || Ch == '_') ? Ch : '_');
	}
	if (Out.empty())
	{
		Out = "Unnamed";
	}
	if (Out.front() >= '0' && Out.front() <= '9')
	{
		Out.insert(Out.begin(), '_');
	}
	return Out;
}

[[nodiscard]] inline bool BuildMaterialParamLayout(const FMaterialAsset& Master,
	FMaterialParamLayout& OutLayout, std::string* OutError = nullptr)
{
	OutLayout = FMaterialParamLayout{};

	std::vector<const FMaterialParamDesc*> Ordered;
	Ordered.reserve(Master.Params.size());
	std::unordered_set<std::string_view> Names;
	std::unordered_set<std::string> Identifiers;
	for (const FMaterialParamDesc& Param : Master.Params)
	{
		if (Param.bDeprecated)
		{
			continue;
		}
		if (Param.Name.empty())
		{
			if (OutError != nullptr)
			{
				*OutError = "material parameter has an empty name";
			}
			return false;
		}
		// Public setters use a bare name. Shader macros share a namespace within each prefix.
		if (!Names.insert(Param.Name).second)
		{
			if (OutError) *OutError = "duplicate material parameter name: " + Param.Name;
			return false;
		}
		const bool bSwitch = Param.SpaceType == EMaterialParamSpaceType::StaticSwitch;
		if (bSwitch && Param.Type != EMaterialParamType::Int && Param.Type != EMaterialParamType::Bool)
		{
			if (OutError) *OutError = "static switch requires Int or Bool: " + Param.Name;
			return false;
		}
		const auto Identifier = (bSwitch ? "STATIC_" : "PARAM_") + MaterialParameterIdentifier(Param.Name);
		if (!Identifiers.insert(Identifier).second)
		{
			if (OutError) *OutError = "duplicate generated material identifier: " + Identifier;
			return false;
		}
		Ordered.push_back(&Param);
	}

	std::sort(Ordered.begin(), Ordered.end(),
		[](const FMaterialParamDesc* A, const FMaterialParamDesc* B)
		{
			if (A->SpaceType != B->SpaceType)
			{
				return static_cast<std::uint8_t>(A->SpaceType) < static_cast<std::uint8_t>(B->SpaceType);
			}
			return A->Name < B->Name;
		});

	std::uint32_t LinearFloatCursor = 0;
	std::uint32_t TextureCursor     = 0;
	std::uint32_t BoolCursor        = 0;
	std::uint32_t CustomCursor      = 0;

	OutLayout.Slots.reserve(Ordered.size());
	for (const FMaterialParamDesc* Param : Ordered)
	{
		FMaterialParamSlot Slot{};
		Slot.Name      = Param->Name;
		Slot.Type      = Param->Type;
		Slot.SpaceType = Param->SpaceType;

		if (Param->SpaceType == EMaterialParamSpaceType::StaticSwitch)
		{
			++OutLayout.StaticSwitchCount;
			OutLayout.Slots.push_back(std::move(Slot));
			continue;
		}

		if (Param->SpaceType == EMaterialParamSpaceType::CustomData)
		{
			if (CustomCursor >= KMaterialCustomDataVec4Count)
			{
				if (OutError != nullptr)
				{
					*OutError = "material exceeds 4 CustomData vec4 slots";
				}
				return false;
			}
			Slot.CustomDataIndex = CustomCursor++;
			OutLayout.Slots.push_back(std::move(Slot));
			continue;
		}

		// Uniform space:
		if (Slot.IsTexture())
		{
			Slot.TextureSlotIndex = TextureCursor++;
		}
		else if (Param->Type == EMaterialParamType::Bool)
		{
			if (BoolCursor >= KMaterialMaxBoolParams)
			{
				if (OutError != nullptr)
				{
					*OutError = "material exceeds 32 Uniform Bool parameters";
				}
				return false;
			}
			Slot.BoolBitIndex = BoolCursor++;
		}
		else
		{
			const std::uint32_t Components = Slot.GetComponentCount();
			if (Param->Type == EMaterialParamType::Mat4 && (LinearFloatCursor % 4u) != 0u)
			{
				// Align Mat4 to a vec4 boundary for clean column loads.
				LinearFloatCursor = (LinearFloatCursor + 3u) & ~3u;
			}
			Slot.Vec4Offset      = LinearFloatCursor / 4u;
			Slot.ComponentOffset = LinearFloatCursor % 4u;
			LinearFloatCursor   += Components;
		}

		OutLayout.Slots.push_back(std::move(Slot));
	}

	OutLayout.ParamVec4Count    = (LinearFloatCursor + 3u) / 4u;
	OutLayout.TextureParamCount = TextureCursor;
	OutLayout.BoolParamCount    = BoolCursor;

	// Deterministic FNV-1a 64 hash over the canonical sorted slot table.
	std::uint64_t Hash = 14695981039346656037ull;
	const auto    Mix  = [&Hash](std::uint64_t V) noexcept
	{
		Hash ^= V;
		Hash *= 1099511628211ull;
	};
	for (const FMaterialParamSlot& Slot : OutLayout.Slots)
	{
		for (const char Ch : Slot.Name)
		{
			Mix(static_cast<std::uint8_t>(Ch));
		}
		Mix(0xFFu);
		Mix(static_cast<std::uint8_t>(Slot.Type));
		Mix(static_cast<std::uint8_t>(Slot.SpaceType));
		Mix(Slot.Vec4Offset);
		Mix(Slot.ComponentOffset);
		Mix(Slot.TextureSlotIndex);
		Mix(Slot.BoolBitIndex);
		Mix(Slot.CustomDataIndex);
	}
	OutLayout.LayoutHash = Hash;
	return true;
}

} // namespace Maho
