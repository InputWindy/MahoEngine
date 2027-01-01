// Copyright (c) 2026 Maho Engine contributors.
#include "Compiler.h"

namespace Maho::AssetCompiler::Detail
{
std::string FTranslation::UV(unsigned Index, EPoint Point)
{
    const auto Key = BindingPrefix+"coord"+std::to_string(Index);
    Declare(Key,EMaterialInput::UV,Index);
    auto Code = "GetUV("+Key+")";
    if (Point==EPoint::Right) return "("+Code+"+GetUVDx("+Key+"))";
    if (Point==EPoint::Down) return "("+Code+"+GetUVDy("+Key+"))";
    return Code;
}

std::string FTranslation::Image(FCall& Call)
{
    if (Call.Point!=EPoint::Center) Reject(Call.Node,"dependent texture coordinates require additional derivatives");
    const auto Port = Call.Input("file");
    const auto File = Port->hasInterfaceName() ? InterfaceInput(Port) : Port;
    if (!File->hasValueString()) Reject(File,"requires a static filename");
    const auto& Path = File->getValueString();
    if (Path.empty() || Path.size()>1024 || Path.find_first_of("<>:\\\r\n")!=Path.npos
        || Path.front()=='/' || !File->getActiveFilePrefix().empty() || !Port->getActiveFilePrefix().empty())
        Reject(File,"expected a relative single-image asset path without prefixes");
    // The graph filename may describe the texture's encoding. The image
    // may do so too, but the view has only one decoding mode.
    const auto& Declared = Port->getActiveColorSpace();
    const auto& Color = File->hasColorSpace() ? File->getColorSpace() : Declared;
    if (File!=Port && (Port->hasColorSpace() || Call.Node->hasColorSpace())
        && Color!=Declared && !(IsLinear(Color) && IsLinear(Declared)))
        Reject(Port,"conflicting image and filename color spaces");
    const auto& Type = Call.Node->getType();
    const bool SRGB = Color=="srgb_texture";
    if ((!SRGB && !IsLinear(Color)) || (SRGB && !Type.starts_with("color")))
        Reject(File,"unsupported image color space " + Color);
    const auto Filter = Call.Uniform("filtertype");
    if (Filter!="linear" && Filter!="closest") Reject(File,"unsupported filter " + Filter);
    auto U = Call.Uniform("uaddressmode");
    auto V = Call.Uniform("vaddressmode");
    if (U!=V || (U!="periodic" && U!="clamp" && U!="constant"))
        Reject(Call.Node,"unsupported or asymmetric image addressing");
    const auto Field = BindingPrefix+"tex"+std::to_string(Result.Textures.size());
    const auto Coord = Call.Input("texcoord");
    std::string Center, Dx, Dy;
    const auto Source = Coord->hasNodeName() ? Connection(Coord) : nullptr;
    if (!Call.Node->getInput("texcoord") || (Source && Source->getCategory()=="texcoord"))
    {
        unsigned Index = 0;
        if (Source)
        {
            FCall TexCoord{Source,Definition(Source),EPoint::Center,{}};
            Index = TexCoord.Index("index");
            TexCoord.Finish();
        }
        // Do not quantize a sub-texel derivative by adding it to a large UV
        // and subtracting it again. Only transformed graphs need neighbors.
        Center = UV(Index,EPoint::Center);
        const auto Key = BindingPrefix+"coord"+std::to_string(Index);
        Dx = "GetUVDx("+Key+")";
        Dy = "GetUVDy("+Key+")";
    }
    else
    {
        Center = Read(Coord,EPoint::Center).Code;
        Dx = Read(Coord,EPoint::Right).Code+"-"+Center;
        Dy = Read(Coord,EPoint::Down).Code+"-"+Center;
    }
    Declare(Field,EMaterialInput::Texture2D);
    Result.Textures.push_back({Field,Path,{},SRGB,U!="periodic",Filter=="closest"});
    auto Sample = "SampleGrad("+Field+","+Center+","+Dx+","+Dy+")";
    Sample += std::array{"",".r",".rg",".rgb",""}[Width(Type)];
    if (U=="constant")
    {
        const auto Fallback = Read(Call.Input("default"),Call.Point).Code;
        const auto Outside = "any(lessThan("+Center+",vec2(0)))||any(greaterThan("+Center+",vec2(1)))";
        Sample = "(("+Outside+")?"+Fallback+":"+Sample+")";
    }
    else Call.Consumed.insert("default"); // With an assigned image all coordinates are in the texture domain.
    return Sample;
}

std::string FTranslation::Compute(FCall& C, const std::string& Output, const std::string& Type, bool& SameRGB)
{
    const auto& Op = C.Node->getCategory();
    const auto Get = [&](const std::string& Key) { return Read(C.Input(Key),C.Point).Code; };
    const auto Size = Width(Type);
    const auto Cast = [&](const std::string& Value) { return GLSL(Type)+"("+Value+")"; };
    if (Op=="image") return Image(C);
    if (Op=="constant") return Get("value");
    if (Op=="texcoord" && Type=="vector2") return UV(C.Index("index"),C.Point);
    if (Op=="geomcolor")
    {
        if (C.Point!=EPoint::Center) Reject(C.Node,"vertex color derivatives unavailable");
        const auto Index = C.Index("index");
        const auto Key = BindingPrefix+"color" + std::to_string(Index);
        Declare(Key,EMaterialInput::Color,Index);
        return "GetColor("+Key+")"+(Size==4 ? "" : Size==3 ? ".rgb" : ".r");
    }
    if (Op=="geompropvalue")
    {
        const auto Key = C.Uniform("geomprop");
        const bool Required = !C.Node->getInput("default");
        const auto Default = Numbers(C.Input("default"));
        return Parameter(Key,Type,Default,Required);
    }
    if (Op=="time") return "mp.Time";
    if (Op=="normal" || Op=="position" || Op=="viewdirection" || Op=="tangent" || Op=="bitangent")
    {
        if (C.Point!=EPoint::Center || C.Uniform("space")!="world") Reject(C.Node,"requires world-space surface coordinates");
        if (Op=="normal") return "normalize(mp.WorldNormal)";
        if (Op=="viewdirection") return "normalize(mp.WorldPos-mp.CameraPosition)";
        if (Op=="position") return "mp.WorldPos";
        if (Op=="tangent") return "normalize(mp.WorldTangent.xyz)";
        return "normalize(cross(mp.WorldNormal,mp.WorldTangent.xyz))*sign(mp.WorldTangent.w)";
    }
    if (Op=="normalmap")
    {
        if (C.Point!=EPoint::Center) Reject(C.Node,"normal derivatives unavailable");
        const auto N = Get("in");
        const auto Scale = Get("scale");
        const auto Z = Local("vector3","normalize(mp.WorldNormal)");
        const auto X = Local("vector3","mp.WorldTangent.xyz-"+Z+"*dot("+Z+",mp.WorldTangent.xyz)");
        const auto T = Local("vector3","normalize("+X+")");
        const auto L = Local("vector3","vec3((2.0*"+N+".xy-1.0)*"+Scale+",2.0*"+N+".z-1.0)");
        return "(dot("+X+","+X+")>1e-16&&mp.WorldTangent.w!=0.0&&dot("+N+","+N+")>0.0&&dot("+L+","+L+")>1e-16?"
               "normalize(mat3("+T+",cross("+Z+","+T+")*sign(mp.WorldTangent.w),"+Z+")*"+L+"):"+Z+")";
    }
    if (Op=="convert")
    {
        const auto In = C.Input("in");
        const auto N = Width(In->getType());
        const auto Value = Read(In,C.Point).Code;
        SameRGB = N==1 && Type=="color3";
        if (Size==3 && N==2) return Cast(Value+",0.0");
        if (Size==4 && N==2) return Cast(Value+",0.0,1.0");
        if (Size==4 && N==3) return Cast(Value+",1.0");
        if (Size<=N || N==1) return Cast(Value);
        Reject(C.Node,"unsupported channel expansion");
    }
    if (Op=="extract" || Op=="separate2" || Op=="separate3" || Op=="separate4")
    {
        const auto In = C.Input("in");
        unsigned Index = 0;
        if (Op=="extract") Index = C.Index("index");
        else
        {
            const auto Ports = C.Def->getActiveOutputs();
            while (Index<Ports.size() && Ports[Index]->getName()!=Output) ++Index;
        }
        if (Index>=Width(In->getType())) Reject(C.Node,"channel index out of range");
        return Read(In,C.Point).Code+"."+std::string(1,"xyzw"[Index]);
    }
    if (Op=="combine2" || Op=="combine3" || Op=="combine4")
    {
        std::string Args, First;
        SameRGB = Op=="combine3" && Type=="color3";
        for (const auto& In : C.Def->getActiveInputs())
        {
            // Each evaluated result has a unique local. Repeated references
            // to one scalar share it, including explicit 'out' aliases.
            const auto Arg = Get(In->getName());
            if (SameRGB)
            {
                if (First.empty()) First = Arg;
                SameRGB = In->getType()=="float" && Arg==First;
            }
            if (!Args.empty()) Args += ',';
            Args += Arg;
        }
        return Cast(Args);
    }
    if (Op=="mix")
    {
        const auto Bg=Get("bg"), Fg=Get("fg"), Factor=Get("mix");
        return "mix("+Bg+","+Fg+","+Factor+")";
    }
    if (Op=="clamp" || Op=="smoothstep")
    {
        const auto In=Get("in"), Low=Cast(Get("low")), High=Cast(Get("high"));
        if (Op=="clamp") return "clamp("+In+","+Low+","+High+")";
        // MaterialX tests the high endpoint first, even for reversed and
        // equal bounds. GLSL smoothstep alone leaves both cases undefined.
        std::string Args;
        for (unsigned I=0; I<Size; ++I)
        {
            auto Swizzle = Size==1 ? std::string{} : std::string(".")+"xyzw"[I];
            const auto X=In+Swizzle, L=Low+Swizzle, H=High+Swizzle;
            if (I) Args += ',';
            Args += "("+X+">="+H+"?1.0:("+X+"<="+L+"?0.0:smoothstep("+L+","+H+","+X+")))";
        }
        return Cast(Args);
    }
    if (Op=="ifgreater" || Op=="ifgreatereq" || Op=="ifequal")
    {
        const auto V=Get("value1"), W=Get("value2"), A=Get("in1"), B=Get("in2");
        return "(("+V+(Op=="ifequal" ? "==" : Op=="ifgreater" ? ">" : ">=")+W+")?"+A+":"+B+")";
    }
    if (Op=="invert") { const auto X=Get("in"); return "("+Get("amount")+"-"+X+")"; }
    if (Op=="contrast")
    {
        const auto X=Get("in"), Amount=Get("amount"), Pivot=Get("pivot");
        return "(("+X+"-"+Pivot+")*"+Amount+"+"+Pivot+")";
    }
    if (Op=="remap")
    {
        const auto X=Get("in"), L=Get("inlow"), H=Get("inhigh"), A=Get("outlow"), B=Get("outhigh");
        return "("+A+"+("+X+"-"+L+")/("+H+"-"+L+")*("+B+"-"+A+"))";
    }
    if (Op=="luminance")
    {
        const auto X=Get("in"), W=Get("lumacoeffs");
        const auto Y="dot("+X+".rgb,"+W+")";
        SameRGB = Type=="color3";
        return Size==4 ? "vec4(vec3("+Y+"),"+X+".a)" : Cast(Y);
    }

    if (Op=="rotate2d" || Op=="place2d")
    {
        const bool Place = Op=="place2d";
        const auto X = Get(Place ? "texcoord" : "in");
        const auto A = Local("float","radians("+Get(Place ? "rotate" : "amount")+")");
        const auto R = "mat2(cos("+A+"),-sin("+A+"),sin("+A+"),cos("+A+"))";
        if (!Place) return R+"*"+X;
        const auto Pivot=Get("pivot"), Scale=Get("scale"), Offset=Get("offset");
        const auto Order=C.Index("operationorder");
        if (Order==0) return R+"*(("+X+"-"+Pivot+")/"+Scale+")-"+Offset+"+"+Pivot;
        if (Order==1) return "("+R+"*("+X+"-"+Pivot+"-"+Offset+"))/"+Scale+"+"+Pivot;
        Reject(C.Node,"invalid place2d operation order");
    }
    if (Op=="atan2") { const auto Y=Get("iny"); return "atan("+Y+","+Get("inx")+")"; }
    for (auto [Name,Fn] : {std::pair{"absval","abs"},{"sin","sin"},{"cos","cos"},{"tan","tan"},
                          {"asin","asin"},{"acos","acos"},{"atan","atan"},{"sqrt","sqrt"},{"exp","exp"},
                          {"ln","log"},{"ceil","ceil"},{"floor","floor"},{"round","round"},{"sign","sign"},
                          {"magnitude","length"},{"normalize","normalize"}})
        if (Op==Name) return std::string(Fn)+"("+Get("in")+")";
    for (auto [Name,Symbol] : {std::pair{"add","+"},{"subtract","-"},{"multiply","*"},{"divide","/"}})
        if (Op==Name)
        {
            const auto A=Get("in1"), B=Get("in2");
            return "("+A+Symbol+B+")";
        }
    for (auto [Name,Fn] : {std::pair{"power","pow"},{"min","min"},{"max","max"},
                         {"modulo","mod"},{"dotproduct","dot"},{"crossproduct","cross"}})
        if (Op==Name)
        {
            const auto A=Get("in1"), B=Get("in2");
            return std::string(Fn)+"("+A+","+(Op=="power" ? Cast(B) : B)+")";
        }
    Reject(C.Node,"unsupported calculation node");
}
} // namespace Maho::AssetCompiler::Detail
