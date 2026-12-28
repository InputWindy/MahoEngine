// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RHI/ShaderParameters.h>
#include <RHI/ShaderLayout.h>

#include <stdexcept>
#include <tuple>
#include <utility>

namespace Maho
{
struct FRDGTextureHandle
{
    std::uint32_t Index = 0;
    std::uint64_t Generation = 0;
    [[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
    constexpr bool operator==(const FRDGTextureHandle&) const noexcept = default;
};

// A storage binding sees precisely one mip. The graph still tracks hazards
// for the entire physical texture. A bare texture denotes mip zero.
struct FRDGStorageImage
{
    FRDGTextureHandle Texture{};
    std::uint32_t MipLevel = 0;

    constexpr FRDGStorageImage() noexcept = default;
    constexpr FRDGStorageImage(FRDGTextureHandle In, std::uint32_t Mip = 0) noexcept
        : Texture(In), MipLevel(Mip) {}
    constexpr bool operator==(const FRDGStorageImage&) const noexcept = default;
};

struct FRDGBufferHandle
{
    std::uint32_t Index = 0;
    std::uint64_t Generation = 0;
    [[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
    constexpr bool operator==(const FRDGBufferHandle&) const noexcept = default;
};

struct FRDGRenderTargetBinding
{
    FRDGTextureHandle Texture;
    ERHILoadOp Load = ERHILoadOp::Load;
    ERHIStoreOp Store = ERHIStoreOp::Store;
    FRHIClearColor Clear{};
    std::uint32_t MipLevel = 0;
    std::uint32_t ArrayLayer = 0;
    FRDGTextureHandle ResolveTexture{};
    std::uint32_t ResolveMipLevel = 0;
    std::uint32_t ResolveArrayLayer = 0;
};

struct FRDGDepthStencilBinding
{
    FRDGTextureHandle Texture;
    ERHILoadOp Load = ERHILoadOp::Load;
    ERHIStoreOp Store = ERHIStoreOp::Store;
    float Clear = 0.f;
    ERHILoadOp StencilLoad = ERHILoadOp::DontCare;
    ERHIStoreOp StencilStore = ERHIStoreOp::DontCare;
    std::uint32_t ClearStencil = 0;
    bool ReadOnly = false;
    std::uint32_t MipLevel = 0;
    std::uint32_t ArrayLayer = 0;
};

/// Attachment slots are independent of shader resource bindings. Fill colors
/// contiguously starting at zero. A depth-only pass leaves all colors empty.
struct FRDGRenderTargetBindingSlots
{
    std::array<FRDGRenderTargetBinding, KMaxRHIColorAttachments> Colors{};
    FRDGDepthStencilBinding DepthStencil{};

    constexpr FRDGRenderTargetBinding& operator[](std::size_t Index) { return Colors.at(Index); }
    constexpr const FRDGRenderTargetBinding& operator[](std::size_t Index) const { return Colors.at(Index); }
};

using FShaderFloat2 = std::array<float, 2>;
using FShaderFloat3 = std::array<float, 3>;
using FShaderFloat4 = std::array<float, 4>;
using FShaderMatrix4 = std::array<float, 16>; // Column major.

namespace ShaderDetail
{
enum class ERole { Shader, Include, Shared, Draws, Targets, Vertex, Index, Indirect, TextureReads };

template<class T>
consteval EShaderField ValueKind()
{
    if constexpr (std::is_same_v<T, float>) return EShaderField::Float;
    else if constexpr (std::is_same_v<T, std::int32_t>) return EShaderField::Int;
    else if constexpr (std::is_same_v<T, std::uint32_t>) return EShaderField::UInt;
    else if constexpr (std::is_same_v<T, FShaderFloat2>) return EShaderField::Float2;
    else if constexpr (std::is_same_v<T, FShaderFloat3>) return EShaderField::Float3;
    else if constexpr (std::is_same_v<T, FShaderFloat4>) return EShaderField::Float4;
    else if constexpr (std::is_same_v<T, FShaderMatrix4>) return EShaderField::Matrix4;
    else static_assert(!sizeof(T), "Use explicit GPU scalars or FShaderFloat2/3/4, FShaderMatrix4");
}

template<auto Ptr, ERole RoleValue, std::uint32_t IndexValue = 0>
struct TMember
{
    static constexpr auto Member = Ptr;
    static constexpr ERole Role = RoleValue;
    static constexpr std::uint32_t Index = IndexValue;
    FShaderField Info;
};

// One overload per marked field. Line numbers are only local ordering keys,
// never serialized or used as shader IDs. Unmarked CPU fields are ignored.
template<class P, std::size_t I, class F>
constexpr void VisitLine(F& Fn)
{
    using Key = std::integral_constant<std::size_t, I>;
    if constexpr (requires { P::MahoField(Key{}); })
        Fn(P::MahoField(Key{}));
}

template<class P, class F, std::size_t... I>
constexpr void VisitMembers(F&& Fn, std::index_sequence<I...>)
{
    (VisitLine<P, I + 1>(Fn), ...);
}

template<class P, class F>
constexpr void VisitMembers(F&& Fn)
{
    VisitMembers<P>(Fn, std::make_index_sequence<P::MahoLines>{});
}

template<class P, class Fn>
constexpr void VisitFields(Fn& FnRef)
{
    VisitMembers<P>([&](auto Field)
    {
        using M = decltype(Field);
        using T = std::remove_cvref_t<decltype(std::declval<P>().*M::Member)>;
        if constexpr (M::Role == ERole::Shader) FnRef(Field.Info);
        else if constexpr (M::Role == ERole::Include) VisitFields<T>(FnRef);
        else if constexpr (M::Role == ERole::Shared) VisitFields<std::remove_cv_t<std::remove_pointer_t<T>>>(FnRef);
        else if constexpr (M::Role == ERole::Draws) VisitFields<typename T::value_type>(FnRef);
    });
}

template<class P>
inline constexpr auto Fields = []
{
    constexpr auto Count = []
    {
        std::size_t N = 0;
        auto Add = [&](FShaderField) { ++N; };
        VisitFields<P>(Add);
        return N;
    }();
    std::array<FShaderField, Count> Out{};
    std::size_t I = 0;
    auto Write = [&](FShaderField Field) { Out[I++] = Field; };
    VisitFields<P>(Write);
    return Out;
}();
} // namespace ShaderDetail

template<std::size_t Size>
struct TShaderPrefix
{
    char Text[Size];
    consteval TShaderPrefix(const char (&Name)[Size])
    {
        for (std::size_t I=0; I<Size; ++I) Text[I]=Name[I];
    }
};

// Expands to Count ordinary, independently reflected image bindings named
// Prefix0 ... PrefixN. An empty list contributes no fields. Inactive bindings
// are removed by the same compiler path as hand-written shader parameters.
template<TShaderPrefix Prefix, std::size_t Count, ERHISamplerType Sampler = ERHISamplerType::LinearClamp,
         std::size_t Index = 0>
struct TSampledTextures
{
    static_assert(Count + Index <= KMaxSampledTextureBindings);
    static constexpr std::size_t MahoLines = 2;
    static constexpr auto Label = []
    {
        std::array<char,sizeof(Prefix.Text)+20> Name{};
        std::size_t N = 0;
        for (char C : Prefix.Text) if (C) Name[N++]=C;
        std::size_t Divisor = 1;
        while (Index/Divisor >= 10) Divisor *= 10;
        for (; Divisor; Divisor /= 10) Name[N++] = char('0'+Index/Divisor%10);
        return Name;
    }();
    FRDGTextureHandle Image{};
    TSampledTextures<Prefix,Count-1,Sampler,Index+1> Rest{};

    static constexpr auto MahoField(std::integral_constant<std::size_t,1>)
    {
        return ShaderDetail::TMember<&TSampledTextures::Image, ShaderDetail::ERole::Shader>{
            {std::string_view(Label.data()), EShaderField::SampledTexture, ERHIFormat::Unknown, Sampler}};
    }
    static constexpr auto MahoField(std::integral_constant<std::size_t,2>)
    {
        return ShaderDetail::TMember<&TSampledTextures::Rest, ShaderDetail::ERole::Include>{{}};
    }
    [[nodiscard]] constexpr FRDGTextureHandle& operator[](std::size_t I)
    {
        if (!I) return Image;
        if constexpr (Count > 1) return Rest[I-1];
        else throw std::out_of_range("Sampled texture binding out of range");
    }
    [[nodiscard]] constexpr const FRDGTextureHandle& operator[](std::size_t I) const
    {
        if (!I) return Image;
        if constexpr (Count > 1) return Rest[I-1];
        else throw std::out_of_range("Sampled texture binding out of range");
    }
};

template<TShaderPrefix Prefix, ERHISamplerType Sampler, std::size_t Index>
struct TSampledTextures<Prefix,0,Sampler,Index>
{
    static constexpr std::size_t MahoLines = 0;
};
} // namespace Maho

// Keep one field macro per line. Metadata is derived from typed member pointers.
// The resulting type is an aggregate and can contain additional ordinary fields.
#define MAHO_BEGIN_SHADER_PARAMETERS(Type) \
    struct Type { \
        using MahoSelf = Type; \
        static constexpr std::size_t MahoFirstLine = __LINE__;
#define MAHO_END_SHADER_PARAMETERS() \
        static constexpr std::size_t MahoLines = __LINE__ - MahoFirstLine - 1; \
        template<class P = MahoSelf> static constexpr std::span<const ::Maho::FShaderField> ShaderFields() noexcept \
        { return ::Maho::ShaderDetail::Fields<P>; } \
    };
#define MAHO_BEGIN_PASS_PARAMETERS(Type) MAHO_BEGIN_SHADER_PARAMETERS(Type)
#define MAHO_END_PASS_PARAMETERS() MAHO_END_SHADER_PARAMETERS()

#define MAHO_DETAIL_MEMBER(Type, Name, Role, Slot, ...) \
    Type Name{}; \
    static constexpr auto MahoField(std::integral_constant<std::size_t, __LINE__ - MahoFirstLine>) noexcept \
    { return ::Maho::ShaderDetail::TMember<&MahoSelf::Name, ::Maho::ShaderDetail::ERole::Role, Slot>{{#Name, __VA_ARGS__}}; }

#define MAHO_SHADER_VALUE(Type, Name) \
    MAHO_DETAIL_MEMBER(Type, Name, Shader, 0, ::Maho::ShaderDetail::ValueKind<Type>())
#define MAHO_DETAIL_SAMPLED(Name, Sampler, Kind, Dimension) \
    MAHO_DETAIL_MEMBER(::Maho::FRDGTextureHandle, Name, Shader, 0, ::Maho::EShaderField::Kind, \
        ::Maho::ERHIFormat::Unknown, ::Maho::ERHISamplerType::Sampler, ::Maho::ERHITextureDimension::Dimension)
#define MAHO_DETAIL_IMAGE(Name, Format, Kind, Dimension) \
    MAHO_DETAIL_MEMBER(::Maho::FRDGStorageImage, Name, Shader, 0, ::Maho::EShaderField::Kind, \
        ::Maho::ERHIFormat::Format, ::Maho::ERHISamplerType::LinearClamp, ::Maho::ERHITextureDimension::Dimension)
#define MAHO_SAMPLED_TEXTURE_2D(Name, Sampler) MAHO_DETAIL_SAMPLED(Name, Sampler, SampledTexture, Texture2D)
#define MAHO_SAMPLED_UINT_TEXTURE_2D(Name, Sampler) MAHO_DETAIL_SAMPLED(Name, Sampler, SampledUIntTexture, Texture2D)
#define MAHO_READ_TEXTURE_2D(Name, Format) MAHO_DETAIL_IMAGE(Name, Format, ReadTexture, Texture2D)
#define MAHO_WRITE_TEXTURE_2D(Name, Format) MAHO_DETAIL_IMAGE(Name, Format, WriteTexture, Texture2D)
#define MAHO_READ_WRITE_TEXTURE_2D(Name, Format) MAHO_DETAIL_IMAGE(Name, Format, ReadWriteTexture, Texture2D)
#define MAHO_SAMPLED_TEXTURE_CUBE(Name, Sampler) MAHO_DETAIL_SAMPLED(Name, Sampler, SampledTexture, TextureCube)
#define MAHO_SAMPLED_TEXTURE_3D(Name, Sampler) MAHO_DETAIL_SAMPLED(Name, Sampler, SampledTexture, Texture3D)
#define MAHO_SAMPLED_UINT_TEXTURE_3D(Name, Sampler) MAHO_DETAIL_SAMPLED(Name, Sampler, SampledUIntTexture, Texture3D)
#define MAHO_READ_TEXTURE_3D(Name, Format) MAHO_DETAIL_IMAGE(Name, Format, ReadTexture, Texture3D)
#define MAHO_WRITE_TEXTURE_3D(Name, Format) MAHO_DETAIL_IMAGE(Name, Format, WriteTexture, Texture3D)
#define MAHO_READ_WRITE_TEXTURE_3D(Name, Format) MAHO_DETAIL_IMAGE(Name, Format, ReadWriteTexture, Texture3D)
// A std140 uvec4 array at offset 0. Storage buffers use uint[] in std430.
#define MAHO_UNIFORM_BUFFER(Name, VectorCount) \
    MAHO_DETAIL_MEMBER(::Maho::FRDGBufferHandle, Name, Shader, 0, ::Maho::EShaderField::UniformBuffer, \
        ::Maho::ERHIFormat::Unknown, ::Maho::ERHISamplerType::LinearClamp, ::Maho::ERHITextureDimension::Texture2D, VectorCount)
#define MAHO_READ_BUFFER(Name) \
    MAHO_DETAIL_MEMBER(::Maho::FRDGBufferHandle, Name, Shader, 0, ::Maho::EShaderField::ReadBuffer)
#define MAHO_WRITE_BUFFER(Name) \
    MAHO_DETAIL_MEMBER(::Maho::FRDGBufferHandle, Name, Shader, 0, ::Maho::EShaderField::WriteBuffer)
#define MAHO_READ_WRITE_BUFFER(Name) \
    MAHO_DETAIL_MEMBER(::Maho::FRDGBufferHandle, Name, Shader, 0, ::Maho::EShaderField::ReadWriteBuffer)
#define MAHO_READ_BUFFER_U64(Name) \
    MAHO_DETAIL_MEMBER(::Maho::FRDGBufferHandle, Name, Shader, 0, ::Maho::EShaderField::ReadBufferU64)
#define MAHO_WRITE_BUFFER_U64(Name) \
    MAHO_DETAIL_MEMBER(::Maho::FRDGBufferHandle, Name, Shader, 0, ::Maho::EShaderField::WriteBufferU64)
#define MAHO_READ_WRITE_BUFFER_U64(Name) \
    MAHO_DETAIL_MEMBER(::Maho::FRDGBufferHandle, Name, Shader, 0, ::Maho::EShaderField::ReadWriteBufferU64)
#define MAHO_INCLUDE_SHADER_PARAMETERS(Type, Name) MAHO_DETAIL_MEMBER(Type, Name, Include, 0, {})
#define MAHO_SHARED_PARAMETERS(Type, Name) MAHO_DETAIL_MEMBER(const Type*, Name, Shared, 0, {})
#define MAHO_DRAW_LIST(Type, Name) MAHO_DETAIL_MEMBER(std::vector<Type>, Name, Draws, 0, {})
#define MAHO_RENDER_TARGET_BINDING_SLOTS() \
    MAHO_DETAIL_MEMBER(::Maho::FRDGRenderTargetBindingSlots, RenderTargets, Targets, 0, {})
#define MAHO_VERTEX_BUFFER(Slot, Name) MAHO_DETAIL_MEMBER(::Maho::FRDGBufferHandle, Name, Vertex, Slot, {})
// Index buffers default to 32-bit indices. Select the 16-bit variant explicitly.
#define MAHO_INDEX_BUFFER_16(Name) MAHO_DETAIL_MEMBER(::Maho::FRDGBufferHandle, Name, Index, 1, {})
#define MAHO_INDEX_BUFFER(Name) MAHO_DETAIL_MEMBER(::Maho::FRDGBufferHandle, Name, Index, 0, {})
#define MAHO_INDIRECT_BUFFER(Name) MAHO_DETAIL_MEMBER(::Maho::FRDGBufferHandle, Name, Indirect, 0, {})
#define MAHO_TEXTURE_READS(Name) MAHO_DETAIL_MEMBER(std::vector<::Maho::FRDGTextureHandle>, Name, TextureReads, 0, {})
