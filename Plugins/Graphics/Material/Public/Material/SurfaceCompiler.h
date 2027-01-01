// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Material/SurfaceProgram.h>

#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace Maho
{
// This is the source boundary used by both C++ authors and asset generators.
// Computation is GLSL. Only the first argument of a material accessor is a
// symbolic reference. Channel is required only for vertex and payload inputs.
// Value and sampled-image slots are assigned in order of first live use.
struct FMaterialInput
{
    std::string Name;
    EMaterialInput Type{};
    std::uint32_t Channel{};
};
struct FMaterialSource
{
    std::string Name;
    std::vector<FMaterialInput> Inputs{};
    std::string WorldPositionOffset{}, Coverage{}, Surface{};
    float MaxDisplacement{};
    std::vector<FMaterialVarying> Varyings{};
    ESurfaceOutput Outputs = ESurfaceOutput::All;
};

struct FMaterialSourceError
{
    std::string Material, Stage, Field, Reason;
    std::size_t Line{}, Column{};
    [[nodiscard]] std::string Message() const
    {
        auto Text = Material + " / " + Stage;
        if (Line) Text += " (" + std::to_string(Line) + "," + std::to_string(Column) + ")";
        if (!Field.empty()) Text += " [" + Field + "]";
        return Text + " " + Reason;
    }
};

namespace MaterialExpressionDetail
{
inline constexpr auto IsLetter = [](char C)
{
    return (C>='a' && C<='z') || (C>='A' && C<='Z') || C=='_';
};
inline constexpr auto IsWord = [](char C) { return IsLetter(C) || (C>='0' && C<='9'); };

// Consume one word, punctuation mark or comment from authored source.
// An empty result is a comment. npos is an unterminated block comment.
[[nodiscard]] inline std::string_view NextToken(std::string_view Code, std::size_t& Cursor) noexcept
{
    const auto Begin = Cursor;
    if (Code.substr(Cursor,2)=="//")
    {
        Cursor=std::min(Code.find('\n',Cursor+2),Code.size());
        return {};
    }
    if (Code.substr(Cursor,2)=="/*")
    {
        Cursor=Code.find("*/",Cursor+2);
        if (Cursor!=Code.npos) Cursor+=2;
        return {};
    }
    if (IsWord(Code[Cursor]))
        while (Cursor<Code.size() && IsWord(Code[Cursor])) ++Cursor;
    else ++Cursor;
    return Code.substr(Begin,Cursor-Begin);
}
} // namespace MaterialExpressionDetail

// Pure CPU front end. The result owns all strings, names and stage usage.
// Failure publishes no partial program. Normal C++ allocation errors may
// propagate. A subsequent target compile still validates GLSL typing.
[[nodiscard]] inline std::optional<FMaterialSurfaceProgram> CompileMaterialSurface(
    const FMaterialSource& Source, FMaterialSourceError& Error)
{
    using E = EMaterialInput;
    using Text = std::string_view;
    Error = {};
    FMaterialSurfaceProgram Out;
    Out.Name = Source.Name;
    Out.Outputs = Source.Outputs;
    Out.Silhouette.MaxDisplacement = Source.MaxDisplacement;
    Text Stage = "Declaration", Code;
    const auto Fail = [&](std::size_t At, Text Name, Text Reason)
    {
        Error = {Source.Name,std::string(Stage),std::string(Name),std::string(Reason)};
        if (!Code.empty())
        {
            const auto Head = Code.substr(0,At);
            Error.Line = 1 + std::ranges::count(Head,'\n');
            const auto Last = Head.rfind('\n');
            Error.Column = Last == Text::npos ? Head.size()+1 : Head.size()-Last;
        }
        return false;
    };
    using MaterialExpressionDetail::IsLetter;
    using MaterialExpressionDetail::IsWord;
    if (!Out.Supports(Source.Outputs)
        || (!Out.Supports(ESurfaceOutput::Position) && !Source.WorldPositionOffset.empty())
        || (!Out.Supports(ESurfaceOutput::Coverage) && !Source.Coverage.empty())
        || (!UsesAnySurfaceOutput(Source.Outputs, ESurfaceOutput::Surface)
            && (!Source.Surface.empty() || !Source.Varyings.empty())))
    {
        Fail(0,"Outputs","Invalid output set or code outside the declared stages");
        return {};
    }
    if (Source.Name.empty() || Source.Name.find('\0') != Text::npos)
    {
        Fail(0,{},"Expected a nonempty material name");
        return {};
    }
    if (!std::isfinite(Source.MaxDisplacement)
        || (Source.WorldPositionOffset.empty() ? Source.MaxDisplacement != 0 : Source.MaxDisplacement <= 0))
    {
        Fail(0,"MaxDisplacement","Provide a finite positive displacement bound only when WPO is present");
        return {};
    }
    struct FEntry { const FMaterialInput* Field; std::size_t Binding = Text::npos; };
    std::unordered_map<Text,FEntry> Names;
    std::unordered_set<std::uint32_t> Channels;
    for (const auto& Field : Source.Inputs)
    {
        if (Field.Name.empty() || !IsLetter(Field.Name.front()) || !std::ranges::all_of(Field.Name,IsWord)
            || Field.Type>E::GraphBuffer || Field.Channel>=UINT16_MAX
            || (Field.Type>=E::Texture2D && Field.Type!=E::Payload && Field.Channel))
        {
            Fail(0,Field.Name,"Invalid material field type, identifier or semantic index");
            return {};
        }
        if ((Field.Type<E::Texture2D || Field.Type==E::Payload)
            && !Channels.emplace((static_cast<std::uint32_t>(Field.Type)<<16) | Field.Channel).second)
        {
            Fail(0,Field.Name,"Duplicate vertex or model semantic");
            return {};
        }
        if (!Names.emplace(Field.Name,FEntry{&Field}).second)
        {
            Fail(0,Field.Name,"Duplicate material field");
            return {};
        }
    }
    struct FVertexField
    {
        const FMaterialVarying* Field;
        MaterialExpressionDetail::FPlacement Placement{};
    };
    std::unordered_map<Text,FVertexField> Varyings;
    for (const auto& V : Source.Varyings)
        if (!V.IsValid() || !IsLetter(V.Name.front()) || !std::ranges::all_of(V.Name,IsWord)
            || Names.contains(V.Name) || !Varyings.emplace(V.Name,FVertexField{&V}).second)
        {
            Fail(0,V.Name,"Invalid or duplicate vertex interpolator");
            return {};
        }
    MaterialExpressionDetail::FVaryingLayout Layout;
    std::uint32_t Values = 0, GraphResources = 0;
    auto Lower = [&](Text StageName, Text Input, std::string& Result, bool FMaterialBinding::* Usage)
    {
        Stage = StageName;
        Code = Input;
        const auto Pixel = Usage == &FMaterialBinding::Surface;
        std::size_t Cursor=0, Copied=0;
        auto Skip = [&] {
            while (Cursor<Code.size() && (Code[Cursor]==' ' || Code[Cursor]=='\n'
                || Code[Cursor]=='\r' || Code[Cursor]=='\t')) ++Cursor;
        };
        while (Cursor<Code.size())
        {
            const auto Begin = Cursor;
            const auto Fn=MaterialExpressionDetail::NextToken(Code,Cursor);
            if (Cursor==Text::npos) return Fail(Begin,{},"Unterminated block comment");
            if (Fn.empty() || !IsWord(Fn.front())) continue;
            if (MaterialExpressionDetail::IsInternalSampler(Fn))
                return Fail(Begin,Fn,"Use SampleLevel or SampleGrad with a declared texture field");
            if (Fn=="GetInstanceWord" && !Pixel && Usage!=&FMaterialBinding::Coverage)
                return Fail(Begin,Fn,"GetInstanceWord requires the surface or coverage stage");
            const auto Graph = MaterialExpressionDetail::GraphInput(Fn);
            const bool Texture=Fn=="SampleLevel" || Fn=="SampleGrad";
            const bool Payload=Fn=="GetPayload" || Fn=="SetPayload";
            const bool Value=Fn=="GetValue";
            const bool Varying=MaterialExpressionDetail::IsVarying(Fn);
            const bool UV=Fn=="GetUV" || Fn=="GetUVDx" || Fn=="GetUVDy";
            if (!Graph && !Varying && !Texture && !Value && !UV && !Payload && Fn!="GetColor" && Fn!="GetData") continue;
            Skip();
            if (Cursor==Code.size() || Code[Cursor++]!='(') return Fail(Begin,Fn,"Expected accessor call");
            Skip();
            const auto KeyStart=Cursor;
            while (Cursor<Code.size() && IsWord(Code[Cursor])) ++Cursor;
            const auto Key=Code.substr(KeyStart,Cursor-KeyStart);
            if (Varying)
            {
                if (!Pixel) return Fail(KeyStart,Key,"Interpolators are available only in surface calculations");
                const auto It=Varyings.find(Key);
                if (It==Varyings.end()) return Fail(KeyStart,Key,"Unknown vertex interpolator");
                Skip();
                if (Cursor==Code.size() || Code[Cursor]!=')')
                    return Fail(Cursor,Key,"Expected a single vertex interpolator name");
                auto& V=It->second;
                if (V.Placement.Pack==UINT32_MAX)
                {
                    V.Placement=Layout.Add(V.Field->Type);
                    if (V.Placement.Pack>=UINT16_MAX) return Fail(KeyStart,Key,"Too many interpolators");
                    Out.Varyings.push_back(*V.Field);
                }
                Result.append(Code.substr(Copied,KeyStart-Copied));
                Result+=std::to_string(V.Placement.Pack)+").";
                Result+=V.Placement.Mask;
                Copied=++Cursor;
                continue;
            }
            const auto Found=Names.find(Key);
            if (Found==Names.end()) return Fail(KeyStart,Key,"Unknown material field");
            Skip();
            if (Cursor==Code.size() || Code[Cursor]!=(Graph || Texture || Fn=="SetPayload" ? ',' : ')'))
                return Fail(Cursor,Key,"Expected a single field name");
            auto& Entry=Found->second;
            const auto Type=Entry.Field->Type;
            if (Graph ? Type != *Graph : Value ? (Type<E::Float || Type>E::Float4) :
                Type != (Texture ? E::Texture2D : Payload ? E::Payload : UV ? E::UV : Fn=="GetColor" ? E::Color : E::Data))
                return Fail(KeyStart,Key,"Accessor does not accept the declared field type");
            if (!Pixel && (Graph || Payload || Fn=="SampleGrad" || Fn=="GetUVDx" || Fn=="GetUVDy"))
                return Fail(KeyStart,Key,"This operation requires the surface stage");
            if (Entry.Binding==Text::npos)
            {
                const auto Index=Graph ? GraphResources++ : Texture ? Out.TextureCount++
                    : Value ? Values++ : Entry.Field->Channel;
                if (Index>=UINT16_MAX) return Fail(KeyStart,Key,"Material layout exceeds the index representation");
                Entry.Binding=Out.Bindings.size();
                Out.Bindings.push_back({Entry.Field->Name,Type,Index});
            }
            auto& Binding=Out.Bindings[Entry.Binding];
            Binding.*Usage=true;
            Result.append(Code.substr(Copied,KeyStart-Copied));
            Result+=std::to_string(Binding.Index);
            if (Value && Type!=E::Float4)
            {
                Result+=Type==E::Float ? ").x" : Type==E::Float2 ? ").xy" : ").xyz";
                ++Cursor;
            }
            Copied=Cursor;
        }
        Result.append(Code.substr(Copied));
        FMaterialInputUsage Used{};
        if (!MaterialExpressionDetail::Check(Result,false,!Pixel,Used))
            return Fail(0,{},"Invalid stage operation or direct access to a pipeline resource");
        return true;
    };
    // Keep silhouette dependencies in a contiguous immutable prefix.
    if (!Lower("Position",Source.WorldPositionOffset,Out.Silhouette.WorldPositionOffset,&FMaterialBinding::Position)
        || !Lower("Coverage",Source.Coverage,Out.Silhouette.Coverage,&FMaterialBinding::Coverage)
        || !Lower("Surface",Source.Surface,Out.Body,&FMaterialBinding::Surface)) return {};
    // Only expressions consumed by the surface need input slots or code.
    // A varying is a single vertex expression, never a pixel-side callback.
    for (auto& V : Out.Varyings)
    {
        const std::string Expression=std::move(V.Expression);
        V.Expression.clear();
        if (!Lower("Vertex",Expression,V.Expression,&FMaterialBinding::Vertex))
        {
            if (Error.Field.empty()) Error.Field=V.Name;
            return {};
        }
    }
    return Out;
}

// Compile once per selected program, before selecting its external bindings.
// The returned Bindings are the actual named dependencies, including those
// reached through live vertex interpolators. Slot indices are local to this
// variant. Native GLSL has one indivisible surface body: selecting any field
// keeps the entire body. No inference about arbitrary GLSL control flow.
[[nodiscard]] inline std::optional<FMaterialSurfaceProgram> CompileMaterialSurfaceOutputs(
    const FMaterialSource& Source, ESurfaceOutput Outputs, FMaterialSourceError& Error)
{
    using E = ESurfaceOutput;
    if (!HasSurfaceOutputs(Source.Outputs,Outputs))
    {
        Error = {Source.Name, "Declaration", "Outputs", "Requested outputs are empty or unavailable"};
        return {};
    }
    if (Outputs == E::All) return CompileMaterialSurface(Source, Error);
    FMaterialSource Selected;
    Selected.Outputs = Outputs;
    Selected.Name = Source.Name;
    Selected.Inputs = Source.Inputs;
    if (UsesAnySurfaceOutput(Outputs, E::Position))
    {
        Selected.WorldPositionOffset = Source.WorldPositionOffset;
        Selected.MaxDisplacement = Source.MaxDisplacement;
    }
    if (UsesAnySurfaceOutput(Outputs, E::Coverage)) Selected.Coverage = Source.Coverage;
    if (UsesAnySurfaceOutput(Outputs, E::Surface))
    {
        Selected.Surface = Source.Surface;
        Selected.Varyings = Source.Varyings;
    }
    return CompileMaterialSurface(Selected, Error);
}
} // namespace Maho
