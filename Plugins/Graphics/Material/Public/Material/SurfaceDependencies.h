// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Material/SurfaceCompiler.h>

namespace Maho
{
// Read requirements of one already compiled variant. Named fields keep their
// original indices and edit permissions. Counts are exclusive upper bounds,
// including positional accesses in legacy programs with partial reflection.
// Context flags describe authored inputs only. They do not prove that the
// entire draw or the resulting pixels are reusable between views or frames.
// The host still owns its base VF layout, interpolation, lighting, coverage
// and default albedo sampling. A missing flag never authorizes stripping
// those inputs. BaseUV tracks authored UV0 and its supplied derivatives,
// including direct arguments that have no entry in the named slot table.
struct FMaterialSurfaceDependencies
{
    std::vector<FMaterialBinding> Bindings;
    FMaterialInputUsage Inputs{};
    bool Time{}, View{}, Gradients{}, OrderedCoverage{}, BaseUV{};
    // Exact original slots. Holes below the corresponding Inputs upper
    // bound remain false, including legacy numeric accesses.
    std::vector<bool> Textures, Values;
};

namespace MaterialExpressionDetail
{
    inline bool InspectDependencies(FMaterialSurfaceDependencies& Out, std::string_view Code, bool Pixel)
    {
        const auto Observe = [&](std::string_view Token, std::uint32_t Index)
        {
            const auto Mark = [Index](std::vector<bool>& Slots)
            {
                if (Slots.size() <= Index) Slots.resize(Index + 1);
                Slots[Index] = true;
            };
            if (Token=="GetValue") Mark(Out.Values);
            if (Token=="SampleLevel" || Token=="SampleGrad") Mark(Out.Textures);
            if (!Index && (Token=="GetUV" || Token=="GetUVDx" || Token=="GetUVDy")) Out.BaseUV = true;
        };
        if (!MaterialExpressionDetail::Check(Code, false, !Pixel, Out.Inputs, Observe)) return false;
        // Only inspect the public argument vocabulary, never infer dataflow
        // or constancy from GLSL. A whole pixel struct may expose all members.
        const auto Next = [&](std::size_t& I) -> std::string_view
        {
            while (I < Code.size())
            {
                const auto Token = MaterialExpressionDetail::NextToken(Code, I);
                if (Token.find_first_not_of(" \r\n\t") != Token.npos) return Token;
            }
            return {};
        };
        std::size_t I = 0;
        while (I < Code.size())
        {
            const auto Word = Next(I);
            if (Word == "time") Out.Time = true;
            if (Word == "OrderedCoverage") Out.OrderedCoverage = true;
            if (Word == "uv0" || Word == "uv" || Word == "dx" || Word == "dy") Out.BaseUV = true;
            if (Word == "dx" || Word == "dy" || Word == "GetUVDx" || Word == "GetUVDy"
                || Word == "GetVaryingDx" || Word == "GetVaryingDy" || Word == "SampleGrad")
                Out.Gradients = true;
            if (Word != "mp") continue;
            auto Cursor = I;
            const auto Field = Next(Cursor) == "." ? Next(Cursor) : std::string_view{};
            if (Field == "Time") Out.Time = true;
            else if (Field == "UV0") Out.BaseUV = true;
            else if (Field == "ScreenUV" || Field == "CameraPosition") Out.View = true;
            else if (Field != "WorldPos" && Field != "WorldNormal" && Field != "WorldTangent")
                Out.Time = Out.View = Out.BaseUV = true;
        }
        Out.View |= Out.OrderedCoverage || Out.Gradients || Out.Inputs.GraphResources != 0;
        return true;
    }
}

// For a silhouette-only consumer with no full shading program. No binding
// names are available here. The owner still verifies the program's output
// mask, the original slot limits and the resources supplied at those indices.
[[nodiscard]] inline std::optional<FMaterialSurfaceDependencies> GetMaterialSilhouetteDependencies(
    const FMaterialSilhouette& Silhouette, ESurfaceOutput Outputs)
{
    using E = ESurfaceOutput;
    using MaterialExpressionDetail::InspectDependencies;
    if (!HasSurfaceOutputs(E::Silhouette,Outputs) || !Silhouette.IsValid()) return {};
    FMaterialSurfaceDependencies Out;
    if (UsesAnySurfaceOutput(Outputs,E::Position)
        && !InspectDependencies(Out,Silhouette.WorldPositionOffset,false)) return {};
    if (UsesAnySurfaceOutput(Outputs,E::Coverage)
        && !InspectDependencies(Out,Silhouette.Coverage,false)) return {};
    return Out;
}

// Query at plan preparation time. Position and coverage are independent.
// Selecting a surface field requires the complete compiled body, including
// its interpolators. Select a smaller MaterialX variant before compilation.
[[nodiscard]] inline std::optional<FMaterialSurfaceDependencies> GetMaterialSurfaceDependencies(
    const FMaterialSurfaceProgram& Program, ESurfaceOutput Outputs)
{
    using E = ESurfaceOutput;
    if (!Program.Supports(Outputs) || !Program.IsValid()) return {};
    const bool Position = UsesAnySurfaceOutput(Outputs, E::Position);
    const bool Coverage = UsesAnySurfaceOutput(Outputs, E::Coverage);
    const bool Surface = UsesAnySurfaceOutput(Outputs, E::Surface);
    FMaterialSurfaceDependencies Out;
    for (const auto& B : Program.Bindings)
        if ((Position && B.Position) || (Coverage && B.Coverage) || (Surface && (B.Surface || B.Vertex)))
            Out.Bindings.push_back(B);

    using MaterialExpressionDetail::InspectDependencies;
    if (Position && !InspectDependencies(Out,Program.Silhouette.WorldPositionOffset,false)) return {};
    if (Coverage && !InspectDependencies(Out,Program.Silhouette.Coverage,false)) return {};
    if (Surface)
    {
        if (!InspectDependencies(Out,Program.Body,true)) return {};
        for (const auto& V : Program.Varyings)
            if (!InspectDependencies(Out,V.Expression,false)) return {};
    }
    return Out;
}
}
