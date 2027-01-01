// Copyright (c) 2026 Maho Engine contributors.
#include "Instructions.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <set>

namespace Maho::Compute::Expr
{
using namespace Detail;

bool Detail::Calculate(const FInstruction& I, const FValue& A, const FValue& B, FValue& Value)
{
    Value.Width = I.Width;
    if (I.Op == EOp::Length || I.Op == EOp::Dot)
    {
        float Sum = 0;
        const auto& Other = I.Op == EOp::Length ? A : B;
        for (unsigned K=0; K<A.Width; ++K) Sum += A.Data[K]*Other.Data[K];
        Value.Data[0] = I.Op == EOp::Length ? std::sqrt(Sum) : Sum;
        return std::isfinite(Value.Data[0]);
    }
    for (unsigned K=0; K<I.Width; ++K)
    {
        const auto X = A.Data[A.Width == 1 ? 0 : K];
        const auto Y = B.Data[B.Width == 1 ? 0 : K];
        auto& V = Value.Data[K];
        switch (I.Op)
        {
        case EOp::Abs: V=std::abs(X); break;
        case EOp::Saturate: V=std::clamp(X,0.f,1.f); break;
        case EOp::Sqrt: if (X < 0) return false; V=std::sqrt(X); break;
        case EOp::Add: V=X+Y; break;
        case EOp::Sub: V=X-Y; break;
        case EOp::Mul: V=X*Y; break;
        case EOp::Div: if (Y == 0) return false; V=X/Y; break;
        case EOp::Min: V=std::min(X,Y); break;
        case EOp::Max: V=std::max(X,Y); break;
        default: return false;
        }
        if (!std::isfinite(V)) return false;
    }
    return true;
}

bool FProgram::Evaluate(std::span<const FValue> Args, std::span<FValue> Results, std::string& Error) const
{
    FWorkspace Scratch;
    return Evaluate(Args,Results,Scratch,Error);
}

bool FProgram::Evaluate(std::span<const FValue> Args, std::span<FValue> Results,
                        FWorkspace& Scratch, std::string& Error) const
{
    Error.clear();
    if (!Code || Args.size() != Inputs().size() || Results.size() != Outputs().size())
        return Fail(Error,"Invalid program or value count");
    std::array<FValue,48> Local;
    auto* Values=Local.data();
    if (Code->Steps.size() > Local.size())
    {
        if (Scratch.Registers.size() < Code->Steps.size()) Scratch.Registers.resize(Code->Steps.size());
        Values=Scratch.Registers.data();
    }
    for (std::size_t N=0; N<Code->Steps.size(); ++N)
    {
        const auto& I = Code->Steps[N];
        auto& V = Values[N];
        // A workspace can be reused by an unrelated program of different widths.
        if (Values != Local.data()) V = {};
        if (I.Op == EOp::Input)
        {
            V = Args[I.A];
            if (V.Width != I.Width || !std::all_of(V.Data.begin(), V.Data.begin()+I.Width,
                [](float X){return std::isfinite(X);}))
                return Fail(Error,"Invalid value for " + Inputs()[I.A].Name);
        }
        else if (I.Op == EOp::Literal) V = I.Literal;
        else if (!Calculate(I,Values[I.A],Values[I.B],V))
            return Fail(Error,"Invalid numeric domain at instruction " + std::to_string(N));
    }
    for (std::size_t N=0; N<Results.size(); ++N) Results[N] = Values[Code->Results[N]];
    return true;
}

namespace
{
std::string Literal(float X)
{
    char Buffer[64];
    auto End = std::to_chars(Buffer,Buffer+sizeof(Buffer),X,std::chars_format::scientific,
                             std::numeric_limits<float>::max_digits10).ptr;
    return std::string(Buffer,End);
}
std::string Type(unsigned Width) { return Width == 1 ? "float" : "vec" + std::to_string(Width); }
std::string Symbol(std::size_t N) { return "exprLocal" + std::to_string(N); }

std::string Operation(const FInstruction& I, const FCode& Code)
{
    auto X = Symbol(I.A);
    auto Y = Symbol(I.B);
    switch (I.Op)
    {
    case EOp::Abs: return "abs("+X+")";
    case EOp::Length: return "length("+X+")";
    case EOp::Sqrt: return "sqrt("+X+")";
    case EOp::Saturate: return "clamp("+X+",0.0,1.0)";
    case EOp::Add: return X+"+"+Y;
    case EOp::Sub: return X+"-"+Y;
    case EOp::Mul: return X+"*"+Y;
    case EOp::Div: return X+"/"+Y;
    case EOp::Dot: return "dot("+X+","+Y+")";
    case EOp::Min:
    case EOp::Max:
        if (Code.Steps[I.A].Width != I.Width) X=Type(I.Width)+"("+X+")";
        if (Code.Steps[I.B].Width != I.Width) Y=Type(I.Width)+"("+Y+")";
        return (I.Op == EOp::Min ? "min(" : "max(")+X+","+Y+")";
    default: return {};
    }
}
bool ValidHostCode(const std::string& Text)
{
    return Text.find_first_not_of(" \r\n\t") != std::string::npos &&
           Text.find_first_of(";{}#") == std::string::npos && Text.find('\0') == std::string::npos &&
           Text.find("exprLocal") == std::string::npos;
}
}

bool FProgram::EmitGLSL(std::span<const FBinding> Bindings, std::span<const std::string> Destinations,
                        std::string& Body, std::string& Error) const
{
    Error.clear();
    if (!Code || Destinations.size() != Outputs().size() || Bindings.size() != Inputs().size())
        return Fail(Error,"Incorrect GLSL binding count");
    std::set<std::string_view> Unique;
    for (const auto& Dest : Destinations)
        if (!ValidHostCode(Dest) || !Unique.insert(Dest).second) return Fail(Error,"Invalid GLSL destination");
    std::string Text = "{\n";
    for (std::size_t N=0; N<Code->Steps.size(); ++N)
    {
        const auto& I = Code->Steps[N];
        std::string RHS;
        if (I.Op == EOp::Input)
        {
            const auto& In = Inputs()[I.A];
            const auto It = std::find_if(Bindings.begin(),Bindings.end(),[&](const auto& B){return B.Name == In.Name;});
            if (It == Bindings.end() || It->Width != In.Width || It->Semantic != In.Semantic || !ValidHostCode(It->Code))
                return Fail(Error,"Invalid GLSL binding for " + In.Name);
            RHS = "(" + It->Code + ")";
        }
        else if (I.Op == EOp::Literal) RHS = Literal(I.Literal);
        else RHS = Operation(I,*Code);
        Text += Type(I.Width) + " " + Symbol(N) + "=" + RHS + ";\n";
    }
    for (std::size_t N=0; N<Destinations.size(); ++N)
        Text += Destinations[N] + "=" + Symbol(Code->Results[N]) + ";\n";
    Body = std::move(Text);
    Body += "}\n";
    return true;
}
}
