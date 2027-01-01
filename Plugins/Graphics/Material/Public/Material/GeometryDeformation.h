// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Material/SurfaceDocument.h>

#include <bit>
#include <cmath>
#include <limits>
#include <span>

namespace Maho::Geometry
{
// A pure post-factory operation. Read world (the preceding result), uv0,
// explicit time and the named position inputs of the surface. Write offset
// in relative-world axes. The per-axis clamp is also the culling contract.
// The body must fall through, produce finite results, and leave the
// reserved names geomOrigin and geomTotal to the composer.
struct FDeformation
{
    std::string Body;
    float MaxDisplacement{};
};

// Lower once at authoring time. The physical fetch, input reflection,
// shader permutations and current/previous evaluation all stay on the
// normal vertex path. An existing material offset is the last operation.
// For a pass requesting position, supply the resulting
// Silhouette.MaxDisplacement to the scene builder. Without position
// there are no steps or displacement-only bindings in this variant.
[[nodiscard]] inline std::optional<FMaterialSource> ComposeDeformedSource(
    const FMaterialSource& Base, std::span<const FDeformation> Steps, FMaterialSourceError& Error)
{
    Error={};
    if (Steps.empty()) return Base;
    if (!HasSurfaceOutputs(Base.Outputs,ESurfaceOutput::Position))
    {
        Error={Base.Name,"Position","Outputs","The source does not expose position"};
        return {};
    }

    FMaterialSource Source=Base;
    auto& Code=Source.WorldPositionOffset;
    Code="vec3 geomOrigin=world;\nvec3 geomTotal=vec3(0.0);\n";
    Source.MaxDisplacement=0;
    const auto Append=[&](std::string_view Body, float Bound, std::string Stage)
    {
        const auto Fail=[&](std::string Field,std::string Reason)
        {
            Error={Base.Name,Stage,std::move(Field),std::move(Reason)};
            return false;
        };
        if (!std::isfinite(Bound) || Bound<=0)
            return Fail("MaxDisplacement","Expected a finite positive per-axis bound");

        // Each body must stand on its own. A pair of unbalanced steps
        // could otherwise bypass the per-step clamp or share locals.
        std::size_t Cursor=0, Depth=0;
        bool UsesOffset=false;
        while (Cursor<Body.size())
        {
            const auto Token=MaterialExpressionDetail::NextToken(Body,Cursor);
            if (Cursor==Body.npos) return Fail({},"Unterminated block comment");
            if (Token=="geomOrigin" || Token=="geomTotal")
                return Fail(std::string(Token),"Reserved deformation local");
            if (Token=="break" || Token=="return")
                return Fail(std::string(Token),"The displacement body must fall through");
            if (Token=="offset") UsesOffset=true;
            if (Token=="{") ++Depth;
            if (Token=="}")
            {
                if (!Depth) return Fail({},"Unexpected closing brace");
                --Depth;
            }
        }
        if (Depth) return Fail({},"Unclosed deformation block");
        if (!UsesOffset) return Fail("offset","Expected a displacement expression");

        // Round outward, including when the smaller addend is below
        // one ULP of the larger. The subtraction is exact for finite sums.
        const float A=std::max(Source.MaxDisplacement,Bound);
        const float B=std::min(Source.MaxDisplacement,Bound);
        float Sum=A+B;
        if (Sum-A<B) Sum=std::nextafter(Sum,std::numeric_limits<float>::infinity());
        if (!std::isfinite(Sum)) return Fail("MaxDisplacement","Combined bound overflows");
        Source.MaxDisplacement=Sum;

        Code+="{\nvec3 world=geomOrigin+geomTotal;\noffset=vec3(0.0);\n{\n";
        Code.append(Body);
        Code+="\n}\nfloat bound=uintBitsToFloat(";
        Code+=std::to_string(std::bit_cast<std::uint32_t>(Bound));
        Code+="u);\ngeomTotal+=clamp(offset,vec3(-bound),vec3(bound));\n}\n";
        return true;
    };
    for (std::size_t I=0; I<Steps.size(); ++I)
        if (!Append(Steps[I].Body,Steps[I].MaxDisplacement,"Deformation["+std::to_string(I)+"]")) return {};
    if ((!Base.WorldPositionOffset.empty() || Base.MaxDisplacement!=0)
        && !Append(Base.WorldPositionOffset,Base.MaxDisplacement,"Position")) return {};
    Code+="offset=geomTotal;\n";
    return Source;
}

[[nodiscard]] inline std::optional<FMaterialSurfaceProgram> CompileDeformedSurfaceOutputs(
    const FMaterialSource& Base, std::span<const FDeformation> Steps, ESurfaceOutput Outputs,
    FMaterialSourceError& Error)
{
    if (Steps.empty() || !UsesAnySurfaceOutput(Outputs,ESurfaceOutput::Position)
        || !HasSurfaceOutputs(Base.Outputs,Outputs))
        return CompileMaterialSurfaceOutputs(Base,Outputs,Error);
    auto Source=ComposeDeformedSource(Base,Steps,Error);
    if (!Source) return {};
    return CompileMaterialSurfaceOutputs(*Source,Outputs,Error);
}

[[nodiscard]] inline std::optional<FMaterialSurfaceProgram> CompileDeformedSurface(
    const FMaterialSource& Base, std::span<const FDeformation> Steps, FMaterialSourceError& Error)
{
    return CompileDeformedSurfaceOutputs(Base,Steps,Base.Outputs,Error);
}

// Preserve the named reconstruction recipe alongside the program. A position
// read can move a previously editable field into the immutable slot prefix.
[[nodiscard]] inline bool ComposeDeformedDocument(FSurfaceDocument& Doc,
    std::span<const FDeformation> Steps, FMaterialSourceError& Error)
{
    const auto Original=CompileMaterialSurface(Doc.Source,Error);
    if (!Original) return false;
    if (*Original!=Doc.Program)
    {
        Error={Doc.Source.Name,"Declaration","Program","Source and program disagree"};
        return false;
    }
    auto Source=ComposeDeformedSource(Doc.Source,Steps,Error);
    if (!Source) return false;
    auto Program=CompileMaterialSurface(*Source,Error);
    if (!Program || !Program->IsValid()) return false;
    const auto Match=[&](const auto& Rows, std::size_t Count, bool Values)
    {
        if (Rows.size()!=Count) return false;
        std::vector<bool> Seen(Count);
        for (const auto& Row:Rows)
        {
            const auto* B=Program->Find(Row.Name);
            if (!B || B->Index>=Count || Seen[B->Index]
                || (Values ? !B->IsValue() : B->Type!=EMaterialInput::Texture2D)) return false;
            Seen[B->Index]=true;
        }
        return true;
    };
    if (!Match(Doc.Parameters,Program->Inputs().Values,true)
        || !Match(Doc.Textures,Program->TextureCount,false))
    {
        Error={Doc.Source.Name,"Declaration","Bindings","Missing or incompatible document fields"};
        return false;
    }
    const auto Order=[&](const auto& Row){return Program->Find(Row.Name)->Index;};
    std::ranges::sort(Doc.Parameters,{},Order);
    std::ranges::sort(Doc.Textures,{},Order);
    Doc.Source=std::move(*Source);
    Doc.Program=std::move(*Program);
    return true;
}
} // namespace Maho::Geometry
