// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RHI/IRHI.h>
#include <RHI/ShaderLayout.h>

namespace Maho
{
// A stage-independent logical description. No application pointers or GPU
// handles cross the compiler boundary. Names live for the compile call only.
enum class EShaderField : std::uint8_t
{
    Float, Float2, Float3, Float4, UInt, Int, Matrix4,
    SampledTexture, SampledUIntTexture, ReadTexture, WriteTexture, ReadWriteTexture,
    UniformBuffer, ReadBuffer, WriteBuffer, ReadWriteBuffer,
    // Unsigned 64-bit std430 arrays. Shader source declares the required
    // extensions. Hosts must check bShaderBufferInt64Atomics before use.
    ReadBufferU64, WriteBufferU64, ReadWriteBufferU64
};

// GPU value layout is independent of the host ABI, including vec3 tail packing.
struct FShaderValueLayout
{
    std::uint32_t Alignment, Size;
};
[[nodiscard]] constexpr FShaderValueLayout GetShaderValueLayout(EShaderField Kind) noexcept
{
    using K = EShaderField;
    switch (Kind)
    {
    case K::Float:
    case K::Int:
    case K::UInt: return {4, 4};
    case K::Float2: return {8, 8};
    case K::Float3: return {16, 12};
    case K::Float4: return {16, 16};
    case K::Matrix4: return {16, 64};
    default: return {};
    }
}

struct FShaderField
{
    std::string_view Name;
    EShaderField Kind{};
    ERHIFormat Format = ERHIFormat::Unknown;
    ERHISamplerType Sampler = ERHISamplerType::LinearClamp;
    ERHITextureDimension Dimension = ERHITextureDimension::Texture2D;
    std::uint32_t UniformVectors = 1; // std140 uvec4 count, for UniformBuffer only.
    constexpr bool operator==(const FShaderField&) const = default;

    [[nodiscard]] constexpr bool HasValidTextureDimension() const noexcept
    {
        return Dimension == ERHITextureDimension::Texture2D || Dimension == ERHITextureDimension::Texture3D
            || (Kind == EShaderField::SampledTexture && Dimension == ERHITextureDimension::TextureCube);
    }
    [[nodiscard]] constexpr bool HasValidSampler() const noexcept
    {
        if (Kind == EShaderField::SampledUIntTexture)
            return Sampler == ERHISamplerType::NearestClamp || Sampler == ERHISamplerType::NearestRepeat;
        return Sampler <= ERHISamplerType::LinearClampAniso;
    }
};

struct FShaderGroupSize
{
    std::uint32_t X = 1, Y = 1, Z = 1;
};

// One entry per declaration, in order. Slot is local to a resource
// class. Offset is the byte offset in the GPU constant block.
struct FShaderBinding
{
    std::uint32_t Slot = 0, Offset = 0;
    bool Active = false;
};

struct FShaderProgram
{
    ERHIShaderFormat Format = ERHIShaderFormat::Unknown;
    FShaderLayout Layout{};
    std::vector<FShaderBinding> Bindings;
    std::vector<std::uint32_t> Compute, Vertex, Fragment;
};

// Both a static view and an array returned by value must outlive the span.
// Require constant metadata so no plugin destructor or runtime registry is needed.
namespace ShaderDetail
{
template<class P>
inline constexpr auto DeclaredFields = P::ShaderFields();
}

template<class P>
[[nodiscard]] constexpr std::span<const FShaderField> GetShaderFields() noexcept
{
    return ShaderDetail::DeclaredFields<P>;
}
} // namespace Maho
