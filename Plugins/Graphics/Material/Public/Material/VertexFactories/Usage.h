// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Material/SurfaceProgram.h>

#include <map>

namespace Maho
{
// Build once per material library. Source semantic numbers are independent
// of both mesh storage and varying locations. A compiler with its own
// semantic declarations may call Add directly instead of parsing expressions.
class FMaterialVertexUsage
{
public:
    enum class EStage : unsigned { Position = 1, Coverage = 2, Surface = 4, Vertex = 8, All = 15 };
    struct FChannels
    {
        std::vector<std::uint32_t> UVs, Colors, Data;
        bool BaseUV = false;
    };

    void Add(std::string_view Semantic, std::uint32_t Index, EStage Stage = EStage::Surface)
    {
        auto* Stream = Semantic == "GetUV" || Semantic == "GetUVDx" || Semantic == "GetUVDy" ? &UVs
            : Semantic == "GetColor" ? &Colors : Semantic == "GetData" ? &Data : nullptr;
        if (!Stream) return; // textures and material constants belong to the row
        if (Index >= UINT16_MAX) { Valid = false; return; }
        (*Stream)[Index] |= static_cast<unsigned>(Stage);
    }

    void Include(std::string_view Body, EStage Stage = EStage::Surface)
    {
        FMaterialInputUsage Inputs{};
        if (!MaterialExpressionDetail::Check(Body, false, Stage != EStage::Surface, Inputs,
                [&](auto S, auto Index){ Add(S,Index,Stage); })) Valid = false;
    }
    void Include(const FMaterialSilhouette& Program)
    {
        Include(Program.WorldPositionOffset, EStage::Position);
        Include(Program.Coverage, EStage::Coverage);
    }
    void Include(const FMaterialSilhouettes& Table)
    {
        for (const auto& P : Table.Programs) Include(P);
    }
    void Include(const FMaterialSurfaceProgram& Program)
    {
        Include(Program.Silhouette);
        Include(Program.Body);
        for (const auto& V : Program.Varyings) Include(V.Expression,EStage::Vertex);
    }
    [[nodiscard]] bool IsValid() const noexcept { return Valid; }

    // UV0 already has an interpolator in the draw protocol. It is never
    // stored or interpolated twice, even when explicitly requested by name.
    [[nodiscard]] FChannels Channels(EStage Stage = EStage::All) const
    {
        FChannels Out;
        const auto Mask = static_cast<unsigned>(Stage);
        for (const auto& [Id, Bits] : UVs)
            if (Bits & Mask)
            {
                if (Id) Out.UVs.push_back(Id);
                else Out.BaseUV = true;
            }
        for (const auto& [Id, Bits] : Colors) if (Bits & Mask) Out.Colors.push_back(Id);
        for (const auto& [Id, Bits] : Data) if (Bits & Mask) Out.Data.push_back(Id);
        return Out;
    }

    // The compact local arrays are shared by WPO, coverage and surface
    // code. Generate literal slot/semantic pairs, not dynamic lookup loops.
    // Each stage reads just its own subset; WPO-only inputs never cross the
    // rasterizer. Pair adjacent UVs into a single four-component varying.
    [[nodiscard]] std::string Glsl() const
    {
        if (!Valid) return {};
        std::string S = "\n";
        const auto Declare = [&](const FSet& Set, std::string Kind, std::string Type, std::string Count)
        {
            const auto Length = std::to_string(Set.size());
            S += "#define MAHO_MATERIAL_" + Count + " " + Length + "\n";
            const std::string SlotName = Kind == "Color" ? "MAHO_COLOR_SLOT"
                : Kind == "UV" ? "MAHO_UV_SLOT" : "MAHO_DATA_SLOT";
            if (Set.empty())
            {
                S += "#define " + SlotName + "(i) 0u\n";
                return;
            }
            const auto Size = "[" + Length + "]";
            S += Type + " maho" + Kind + Size;
            if (Kind == "UV") S += ", mahoDx" + Size + ", mahoDy" + Size;
            S += ";\n";
            // Get* indices in a validated expression are numeric literals.
            // The sparse remap folds to a constant before shader optimization.
            std::string Index = "i";
            if (Set.rbegin()->first + 1u != Set.size())
            {
                S += "uint maho" + Kind + "Slot(uint key) {\n    switch (key) {\n";
                unsigned Slot = 0;
                for (const auto& Entry : Set)
                    S += "    case " + std::to_string(Entry.first) + "u: return " + std::to_string(Slot++) + "u;\n";
                S += "    default: return 0u;\n    }\n}\n";
                Index = "maho" + Kind + "Slot(uint(i))";
            }
            S += "#define " + SlotName + "(i) " + Index + "\n";
            // Expose values, never writable aliases. A visibility invocation
            // evaluates several vertices and their history in succession.
            S += "#define Get" + Kind + "(i) " + Type + "(maho" + Kind + "[" + Index + "])\n";
            if (Kind == "UV")
                S += "#define GetUVDx(i) vec2(mahoDx[" + Index + "])\n#define GetUVDy(i) vec2(mahoDy[" + Index + "])\n";
        };
        Declare(UVs,"UV","vec2","UVS");
        Declare(Colors,"Color","vec4","COLORS");
        Declare(Data,"Data","vec4","DATA");

        const auto Emit = [&](std::string Prefix, const FSet& Set, unsigned Mask, bool UV)
        {
            unsigned Slot = 0, Count = 0;
            S += "#define " + Prefix + "(F)";
            for (const auto& [Id, Bits] : Set)
            {
                if ((Bits & Mask) && (!UV || Id))
                {
                    S += " F(" + std::to_string(Slot) + "," + std::to_string(Id) + "u,"
                        + std::to_string(UV ? Count/2 : Count);
                    if (UV) S += Count % 2 ? ",zw" : ",xy";
                    S += ")";
                    ++Count;
                }
                ++Slot;
            }
            S += "\n#define " + Prefix + "_COUNT " + std::to_string(Count) + "\n";
        };
        const auto Select = [&](const std::string& Stage, unsigned Mask)
        {
            const auto Zero = UVs.find(0);
            S += "#define " + Stage + "_UV0 " + (Zero != UVs.end() && (Zero->second & Mask) ? "1\n" : "0\n");
            Emit(Stage+"_UV",UVs,Mask,true);
            Emit(Stage+"_COLOR",Colors,Mask,false);
            Emit(Stage+"_DATA",Data,Mask,false);
        };
        constexpr unsigned Position = static_cast<unsigned>(EStage::Position);
        constexpr unsigned Coverage = static_cast<unsigned>(EStage::Coverage);
        constexpr unsigned Surface = static_cast<unsigned>(EStage::Surface);
        constexpr unsigned Vertex = static_cast<unsigned>(EStage::Vertex);
        const auto HasCustom = [](const auto& Set) {
            return std::ranges::any_of(Set,[](const auto& Pair){ return (Pair.second & Vertex)!=0; });
        };
        if (HasCustom(UVs) || HasCustom(Colors) || HasCustom(Data))
        {
            S += "#ifdef MAHO_VARYING_RESOLVE\n";
            Select("MAHO_POSITION",Position|Vertex);
            S += "#else\n";
            Select("MAHO_POSITION",Position);
            S += "#endif\n";
        }
        else Select("MAHO_POSITION",Position);
        S += "#ifdef MAHO_DEPTH_MASKED\n";
        Select("MAHO_VERTEX",Position|Coverage);
        Select("MAHO_PIXEL",Coverage);
        S += "#else\n";
        Select("MAHO_VERTEX",Position|Coverage|Surface|Vertex);
        Select("MAHO_PIXEL",Coverage|Surface);
        S += "#endif\n";
        return S;
    }

private:
    using FSet = std::map<std::uint32_t, unsigned>;
    FSet UVs, Colors, Data;
    bool Valid = true;
};

namespace VertexChannels
{
// Include after the relevant factory's VFRead* declarations. No varying
// declarations are needed for raster routing, WPO or visibility resolve.
inline constexpr char Position[] = R"glsl(
#ifdef VF_CHANNEL_DIRECTORY
void mahoPositionRow(uvec2 vertex, vec2 uv0) {
#else
void mahoPositionInputs(uint vertex, vec2 uv0) {
#endif
#if MAHO_POSITION_UV0
    mahoUV[0] = uv0;
#endif
#define MAHO_LOAD_UV(s,k,i,p) mahoUV[s] = VFReadUV(vertex,k,uv0);
#define MAHO_LOAD_COLOR(s,k,i) mahoColor[s] = VFReadColor(vertex,k);
#define MAHO_LOAD_DATA(s,k,i) mahoData[s] = VFReadData(vertex,k);
    MAHO_POSITION_UV(MAHO_LOAD_UV)
    MAHO_POSITION_COLOR(MAHO_LOAD_COLOR)
    MAHO_POSITION_DATA(MAHO_LOAD_DATA)
#undef MAHO_LOAD_UV
#undef MAHO_LOAD_COLOR
#undef MAHO_LOAD_DATA
}
#ifdef VF_CHANNEL_DIRECTORY
void mahoPositionInputs(uint vertex, vec2 uv0) {
#if MAHO_POSITION_UV_COUNT || MAHO_POSITION_COLOR_COUNT || MAHO_POSITION_DATA_COUNT
    mahoPositionRow(VFChannelRow(vertex),uv0);
#else
    mahoPositionRow(uvec2(0),uv0);
#endif
}
#endif
)glsl";

inline constexpr char Interpolants[] = R"glsl(
#define MAHO_UV_PACKS ((MAHO_PIXEL_UV_COUNT+1)/2)
#if MAHO_PIXEL_UV_COUNT
layout(location=MAHO_FIRST_CHANNEL) MAHO_DIRECTION vec4 mahoPassUV[MAHO_UV_PACKS];
#endif
#if MAHO_PIXEL_COLOR_COUNT
layout(location=MAHO_FIRST_CHANNEL+MAHO_UV_PACKS) MAHO_DIRECTION vec4 mahoPassColor[MAHO_PIXEL_COLOR_COUNT];
#endif
#if MAHO_PIXEL_DATA_COUNT
layout(location=MAHO_FIRST_CHANNEL+MAHO_UV_PACKS+MAHO_PIXEL_COLOR_COUNT) MAHO_DIRECTION vec4 mahoPassData[MAHO_PIXEL_DATA_COUNT];
#endif
#ifdef MAHO_VARYING_PACKS
layout(location=MAHO_FIRST_CHANNEL+MAHO_UV_PACKS+MAHO_PIXEL_COLOR_COUNT+MAHO_PIXEL_DATA_COUNT)
    MAHO_DIRECTION vec4 mahoPassVarying[MAHO_VARYING_PACKS];
#endif
)glsl";

inline constexpr char Vertex[] = R"glsl(
void mahoVertexInputs(uint id, vec2 uv0) {
#if defined(VF_CHANNEL_DIRECTORY) && (MAHO_VERTEX_UV_COUNT || MAHO_VERTEX_COLOR_COUNT || MAHO_VERTEX_DATA_COUNT)
    uvec2 vertex = VFChannelRow(id);
#else
    uint vertex = id;
#endif
#if MAHO_VERTEX_UV0
    mahoUV[0] = uv0;
#endif
#define MAHO_LOAD_UV(s,k,i,p) mahoUV[s] = VFReadUV(vertex,k,uv0);
#define MAHO_LOAD_COLOR(s,k,i) mahoColor[s] = VFReadColor(vertex,k);
#define MAHO_LOAD_DATA(s,k,i) mahoData[s] = VFReadData(vertex,k);
    MAHO_VERTEX_UV(MAHO_LOAD_UV)
    MAHO_VERTEX_COLOR(MAHO_LOAD_COLOR)
    MAHO_VERTEX_DATA(MAHO_LOAD_DATA)
#undef MAHO_LOAD_UV
#undef MAHO_LOAD_COLOR
#undef MAHO_LOAD_DATA
#if (MAHO_PIXEL_UV_COUNT % 2)
    mahoPassUV[MAHO_UV_PACKS-1].zw = vec2(0);
#endif
#define MAHO_PASS_UV(s,k,i,p) mahoPassUV[i].p = mahoUV[s];
#define MAHO_PASS_COLOR(s,k,i) mahoPassColor[i] = mahoColor[s];
#define MAHO_PASS_DATA(s,k,i) mahoPassData[i] = mahoData[s];
    MAHO_PIXEL_UV(MAHO_PASS_UV)
    MAHO_PIXEL_COLOR(MAHO_PASS_COLOR)
    MAHO_PIXEL_DATA(MAHO_PASS_DATA)
#undef MAHO_PASS_UV
#undef MAHO_PASS_COLOR
#undef MAHO_PASS_DATA
}
)glsl";

inline constexpr char Pixel[] = R"glsl(
void mahoPixelInputs(vec2 uv0) {
#ifdef MAHO_VARYING_PACKS
    // Take derivatives before variant selection or any coverage discard.
    for (int i=0; i<MAHO_VARYING_PACKS; ++i) {
        mahoVarying[i] = mahoPassVarying[i];
        mahoVaryingDx[i] = dFdx(mahoPassVarying[i]);
        mahoVaryingDy[i] = dFdy(mahoPassVarying[i]);
    }
#endif
#if MAHO_PIXEL_UV0
    mahoUV[0]=uv0; mahoDx[0]=dFdx(uv0); mahoDy[0]=dFdy(uv0);
#endif
#define MAHO_MOVE_UV(s,k,i,p) mahoUV[s]=mahoPassUV[i].p; mahoDx[s]=dFdx(mahoUV[s]); mahoDy[s]=dFdy(mahoUV[s]);
#define MAHO_MOVE_COLOR(s,k,i) mahoColor[s] = mahoPassColor[i];
#define MAHO_MOVE_DATA(s,k,i) mahoData[s] = mahoPassData[i];
    MAHO_PIXEL_UV(MAHO_MOVE_UV)
    MAHO_PIXEL_COLOR(MAHO_MOVE_COLOR)
    MAHO_PIXEL_DATA(MAHO_MOVE_DATA)
#undef MAHO_MOVE_UV
#undef MAHO_MOVE_COLOR
#undef MAHO_MOVE_DATA
}
)glsl";
} // namespace VertexChannels
} // namespace Maho
