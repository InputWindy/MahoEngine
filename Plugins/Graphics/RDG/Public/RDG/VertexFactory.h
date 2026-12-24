// Adapted from Maho2 Render (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Multi-stream mesh geometry (`FMeshGeometry`) and extensible vertex-binding policy (`IVertexFactory`).
#pragma once

#include <RHI/IRHI.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace Maho
{

enum class EVertexAttributeType : std::uint8_t
{
	Position         = 0,
	Normal           = 1,
	Tangent          = 2,
	UV0              = 3,
	UV1              = 4,
	Color            = 5,
	BoneIndices      = 6,
	BoneWeights      = 7,
	Instance0        = 8,
	PreviousPosition = 9,
};

[[nodiscard]] constexpr ERHIVertexFormat GetVertexAttributeFormat(EVertexAttributeType Type) noexcept
{
	switch (Type)
	{
	case EVertexAttributeType::Position:         return ERHIVertexFormat::Float3;
	case EVertexAttributeType::Normal:           return ERHIVertexFormat::Float3;
	case EVertexAttributeType::Tangent:          return ERHIVertexFormat::Float4;
	case EVertexAttributeType::UV0:              return ERHIVertexFormat::Float2;
	case EVertexAttributeType::UV1:              return ERHIVertexFormat::Float2;
	case EVertexAttributeType::Color:            return ERHIVertexFormat::Float4;
	case EVertexAttributeType::BoneIndices:      return ERHIVertexFormat::UInt32;
	case EVertexAttributeType::BoneWeights:      return ERHIVertexFormat::Float4;
	case EVertexAttributeType::Instance0:        return ERHIVertexFormat::Float4;
	case EVertexAttributeType::PreviousPosition: return ERHIVertexFormat::Float3;
	}
	return ERHIVertexFormat::Float3;
}

[[nodiscard]] constexpr std::uint32_t GetVertexAttributeByteSize(EVertexAttributeType Type) noexcept
{
	switch (Type)
	{
	case EVertexAttributeType::Position:         return 12;
	case EVertexAttributeType::Normal:           return 12;
	case EVertexAttributeType::Tangent:          return 16;
	case EVertexAttributeType::UV0:              return 8;
	case EVertexAttributeType::UV1:              return 8;
	case EVertexAttributeType::Color:            return 16;
	case EVertexAttributeType::BoneIndices:      return 4;
	case EVertexAttributeType::BoneWeights:      return 16;
	case EVertexAttributeType::Instance0:        return 16;
	case EVertexAttributeType::PreviousPosition: return 12;
	}
	return 12;
}

[[nodiscard]] constexpr std::uint32_t GetVertexAttributeLocation(EVertexAttributeType Type) noexcept
{
	switch (Type)
	{
	case EVertexAttributeType::Position:         return 0;
	case EVertexAttributeType::Normal:           return 1;
	case EVertexAttributeType::UV0:              return 2;
	case EVertexAttributeType::Tangent:          return 3;
	case EVertexAttributeType::UV1:              return 4;
	case EVertexAttributeType::Color:            return 5;
	case EVertexAttributeType::BoneIndices:      return 6;
	case EVertexAttributeType::BoneWeights:      return 7;
	case EVertexAttributeType::Instance0:        return 8;
	case EVertexAttributeType::PreviousPosition: return 9;
	}
	return 0;
}

struct FVertexStream
{
	FRHIBufferHandle Buffer{};
	std::uint64_t    Offset       = 0;
	std::uint32_t    Stride       = 0;
	bool             bPerInstance = false;

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return Buffer.IsValid() && Stride > 0;
	}
};

struct FVertexStreamElement
{
	EVertexAttributeType AttributeType = EVertexAttributeType::Position;
	std::uint32_t        StreamIndex   = 0;
	ERHIVertexFormat     Format        = ERHIVertexFormat::Float3;
	std::uint32_t        Offset        = 0;
};

struct FMeshGeometry
{
	static constexpr std::size_t KMaxStreams  = 8;
	static constexpr std::size_t KMaxElements = 12;

	std::array<FVertexStream, KMaxStreams>         Streams{};
	std::uint32_t                                  StreamCount  = 0;
	std::array<FVertexStreamElement, KMaxElements> Elements{};
	std::uint32_t                                  ElementCount = 0;

	FRHIBufferHandle IndexBuffer{};
	std::uint32_t    IndexCount  = 0;
	std::uint32_t    VertexCount = 0;
	bool             bIndex32    = true;

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return StreamCount > 0 && ElementCount > 0 && IndexBuffer.IsValid() && IndexCount > 0
			&& VertexCount > 0;
	}

	[[nodiscard]] const FVertexStreamElement* FindElement(EVertexAttributeType Type) const noexcept
	{
		for (std::uint32_t Index = 0; Index < ElementCount && Index < KMaxElements; ++Index)
		{
			if (Elements[Index].AttributeType == Type)
			{
				return &Elements[Index];
			}
		}
		return nullptr;
	}

	[[nodiscard]] const FVertexStream* FindStream(EVertexAttributeType Type) const noexcept
	{
		const FVertexStreamElement* Element = FindElement(Type);
		if (Element == nullptr || Element->StreamIndex >= StreamCount)
		{
			return nullptr;
		}
		return &Streams[Element->StreamIndex];
	}
};

struct FVertexStreamUploadDesc
{
	std::span<const std::byte> Data;
	std::uint32_t              Stride       = 0;
	bool                       bPerInstance = false;
};

struct FMeshGeometryUploadDesc
{
	std::span<const FVertexStreamUploadDesc> Streams;
	std::span<const FVertexStreamElement>    Elements;
	std::span<const std::uint32_t>           Indices;
	std::uint32_t                            VertexCount = 0;
	std::string_view                         DebugName;
};

enum class EVertexFactoryPassType : std::uint8_t
{
	Default      = 0,
	PositionOnly = 1,
	Velocity     = 2,
};

struct FVertexInputLayout
{
	std::vector<FRHIVertexBinding>   Bindings;
	std::vector<FRHIVertexAttribute> Attributes;
};

class IVertexFactory
{
public:
	virtual ~IVertexFactory() = default;

	[[nodiscard]] virtual const void*      GetTypeId() const noexcept = 0;
	[[nodiscard]] virtual std::string_view GetName() const noexcept   = 0;

	[[nodiscard]] virtual bool SupportsGeometry(const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType = EVertexFactoryPassType::Default) const noexcept = 0;
	[[nodiscard]] virtual bool BuildInputLayout(const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType, FVertexInputLayout& OutLayout) const = 0;
	virtual bool BindStreams(IRHICommandList& Commands, const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType = EVertexFactoryPassType::Default) const = 0;
};

} // namespace Maho
