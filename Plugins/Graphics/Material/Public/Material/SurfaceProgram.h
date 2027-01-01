// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{
// Logical results of the authored program. Optical opacity participates
// in compositing, never in silhouette coverage.
enum class ESurfaceOutput : std::uint16_t
{
    Position = 1, Coverage = 2, Silhouette = 3,
    BaseColor = 4, Emissive = 8, Roughness = 16, Metallic = 32, Normal = 64, OpticalOpacity = 128,
    Surface = 252, All = 255
};

[[nodiscard]] constexpr ESurfaceOutput operator|(ESurfaceOutput A, ESurfaceOutput B) noexcept
{
    return static_cast<ESurfaceOutput>(static_cast<unsigned>(A) | static_cast<unsigned>(B));
}

[[nodiscard]] constexpr bool UsesAnySurfaceOutput(ESurfaceOutput Outputs, ESurfaceOutput Mask) noexcept
{
    return (static_cast<unsigned>(Outputs) & static_cast<unsigned>(Mask)) != 0;
}

[[nodiscard]] constexpr bool HasSurfaceOutputs(ESurfaceOutput Available, ESurfaceOutput Requested) noexcept
{
    return Available <= ESurfaceOutput::All && Requested != ESurfaceOutput{}
        && (Available | Requested) == Available;
}

enum class EMaterialInput : std::uint8_t
{
    UV, Color, Data, Texture2D, Float, Float2, Float3, Float4, Payload,
    GraphTexture2D, GraphTextureCube, GraphDepth, GraphBuffer
};

// Each count is the exclusive upper bound of the statically referenced indices.
// Absent semantics allocate no storage. The concrete backend validates its own
// vertex, descriptor and interpolator limits before it creates a pipeline.
struct FMaterialInputUsage
{
    std::uint32_t UVs{}, Colors{}, Textures{}, Values{}, Data{}, Payloads{};
    std::uint32_t VaryingPacks{}, GraphResources{};
    bool OpticalOpacity{}; // Requires a translucent pass with surface-stage opacity.
    bool InstanceWord{}; // Per-object raw uint. Requires a compatible draw path.
    constexpr void Include(const FMaterialInputUsage& Other) noexcept
    {
        UVs = std::max(UVs,Other.UVs);
        Colors = std::max(Colors,Other.Colors);
        Data = std::max(Data,Other.Data);
        Textures = std::max(Textures,Other.Textures);
        Values = std::max(Values,Other.Values);
        Payloads = std::max(Payloads,Other.Payloads);
        VaryingPacks = std::max(VaryingPacks,Other.VaryingPacks);
        GraphResources = std::max(GraphResources,Other.GraphResources);
        OpticalOpacity |= Other.OpticalOpacity;
        InstanceWord |= Other.InstanceWord;
    }
    constexpr bool operator==(const FMaterialInputUsage&) const noexcept = default;
};

namespace MaterialExpressionDetail
{
    // Only the generated accessor layer may expand a backend sampling macro.
    // Raw slots bypass the source field table and its texture dependency.
    [[nodiscard]] constexpr bool IsInternalSampler(std::string_view Word) noexcept
    {
        return Word.starts_with("MAHO_SAMPLE_");
    }

    [[nodiscard]] constexpr std::optional<EMaterialInput> GraphInput(std::string_view Token) noexcept
    {
        using E = EMaterialInput;
        if (Token=="SampleGraph") return E::GraphTexture2D;
        if (Token=="SampleCube") return E::GraphTextureCube;
        if (Token=="SampleDepth") return E::GraphDepth;
        if (Token=="ReadBuffer") return E::GraphBuffer;
        return {};
    }
    [[nodiscard]] constexpr bool IsVarying(std::string_view Name) noexcept
    {
        return Name=="GetVarying" || Name=="GetVaryingDx" || Name=="GetVaryingDy";
    }

    // Reject common non-portable expressions before building permutations.
    // This checks the author contract, not a sandbox for untrusted programs.
    template<class TVisit = std::nullptr_t>
    [[nodiscard]] static constexpr bool Check(std::string_view Code, bool Unlit, bool Geometry,
                                               FMaterialInputUsage& Inputs, TVisit&& Visit = nullptr)
        noexcept(std::is_same_v<TVisit,std::nullptr_t> || std::is_nothrow_invocable_v<TVisit&,std::string_view,std::uint32_t>)
    {
        unsigned Depth = 0;
        bool PendingOpacityCall = false;
        while (!Code.empty())
        {
            if (Code.starts_with("//"))
            {
                const auto End = Code.find('\n');
                Code.remove_prefix(End == Code.npos ? Code.size() : End);
                continue;
            }
            if (Code.starts_with("/*"))
            {
                const auto End = Code.find("*/", 2);
                if (End == Code.npos) return false;
                Code.remove_prefix(End + 2);
                continue;
            }
            const char C = Code.front();
            if (PendingOpacityCall && C != ' ' && C != '\t' && C != '\r' && C != '\n')
            {
                PendingOpacityCall = false;
                if (C == '(')
                {
                    if (Geometry || Unlit) return false;
                    Inputs.OpticalOpacity = true;
                }
            }
            if (C == '#' || C == '\\' || C == 0) return false;
            if (C == '{') ++Depth;
            if (C == '}')
            {
                if (!Depth) return false;
                --Depth;
            }
            const auto Word = [](char X)
            {
                return X == '_' || (X >= '0' && X <= '9') || (X >= 'a' && X <= 'z') || (X >= 'A' && X <= 'Z');
            };
            if (!Word(C)) { Code.remove_prefix(1); continue; }
            std::size_t N = 1;
            while (N < Code.size() && Word(Code[N])) ++N;
            const auto Token = Code.substr(0,N);
            Code.remove_prefix(N);
            if (Token == "SetOpticalOpacity")
            {
                PendingOpacityCall = true;
                continue;
            }
            if (Token == "GetInstanceWord")
            {
                if (Unlit) return false;
                for (char Expected : {'(', ')'})
                {
                    while (!Code.empty() && (Code.front() == ' ' || Code.front() == '\t'
                        || Code.front() == '\n' || Code.front() == '\r')) Code.remove_prefix(1);
                    if (Code.empty() || Code.front() != Expected) return false;
                    Code.remove_prefix(1);
                }
                Inputs.InstanceWord = true;
                continue;
            }
            auto* InputExtent = Token == "GetUV" || Token == "GetUVDx" || Token == "GetUVDy" ? &Inputs.UVs
                : Token == "GetColor" ? &Inputs.Colors : Token == "GetData" ? &Inputs.Data
                : Token == "GetValue" ? &Inputs.Values
                : IsVarying(Token) ? &Inputs.VaryingPacks
                : GraphInput(Token) ? &Inputs.GraphResources
                : Token == "GetPayload" || Token == "SetPayload" ? &Inputs.Payloads
                : Token == "SampleGrad" || Token == "SampleLevel" ? &Inputs.Textures : nullptr;
            if (InputExtent)
            {
                if (Geometry && (InputExtent == &Inputs.Payloads || Token == "GetUVDx" || Token == "GetUVDy" || Token == "SampleGrad")) return false;
                if (Geometry && (InputExtent==&Inputs.VaryingPacks || InputExtent==&Inputs.GraphResources)) return false;
                auto Tail = Code;
                auto Skip = [&Tail]() {
                    while (!Tail.empty() && (Tail.front() == ' ' || Tail.front() == '\t'
                        || Tail.front() == '\n' || Tail.front() == '\r')) Tail.remove_prefix(1);
                };
                Skip();
                if (!Tail.starts_with('(')) return false;
                Tail.remove_prefix(1);
                Skip();
                std::uint32_t Id = 0;
                const auto Start = Tail.size();
                while (!Tail.empty() && Tail.front() >= '0' && Tail.front() <= '9')
                {
                    if (!Id && Tail.size() != Start) return false;
                    Id = Id * 10 + (Tail.front() - '0');
                    // Encoding guard, independent of the much smaller device budgets.
                    if (Id >= UINT16_MAX) return false;
                    Tail.remove_prefix(1);
                }
                if (Start == Tail.size()) return false;
                Skip();
                const bool Arguments = InputExtent == &Inputs.Textures || InputExtent == &Inputs.GraphResources || Token == "SetPayload";
                if (!Tail.starts_with(Arguments ? ',' : ')')) return false;
                if constexpr (!std::is_same_v<TVisit,std::nullptr_t>) Visit(Token, Id);
                *InputExtent = std::max(*InputExtent, Id + 1);
                continue;
            }
            if (IsInternalSampler(Token) || Token.starts_with("SampleMaterial") || Token.starts_with("maho") || Token.starts_with("MahoPayload")
                || Token == "MahoSurfaceModel" || Token == "FSurfaceModel" || Token == "beginSurface"
                || ((Unlit || Geometry) && Token == "SetShadingModel")) return false;
            if (Token == "Params" || Token == "VisibleRows" || Token == "RasterData" || Token == "main"
                || Token.starts_with("materialPosition") || Token.starts_with("materialOpacity")
                || (Geometry && (Token == "return" || Token == "mp" || Token == "surf" || Token == "custom0"
                    || Token == "custom1" || Token == "program" || Token.starts_with("Page")))) return false;
            if (Unlit && (Token == "CameraPosition" || Token == "ScreenUV" || Token == "WorldTangent"
                || Token == "Normal" || Token == "Metallic" || Token == "Roughness"
                || Token == "FMaterialSurfaceOut" || Token == "MahoDefaultSurface")) return false;
            if (Token == "Opacity" || Token == "layout" || Token == "discard" || Token == "demote"
                || Token == "terminateInvocation" || Token == "InstanceId" || Token.starts_with("gl_")
                || Token.starts_with("PARAM_") || Token.starts_with("STATIC_") || Token.starts_with("uMaho")
                || Token.starts_with("SurfaceTexture") || Token == "SurfaceBase" || Token.starts_with("MahoGet")
                || Token.starts_with("image") || Token.starts_with("atomic") || Token.starts_with("texelFetch")
                || Token.starts_with("texture") || Token.starts_with("dFdx") || Token.starts_with("dFdy")
                || Token.starts_with("fwidth") || Token.starts_with("MahoSample")) return false;
        }
        return Depth == 0;
    }
}

// Trusted snippets. No view-dependent input is available to a silhouette.
// WPO writes offset in relative-world axes, after factory deformation.
// Coverage edits alpha after base texture sampling. Time is explicitly supplied
// by the caller, never read from a clock or advanced by recording a graph.
struct FMaterialSilhouette
{
    std::string WorldPositionOffset{};
    std::string Coverage{};
    float MaxDisplacement = 0; // Conservative per-axis bound used for culling.
    [[nodiscard]] bool Empty() const noexcept { return WorldPositionOffset.empty() && Coverage.empty(); }
    [[nodiscard]] FMaterialInputUsage Inputs() const noexcept
    {
        FMaterialInputUsage Result{};
        if (!MaterialExpressionDetail::Check(WorldPositionOffset, false, true, Result)
            || !MaterialExpressionDetail::Check(Coverage, false, true, Result)) return {};
        return Result;
    }
    [[nodiscard]] bool IsValid() const noexcept
    {
        FMaterialInputUsage Used{};
        return std::isfinite(MaxDisplacement)
            && (WorldPositionOffset.empty() ? MaxDisplacement == 0 : MaxDisplacement > 0)
            && MaterialExpressionDetail::Check(WorldPositionOffset, false, true, Used) && !Used.InstanceWord
            && MaterialExpressionDetail::Check(Coverage, false, true, Used);
    }
    bool operator==(const FMaterialSilhouette&) const = default;
};

// Canonical, one-based indices. Zero is the identity for unprogrammed rows.
// Each selected pipeline compiles its own immutable table before recording.
struct FMaterialSilhouettes
{
    std::vector<FMaterialSilhouette> Programs;
    bool operator==(const FMaterialSilhouettes&) const = default;

    [[nodiscard]] std::uint32_t Find(const FMaterialSilhouette& Value) const noexcept
    {
        if (Value.Empty()) return Value.IsValid() ? 0 : UINT32_MAX;
        const auto It = std::ranges::find(Programs, Value);
        return It == Programs.end() ? UINT32_MAX : static_cast<std::uint32_t>(It - Programs.begin()) + 1;
    }

    std::uint32_t Add(const FMaterialSilhouette& Value)
    {
        if (!Value.IsValid()) return UINT32_MAX;
        const auto Id = Find(Value);
        if (Id != UINT32_MAX) return Id;
        if (Programs.size() >= INT32_MAX) return UINT32_MAX;
        Programs.push_back(Value);
        return static_cast<std::uint32_t>(Programs.size());
    }

    [[nodiscard]] bool IsValid() const noexcept
    {
        if (Programs.size() > INT32_MAX) return false;
        for (const auto& Entry : Programs)
            if (Entry.Empty() || !Entry.IsValid()) return false;
        return true;
    }

    // Names and signatures are identical for camera, velocity and shadow
    // shaders. Keep UV0 raw. The sampled alpha already includes its transform.
    [[nodiscard]] FMaterialInputUsage Inputs() const noexcept
    {
        FMaterialInputUsage Result{};
        for (const auto& Program : Programs) Result.Include(Program.Inputs());
        return Result;
    }

    [[nodiscard]] std::string Glsl(FMaterialInputUsage Use = {}, std::string_view VertexDeclarations = {}) const
    {
        if (!IsValid()) return {};
        Use.Include(Inputs());
        std::string Library;
        const auto Declare = [&](std::string Name, std::uint32_t Count, std::string Vars)
        {
            Library += "\n#define MAHO_MATERIAL_" + Name + " " + std::to_string(Count) + "\n";
            if (Count) Library += Vars + "\n";
        };
        if (VertexDeclarations.empty())
        {
            Declare("UVS", Use.UVs, "vec2 mahoUV[MAHO_MATERIAL_UVS], mahoDx[MAHO_MATERIAL_UVS], mahoDy[MAHO_MATERIAL_UVS];");
            Declare("COLORS", Use.Colors, "vec4 mahoColor[MAHO_MATERIAL_COLORS];");
            Declare("DATA", Use.Data, "vec4 mahoData[MAHO_MATERIAL_DATA];");
            Library += R"glsl(
#define GetUV(i) vec2(mahoUV[i])
#define GetUVDx(i) vec2(mahoDx[i])
#define GetUVDy(i) vec2(mahoDy[i])
#define GetColor(i) vec4(mahoColor[i])
#define GetData(i) vec4(mahoData[i])
)glsl";
        }
        else Library += VertexDeclarations;
        Declare("VALUES", Use.Values, "vec4 mahoValue[MAHO_MATERIAL_VALUES];");
        Declare("TEXTURES", Use.Textures, "uint mahoTexture[MAHO_MATERIAL_TEXTURES];");
        Library += R"glsl(
#define GetValue(i) vec4(mahoValue[i])
#ifndef MAHO_SAMPLE_LEVEL
#define MAHO_SAMPLE_LEVEL(slot,coord,lod) textureLod(uMahoBindlessTextures[nonuniformEXT(slot)],(coord),(lod))
#endif
#ifndef MAHO_SAMPLE_GRAD
#define MAHO_SAMPLE_GRAD(slot,coord,gx,gy) textureGrad(uMahoBindlessTextures[nonuniformEXT(slot)],(coord),(gx),(gy))
#endif
#define SampleLevel(i,coord,lod) MAHO_SAMPLE_LEVEL(mahoTexture[i],coord,lod)
#define SampleGrad(i,coord,gx,gy) MAHO_SAMPLE_GRAD(mahoTexture[i],coord,gx,gy)
)glsl";
        std::string Vertex = "\nvec3 materialPosition(uint program, const vec3 world, const vec2 uv0, const float time) {\n"
            "    switch(program) {\n";
        // Coverage is evaluated at a raster sample. Expand the coordinate at
        // the call site only: vertex and compute libraries share this source.
        // Each 2x2 quadrant spans all four quartiles. The 4-pixel period also
        // preserves phase across aligned shadow pages and atlas tiles.
        const bool Ordered = std::ranges::any_of(Programs, [](const auto& P)
        {
            return P.Coverage.find("OrderedCoverage") != std::string::npos;
        });
        std::string Mask;
        if (Ordered)
        {
            Mask = R"glsl(
float mahoOrderedCoverage(float alpha,uvec2 p) {
    uint a=(p.x^p.y)&3u, b=p.y&3u;
    uint rank=((a&1u)<<3u)|((b&1u)<<2u)|(a&2u)|(b>>1u);
    return float(alpha>(float(rank)+.5)/16.);
}
#define OrderedCoverage(a) mahoOrderedCoverage((a),mahoSampleCell)
#define materialOpacity(id,a,uv,t) mahoRasterOpacity(id,a,uv,t,uvec2(gl_FragCoord.xy))
float mahoRasterOpacity(uint program, float alpha, const vec2 uv0, const float time, const uvec2 mahoSampleCell) {
)glsl";
        }
        else Mask = "\nfloat materialOpacity(uint program, float alpha, const vec2 uv0, const float time) {\n";
        Mask += "    switch(program) {\n";
        std::uint32_t Id = 0;
        for (const auto& P : Programs)
        {
            const auto Label = "    case " + std::to_string(++Id) + "u: {\n";
            if (!P.WorldPositionOffset.empty())
            {
                Vertex += Label + "        vec3 offset=vec3(0.0);\n        {\n" + P.WorldPositionOffset
                    + "\n        }\n        float limit=uintBitsToFloat("
                    + std::to_string(std::bit_cast<std::uint32_t>(P.MaxDisplacement))
                    + "u);\n        return world+clamp(offset,vec3(-limit),vec3(limit));\n    }\n";
            }
            if (!P.Coverage.empty())
                Mask += Label + P.Coverage + "\n        return clamp(alpha,0.0,1.0);\n    }\n";
        }
        return Library + Vertex + "    default: return world;\n    }\n}\n" + Mask
            + "    default: return alpha;\n    }\n}\n" + (Ordered ? "#undef OrderedCoverage\n" : "");
    }
};

// The reflection record is portable across render profiles. Stage flags
// describe the actual use, so mutable shading data can be kept separate
// from immutable displacement and coverage dependencies.
// Source and compiled forms use the same value type. Compiled expressions
// contain physical input slots. Only live fields cross the rasterizer.
struct FMaterialVarying
{
    std::string Name;
    EMaterialInput Type{};
    std::string Expression;
    bool operator==(const FMaterialVarying&) const = default;
    [[nodiscard]] bool IsValid() const noexcept
    {
        return Type>=EMaterialInput::Float && Type<=EMaterialInput::Float4 && !Name.empty()
            && Expression.find_first_not_of(" \t\r\n")!=std::string::npos
            && Expression.find_first_of(";{}") == std::string::npos;
    }
};

namespace MaterialExpressionDetail
{
    struct FPlacement
    {
        std::uint32_t Pack = UINT32_MAX;
        std::string_view Mask;
    };

    // Never split one logical value across locations. Layout depends on
    // first live use, not on mesh channel IDs or spelling of field names.
    struct FVaryingLayout
    {
        std::uint32_t Packs = 0;
        unsigned Lane = 4;
        [[nodiscard]] FPlacement Add(EMaterialInput Type) noexcept
        {
            const unsigned Width = unsigned(Type)-unsigned(EMaterialInput::Float)+1u;
            if (Lane + Width > 4u) { ++Packs; Lane = 0; }
            const auto Mask = std::string_view("xyzw").substr(Lane,Width);
            Lane += Width;
            return {Packs-1,Mask};
        }
    };
}

struct FMaterialBinding
{
    std::string Name{};
    EMaterialInput Type{};
    std::uint32_t Index{};
    bool Position{}, Coverage{}, Surface{}, Vertex{};
    bool operator==(const FMaterialBinding&) const = default;
    [[nodiscard]] bool IsGraphResource() const noexcept
    {
        return Type >= EMaterialInput::GraphTexture2D && Type <= EMaterialInput::GraphBuffer;
    }
    [[nodiscard]] bool IsValue() const noexcept
    {
        return Type >= EMaterialInput::Float && Type <= EMaterialInput::Float4;
    }
    [[nodiscard]] bool IsEditable() const noexcept { return IsValue() && (Surface || Vertex) && !Position && !Coverage; }
};

// Samples use explicit derivatives in shading or explicit LOD in any stage.
// The declared channels are owned by the row, not the shader permutation.
// In GPUDriven translucent bodies SetOpticalOpacity(float) sets a factor in
// [0,1] (default 1). This multiplies coverage only when compositing. The
// restricted unlit sprite dialect has no camera or optical output. Mesh
// programs, including unlit mesh models, use the full surface dialect.
struct FMaterialSurfaceProgram
{
    std::string Body{};
    FMaterialSilhouette Silhouette{};
    std::uint32_t TextureCount = 0;
    std::string Name{};
    std::vector<FMaterialBinding> Bindings{};
    std::vector<FMaterialVarying> Varyings{};
    // A static promise about requested outputs, independent of which
    // expressions were retained to compute them. Includes host defaults.
    ESurfaceOutput Outputs = ESurfaceOutput::All;
    bool operator==(const FMaterialSurfaceProgram&) const = default;
    [[nodiscard]] bool Supports(ESurfaceOutput Requested) const noexcept
    {
        return HasSurfaceOutputs(Outputs,Requested);
    }
    [[nodiscard]] const FMaterialBinding* Find(std::string_view Key) const noexcept
    {
        for (const auto& Item : Bindings) if (Item.Name == Key) return &Item;
        return nullptr;
    }
    // Reflection must still match the source at the attachment boundary,
    // including when a serialized or copied definition was edited by hand.
    [[nodiscard]] bool ValidBindings() const noexcept
    {
        if (Bindings.empty()) return true;
        if (Name.empty()) return false;
        const auto Matches = [](std::string_view Token, EMaterialInput Type)
        {
            using E = EMaterialInput;
            if (MaterialExpressionDetail::IsVarying(Token)) return false;
            if (auto Graph = MaterialExpressionDetail::GraphInput(Token)) return *Graph==Type;
            if (Token=="GetValue") return Type>=E::Float && Type<=E::Float4;
            if (Token=="GetColor") return Type==E::Color;
            if (Token=="GetData") return Type==E::Data;
            if (Token=="GetPayload" || Token=="SetPayload") return Type==E::Payload;
            if (Token=="SampleLevel" || Token=="SampleGrad") return Type==E::Texture2D;
            return Type==E::UV;
        };
        FMaterialInputUsage Requirements{};
        std::uint32_t NextResource = 0;
        for (const auto& Field : Bindings)
        {
            if (Field.IsGraphResource() && Field.Index!=NextResource++) return false;
            if (Field.Name.empty() || Find(Field.Name)!=&Field || Field.Type>EMaterialInput::GraphBuffer
                || !(Field.Surface || Field.Position || Field.Coverage || Field.Vertex)) return false;
            for (const auto& Other : Bindings)
            {
                if (&Other==&Field) break;
                if (Other.Index==Field.Index && (Other.Type==Field.Type
                    || (Other.IsValue() && Field.IsValue()))) return false;
            }
            bool Vertex = false;
            for (const auto& V : Varyings)
            {
                const auto Observe = [&](std::string_view Token, std::uint32_t Id) noexcept
                {
                    if (Field.Index==Id && Matches(Token,Field.Type)) Vertex = true;
                };
                if (!MaterialExpressionDetail::Check(V.Expression,false,true,Requirements,Observe)) return false;
            }
            if (Vertex!=Field.Vertex) return false;
            const auto CheckStage = [&](std::string_view Code, bool Geometry, bool Expected)
            {
                bool Present=false, WrongType=false;
                const auto Observe = [&](std::string_view Token, std::uint32_t Id) noexcept
                {
                    if (Field.Index!=Id) return;
                    if (Matches(Token,Field.Type)) Present=true;
                    else if (Field.IsGraphResource() && MaterialExpressionDetail::GraphInput(Token)) WrongType=true;
                };
                return MaterialExpressionDetail::Check(Code,false,Geometry,Requirements,Observe)
                    && !WrongType && Present==Expected;
            };
            if (!CheckStage(Silhouette.WorldPositionOffset,true,Field.Position)
                || !CheckStage(Silhouette.Coverage,true,Field.Coverage)
                || !CheckStage(Body,false,Field.Surface)) return false;
        }
        return Requirements.GraphResources==NextResource;
    }
    [[nodiscard]] static constexpr bool IsPortable(std::string_view Code, bool Unlit = false) noexcept
    {
        FMaterialInputUsage Used{};
        return MaterialExpressionDetail::Check(Code, Unlit, false, Used) && Used == FMaterialInputUsage{};
    }
    [[nodiscard]] FMaterialInputUsage Inputs() const noexcept
    {
        auto Result = Silhouette.Inputs();
        for (const auto& V : Varyings)
            if (!MaterialExpressionDetail::Check(V.Expression,false,true,Result)) return {};
        if (!MaterialExpressionDetail::Check(Body, false, false, Result)) return {};
        return Result;
    }
    [[nodiscard]] bool IsValid(bool Unlit = false) const noexcept
    {
        if (!Supports(Outputs)
            || (!Supports(ESurfaceOutput::Position) && !Silhouette.WorldPositionOffset.empty())
            || (!Supports(ESurfaceOutput::Coverage) && !Silhouette.Coverage.empty())
            || (!UsesAnySurfaceOutput(Outputs,ESurfaceOutput::Surface) && (!Body.empty() || !Varyings.empty())))
            return false;
        FMaterialInputUsage Used{};
        MaterialExpressionDetail::FVaryingLayout Layout;
        for (const auto& V : Varyings)
        {
            if (!V.IsValid() || Find(V.Name) || !MaterialExpressionDetail::Check(V.Expression,false,true,Used))
                return false;
            for (const auto& Other : Varyings)
            {
                if (&Other==&V) break;
                if (Other.Name==V.Name) return false;
            }
            if (Layout.Add(V.Type).Pack>=UINT16_MAX) return false;
        }
        if (Used.InstanceWord) return false; // The vertex interpolator stage has no flat object input.
        Used.Include(Silhouette.Inputs());
        return Silhouette.IsValid() && MaterialExpressionDetail::Check(Body, Unlit, false, Used)
            && Used.VaryingPacks==Layout.Packs && (!Used.GraphResources || !Bindings.empty())
            && TextureCount == Used.Textures && ValidBindings();
    }

};

// Alpha is straight coverage, independent of the lighting model. The same
// predicate is included by color, depth, CSM and VSM. Equality is covered.
inline constexpr std::string_view MaterialCoverage = R"glsl(
vec2 materialUV(vec2 uv, vec4 scaleOffset) {
    return uv * scaleOffset.xy + scaleOffset.zw;
}
bool materialCovered(float opacity, float cutoff) {
    return opacity >= cutoff;
}
)glsl";

// InstanceId is the internal material instance row used by the parameter ABI.
// It carries no scene object or draw identity and is unavailable to surface authors.
inline constexpr std::string_view MaterialSurfaceABI = R"glsl(
struct FMaterialPixelParams {
    vec3 WorldPos;
    vec3 WorldNormal;
    vec2 UV0;
    uint InstanceId;
    float Time;
    vec4 WorldTangent;
    vec3 CameraPosition;
    vec2 ScreenUV;
};
struct FMaterialSurfaceOut {
    vec3  BaseColor;
    vec3  Emissive;
    vec3  Normal;
    float Roughness;
    float Metallic;
    float Opacity;
};
FMaterialSurfaceOut MahoDefaultSurface() {
    FMaterialSurfaceOut s;
    s.BaseColor = vec3(1.0);
    s.Emissive  = vec3(0.0);
    s.Normal    = vec3(0.0, 0.0, 1.0);
    s.Roughness = 0.5;
    s.Metallic  = 0.0;
    s.Opacity   = 1.0;
    return s;
}
)glsl";

// Both the fixed sampler and bindless paths sample at the caller-provided
// gradients. Map channels are linear. The host selects sRGB formats on upload.
inline constexpr std::string_view MaterialSurfaceMaps = R"glsl(
void materialMaps(inout FMaterialSurfaceOut surf, inout float ao, vec4 tangent, vec4 baseMap,
                  vec3 ormMap, vec3 normalMap, vec3 emissionMap, bool hasORM, bool hasNormal) {
    surf.BaseColor *= baseMap.rgb;
    surf.Opacity *= baseMap.a;
    surf.Emissive *= emissionMap;
    if (hasORM) {
        vec3 orm = clamp(ormMap, 0.0, 1.0);
        ao *= orm.r;
        surf.Roughness = max(surf.Roughness * orm.g, 0.04);
        surf.Metallic *= orm.b;
    }
    vec3 n = normalize(surf.Normal);
    if (hasNormal) {
        vec3 t = tangent.xyz - n * dot(n,tangent.xyz);
        vec3 local = normalMap * 2.0 - 1.0;
        if (dot(t,t) > 1e-16 && dot(local,local) > 1e-16 && tangent.w != 0.) {
            t = normalize(t);
            n = normalize(mat3(t,cross(n,t)*sign(tangent.w),n) * local);
        }
    }
    surf.Normal = n;
}
)glsl";

inline constexpr std::string_view MaterialSurfaceSignature = R"glsl(
(in FMaterialPixelParams mp, vec2 uv, vec2 dx, vec2 dy,
 vec4 custom0, vec4 custom1, inout FMaterialSurfaceOut surf, inout float ao) {
)glsl";

inline void AppendMaterialVariant(std::string& Out, std::string_view Name, std::string_view Body)
{
    Out += "void ";
    Out += Name;
    Out += MaterialSurfaceSignature;
    Out += Body;
    Out += "\n}\n";
}

// Use a typed switch. The input order is chosen by the host (fixed profile
// indices in Forward, canonical body order for GPU-driven material rows).
inline void AppendMaterialCase(std::string& Out, const std::string& Index, std::string_view Name)
{
    Out += "    case " + Index + ": { float originalCoverage = surf.Opacity; ";
    Out += Name;
    Out += "(mp, uv, dx, dy, custom0, custom1, surf, ao); surf.Opacity = originalCoverage; break; }\n";
}
inline constexpr std::string_view MaterialFinishSurface = R"glsl(
    float n2 = dot(surf.Normal, surf.Normal);
    surf.Normal = n2 > 1e-16 ? surf.Normal * inversesqrt(n2) : normalize(mp.WorldNormal);
    surf.Roughness = clamp(surf.Roughness, 0.0, 1.0);
    surf.Metallic = clamp(surf.Metallic, 0.0, 1.0);
    ao = clamp(ao, 0.0, 1.0);
)glsl";
} // namespace Maho
