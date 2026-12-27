// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RHI/ShaderParameters.h>
#include <RHI/SpirVBindings.h>

#include <algorithm>
#include <string>
#include <unordered_set>

/// Target-specific declaration helpers. No compiler, graphics SDK or device
/// needed. Static material templates keep their declared slots across variants.
/// Standalone programs assign slots only after optimizing all stages.
namespace Maho::GlslParameters
{
using Kind = EShaderField;

constexpr bool IdentifierStart(char C) noexcept
{
	return C == '_' || ('a' <= C && C <= 'z') || ('A' <= C && C <= 'Z');
}

constexpr bool IdentifierChar(char C) noexcept
{
	return IdentifierStart(C) || ('0' <= C && C <= '9');
}

constexpr const char* ValueType(Kind Field) noexcept
{
	switch (Field)
	{
	case Kind::Float:   return "float";
	case Kind::Float2:  return "vec2";
	case Kind::Float3:  return "vec3";
	case Kind::Float4:  return "vec4";
	case Kind::UInt:    return "uint";
	case Kind::Int:     return "int";
	case Kind::Matrix4: return "mat4";
	default:            return nullptr;
	}
}

constexpr const char* ImageFormat(ERHIFormat Format) noexcept
{
	switch (Format)
	{
	case ERHIFormat::R8G8B8A8_UNorm:     return "rgba8";
	case ERHIFormat::R16G16B16A16_SFloat: return "rgba16f";
	case ERHIFormat::R8_UNorm:            return "r8";
	case ERHIFormat::R16_SFloat:          return "r16f";
	case ERHIFormat::R32_SFloat:          return "r32f";
	case ERHIFormat::R16G16_SFloat:       return "rg16f";
	case ERHIFormat::R32_UInt:            return "r32ui";
	case ERHIFormat::R32G32_UInt:         return "rg32ui";
	default:                              return nullptr;
	}
}

[[nodiscard]] inline bool AssignResource(const FShaderField& Field, FShaderLayout& Layout,
	FShaderBinding& Binding, std::uint32_t& Physical, std::string& Error)
{
	const auto Assign = [&](std::uint32_t& Count, std::uint32_t Limit, auto Map)
	{
		if (Count >= Limit)
		{
			Error = "shader binding limit exceeded at " + std::string(Field.Name);
			return false;
		}
		Binding.Slot = Count++;
		Binding.Active = true;
		Physical = Map(Binding.Slot);
		return true;
	};
	switch (Field.Kind)
	{
	case Kind::UniformBuffer:
		return Assign(Layout.UniformBindingCount, KMaxUniformBindings, SpirVBindings::Uniform);
	case Kind::SampledTexture:
	case Kind::SampledUIntTexture:
		return Assign(Layout.SampledTextureBindingCount, KMaxSampledTextureBindings, SpirVBindings::SampledTexture);
	case Kind::ReadTexture:
	case Kind::WriteTexture:
	case Kind::ReadWriteTexture:
		return Assign(Layout.StorageImageBindingCount, KMaxStorageImageBindings, SpirVBindings::StorageImage);
	case Kind::ReadBufferU64:
	case Kind::WriteBufferU64:
	case Kind::ReadWriteBufferU64:
	case Kind::ReadBuffer:
	case Kind::WriteBuffer:
	case Kind::ReadWriteBuffer:
		return Assign(Layout.StorageBufferBindingCount, KMaxStorageBufferBindings, SpirVBindings::StorageBuffer);
	default:
		Error = "unknown shader parameter type: " + std::string(Field.Name);
		return false;
	}
}

enum class ESlots { Fixed, Deferred };

/// Append declarations to Header. On error discard all outputs except Error.
[[nodiscard]] inline bool Emit(std::span<const FShaderField> Fields, ESlots Slots,
	FShaderLayout& Layout, std::vector<FShaderBinding>& Bindings, std::string& Header, std::string& Error)
{
	const auto Fail = [&](std::string_view Message, std::string_view Name)
	{
		Error = Message;
		Error += " [";
		Error += Name;
		Error += ']';
		return false;
	};
	std::unordered_set<std::string_view> Names;
	std::string Constants;
	auto& Bytes = Layout.PushConstantBytes;
	Bindings.assign(Fields.size(), FShaderBinding{});
	for (std::size_t I = 0; I < Fields.size(); ++I)
	{
		const auto& F = Fields[I];
		if (F.Name.empty() || !IdentifierStart(F.Name.front())
			|| !std::all_of(F.Name.begin(), F.Name.end(), IdentifierChar)
			|| F.Name.starts_with("gl_") || F.Name == "Params" || !Names.insert(F.Name).second)
			return Fail("invalid or duplicate shader parameter name", F.Name);
		const std::string Name(F.Name);
		if (const auto Type = GetShaderValueLayout(F.Kind); Type.Size)
		{
			const auto Offset = (static_cast<std::uint64_t>(Bytes) + Type.Alignment - 1u)
				& ~static_cast<std::uint64_t>(Type.Alignment - 1u);
			if (Offset + Type.Size > UINT32_MAX) return Fail("constant layout too large", Name);
			Bindings[I] = {0, static_cast<std::uint32_t>(Offset), true};
			Constants += "layout(offset=" + std::to_string(Offset) + ") " + ValueType(F.Kind) + " " + Name + ";\n";
			Bytes = static_cast<std::uint32_t>(Offset + Type.Size);
			continue;
		}

		// A provisional binding is the original declaration index, shared by all
		// stages. In fixed mode resolve the physical binding immediately.
		auto Physical = static_cast<std::uint32_t>(I);
		if (Slots == ESlots::Fixed && !AssignResource(F, Layout, Bindings[I], Physical, Error)) return false;
		const auto Index = std::to_string(I);
		Header += "layout(set=" + std::to_string(SpirVBindings::ResourceSet) + ",binding=" + std::to_string(Physical);
		switch (F.Kind)
		{
		case Kind::SampledTexture:
		case Kind::SampledUIntTexture:
			if (!F.HasValidTextureDimension()) return Fail("unsupported sampled texture dimension", Name);
			if (!F.HasValidSampler()) return Fail("invalid sampler for texture type", Name);
			Header += F.Kind == Kind::SampledUIntTexture ? ") uniform usampler" : ") uniform sampler";
			Header += F.Dimension == ERHITextureDimension::TextureCube ? "Cube "
				: F.Dimension == ERHITextureDimension::Texture3D ? "3D " : "2D ";
			Header += Name + ";\n";
			break;
		case Kind::ReadTexture:
		case Kind::WriteTexture:
		case Kind::ReadWriteTexture:
		{
			if (!F.HasValidTextureDimension()) return Fail("unsupported storage image dimension", Name);
			const char* Format = ImageFormat(F.Format);
			if (!Format) return Fail("unsupported storage image format", Name);
			Header += ',';
			Header += Format;
			Header += ") uniform ";
			if (F.Kind == Kind::ReadTexture) Header += "readonly ";
			if (F.Kind == Kind::WriteTexture) Header += "writeonly ";
			Header += IsIntegerColorFormat(F.Format) ? "uimage" : "image";
			Header += F.Dimension == ERHITextureDimension::Texture3D ? "3D " : "2D ";
			Header += Name + ";\n";
			break;
		}
		case Kind::UniformBuffer:
			if (!F.UniformVectors || F.UniformVectors > UINT32_MAX / 16)
				return Fail("invalid uniform vector count", Name);
			Header += ",std140) uniform MahoUniform" + Index + " { uvec4 " + Name
				+ "[" + std::to_string(F.UniformVectors) + "]; };\n";
			break;
		case Kind::ReadBufferU64:
		case Kind::WriteBufferU64:
		case Kind::ReadWriteBufferU64:
		case Kind::ReadBuffer:
		case Kind::WriteBuffer:
		case Kind::ReadWriteBuffer:
			Header += ",std430) ";
			if (F.Kind == Kind::ReadBuffer || F.Kind == Kind::ReadBufferU64) Header += "readonly ";
			if (F.Kind == Kind::WriteBuffer || F.Kind == Kind::WriteBufferU64) Header += "writeonly ";
			Header += "buffer MahoStorage" + Index;
			Header += (F.Kind == Kind::ReadBufferU64 || F.Kind == Kind::WriteBufferU64
				|| F.Kind == Kind::ReadWriteBufferU64) ? " { uint64_t " : " { uint ";
			Header += Name + "[]; };\n";
			break;
		default: return Fail("unknown shader parameter type", Name);
		}
	}
	if (Bytes)
		Header += "layout(push_constant,std430) uniform MahoConstants {\n" + Constants + "} Params;\n";
	return true;
}

} // namespace Maho::GlslParameters
