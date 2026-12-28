// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Material/VertexFactory.h>

#include <array>
#include <cstddef>
#include <type_traits>

namespace Maho
{
// Column-major affine matrices relative to the corresponding view origins.
struct FVertexObjectData
{
    static constexpr FShaderMatrix4 Identity{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    FShaderMatrix4 World = Identity;
    FShaderMatrix4 PreviousWorld = Identity;
    std::uint32_t MaterialIndex = 0;
    std::array<std::uint32_t, 3> Padding{};
};

// These declarations drive the shader, physical PSO layout and cache key.
struct FVertexInput
{
    std::string_view Name;
    std::uint32_t Location;
    std::uint32_t Binding;
    ERHIVertexFormat Format;
    std::uint32_t Offset;
};

namespace VertexFactoryDetail
{
struct FFormat { std::string_view Glsl; std::uint32_t Bytes; };
constexpr FFormat Format(ERHIVertexFormat Type) noexcept
{
    using F = ERHIVertexFormat;
    switch (Type)
    {
    case F::Float2: return {"vec2", 8};
    case F::Float3: return {"vec3", 12};
    case F::Float4: return {"vec4", 16};
    case F::UInt32: return {"uint", 4};
    case F::UNorm16x4: return {"vec4", 8};
    case F::SNorm16x2:
    case F::UNorm16x2:
    case F::Half2: return {"vec2", 4};
    }
    return {};
}

template<class T>
consteval bool ValidInputs()
{
    for (const auto& Stream : T::Streams)
    {
        if (!Stream.Stride || Stream.Binding >= KMaxVertexBindings) return false;
        bool Used = false;
        for (const auto& Other : T::Streams)
            if (&Stream != &Other && Other.Binding == Stream.Binding) return false;
        for (const auto& A : T::Inputs) if (A.Binding == Stream.Binding) Used = true;
        if (!Used) return false;
    }
    for (const auto& A : T::Inputs)
    {
        const auto Size = Format(A.Format).Bytes;
        if (A.Name.empty() || !Size) return false;
        for (const auto& B : T::Inputs)
            if (&A != &B && (A.Location == B.Location || A.Name == B.Name)) return false;
        bool Found = false;
        for (const auto& Stream : T::Streams)
            if (A.Binding == Stream.Binding && Size <= Stream.Stride && A.Offset <= Stream.Stride - Size)
                Found = true;
        if (!Found) return false;
    }
    return true;
}

// Depth variants only publish the position and, for cutouts, UV0.
inline constexpr std::string_view Depth = R"glsl(
FVertexFactoryOutput VFDepthOutput(vec3 p, vec2 uv) {
    return FVertexFactoryOutput(p, p, vec3(0), vec4(0), uv, vec2(0), vec4(1), 0u);
}
)glsl";

// Supply nonsingular transforms. Cofactors give the inverse-transpose
// direction without an inverse. Reflections flip tangent handedness too.
inline constexpr std::string_view Common = R"glsl(
struct FVertexFactoryOutput {
    vec3 WorldPosition;
    vec3 PreviousWorldPosition;
    vec3 WorldNormal;
    vec4 WorldTangent;
    vec2 UV0;
    vec2 UV1;
    vec4 Color;
    uint MaterialIndex;
};
FVertexFactoryOutput VFTransformVertex(vec3 position, vec3 previousPosition,
    vec3 normal, vec4 tangent, vec2 uv, mat4 world, mat4 previousWorld, uint materialIndex) {
    mat3 m = mat3(world);
    mat3 cofactors = mat3(cross(m[1],m[2]), cross(m[2],m[0]), cross(m[0],m[1]));
    float orientation = sign(dot(m[0], cofactors[0]));
    vec3 n = normalize(cofactors * normal) * orientation;
    vec3 t = m * tangent.xyz;
    t = normalize(t - n * dot(t,n));
    return FVertexFactoryOutput((world * vec4(position,1.0)).xyz,
        (previousWorld * vec4(previousPosition,1.0)).xyz, n, vec4(t, tangent.w * orientation),
        uv, vec2(0.0), vec4(1.0), materialIndex);
}
)glsl";

template<class T, class Fn>
constexpr void VisitSource(Fn&& Write)
{
    Write(Common);
    if constexpr (std::is_convertible_v<decltype(T::Source), std::string_view>) Write(T::Source);
    else for (const auto Part : T::Source) Write(Part);
}
} // namespace VertexFactoryDetail

template<class T, class Parameters>
class TStandardVertexFactory : public TMaterialVertexFactory<Parameters>
{
public:
    static constexpr std::array<FRHIVertexBinding, 0> Streams{};
    static constexpr std::array<FVertexInput, 0> Inputs{};
    static constexpr bool SupportsCompute = false;
    // Explicit opt-in for storage pulling in a visibility resolve. Vertex
    // attributes are unavailable in fragment and compute stages.
    static constexpr bool SupportsFragment = false;

    std::string_view GetName() const noexcept final { return T::Name; }
    std::string_view GetUsageTag() const noexcept final { return T::Name; }

    void GetVertexInputLayout(FVertexInputLayout& Out) const final
    {
        static_assert(VertexFactoryDetail::ValidInputs<T>());
        Out.Bindings.clear();
        Out.Attributes.clear();
        if constexpr (!T::Streams.empty()) Out.Bindings.assign(T::Streams.begin(), T::Streams.end());
        Out.Attributes.reserve(T::Inputs.size());
        for (const auto& A : T::Inputs) Out.Attributes.push_back({A.Location, A.Binding, A.Format, A.Offset});
    }

    void EmitGlsl(EShaderStageType Stage, const FMaterialEmitContext&, std::string& Out) const final
    {
        Out.clear();
        static_assert(!(T::SupportsCompute || T::SupportsFragment) || (T::Streams.empty() && T::Inputs.empty()));
        if (Stage != EShaderStageType::Vertex && !(T::SupportsCompute && Stage == EShaderStageType::Compute)
            && !(T::SupportsFragment && Stage == EShaderStageType::Fragment))
            return;
        for (const auto& A : T::Inputs)
        {
            Out += "layout(location=" + std::to_string(A.Location) + ") in ";
            Out += VertexFactoryDetail::Format(A.Format).Glsl;
            Out += ' ';
            Out += A.Name;
            Out += ";\n";
        }
        VertexFactoryDetail::VisitSource<T>([&](std::string_view Part) { Out += Part; });
    }

    FMaterialHash128 GetCodeHash() const noexcept final
    {
        static const FMaterialHash128 Key = []() noexcept
        {
            FMaterialHasher H;
            H.AppendText("StandardVF.1");
            H.AppendText(T::Name);
            H.AppendBool(T::SupportsCompute);
            H.AppendBool(T::SupportsFragment);
            for (const auto& Field : GetShaderFields<Parameters>())
            {
                H.AppendText(Field.Name);
                H.AppendU32(static_cast<std::uint32_t>(Field.Kind));
                H.AppendU32(static_cast<std::uint32_t>(Field.Format));
                H.AppendU32(static_cast<std::uint32_t>(Field.Sampler));
                H.AppendU32(static_cast<std::uint32_t>(Field.Dimension));
                H.AppendU32(Field.UniformVectors);
            }
            for (const auto& B : T::Streams)
            {
                H.AppendU32(B.Binding);
                H.AppendU32(B.Stride);
                H.AppendBool(B.bPerInstance);
            }
            for (const auto& A : T::Inputs)
            {
                H.AppendText(A.Name);
                H.AppendText(VertexFactoryDetail::Format(A.Format).Glsl);
                H.AppendU32(A.Location);
                H.AppendU32(A.Binding);
                H.AppendU32(static_cast<std::uint32_t>(A.Format));
                H.AppendU32(A.Offset);
            }
            VertexFactoryDetail::VisitSource<T>([&](std::string_view Part) { H.AppendText(Part); });
            return H.Finalize128();
        }();
        return Key;
    }
};
} // namespace Maho
