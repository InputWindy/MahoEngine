// Copyright (c) 2026 Maho Engine contributors.
#include "Compiler.h"

namespace Maho::AssetCompiler::Detail
{
void FTranslation::Surface(FCall& C)
{
    const auto& Op = C.Node->getCategory();
    const bool Unlit = Op=="surface_unlit", Open = Op=="open_pbr_surface";
    if (!Unlit && !Open && Op!="standard_surface") Reject(C.Node,"unsupported surface model");

    // Resolve the surface parameters for the target lighting model. Unsupported
    // layers are accepted only when their contribution is provably zero.
    auto& Code = Result.Source.Surface;
    const auto Get = [&](const std::string& Key) { return Read(C.Input(Key),EPoint::Center).Code; };
    const auto Disabled = [&](const std::string& Weight, const std::string& Prefix)
    {
        const auto P = C.Input(Weight);
        if (!P->hasValueString() || Numbers(P)[0]!=0.f) Reject(P,"unsupported active layer");
        for (const auto& In : C.Node->getInputs())
            if (In->getName().starts_with(Prefix)) C.Consumed.insert(In->getName());
    };
    const auto Opacity = C.Input(Open ? "geometry_opacity" : "opacity");
    if (!C.IsDefault(Opacity->getName()))
    {
        std::string Alpha;
        if (Opacity->getType()=="float") Alpha = Read(Opacity,EPoint::Center).Code;
        else
        {
            if (!Opacity->hasValueString()) Reject(Opacity,"a scalar alpha is required for blending");
            const auto RGB = Numbers(Opacity);
            if (RGB[0]!=RGB[1] || RGB[0]!=RGB[2]) Reject(Opacity,"colored opacity requires a different blend model");
            Alpha = Literal(Opacity)+".x";
        }
        Result.Blend = EDocumentBlend::Translucent;
        Code += "SetOpticalOpacity("+Alpha+");\n";
    }
    const auto Strength = C.Input(Open ? "emission_luminance" : "emission");
    const bool Dark = Strength->hasValueString() && Numbers(Strength)[0] == 0.f;
    const auto Emission = Read(Strength,EPoint::Center).Code;
    // A literal zero makes emission_color unreachable. An interface default
    // of zero remains overrideable, so it must retain the complete branch.
    if (Dark) C.Consumed.insert("emission_color");
    const auto Glow = Dark ? "vec3(0.0)"s : Get("emission_color");
    if (Unlit)
    {
        Result.Model = EDocumentModel::Unlit;
        Disabled("transmission","transmission_");
        Code += "surf.BaseColor="+Glow+"*"+Emission+";\nsurf.Emissive=vec3(0.0);\n";
        return;
    }

    Disabled(Open ? "coat_weight" : "coat","coat_");
    Disabled(Open ? "transmission_weight" : "transmission","transmission_");
    Disabled(Open ? "subsurface_weight" : "subsurface","subsurface_");
    if (Open)
    {
        Disabled("fuzz_weight","fuzz_");
        Disabled("thin_film_weight","thin_film_");
        C.Consumed.insert("geometry_coat_normal");
        C.Consumed.insert("geometry_coat_tangent");
    }
    else
    {
        Disabled("sheen","sheen_");
        Disabled("thin_film_thickness","thin_film_");
    }
    const auto IOR = Open ? "specular_ior" : "specular_IOR";
    if (!C.IsDefault(IOR))
    {
        const auto P = C.Input(IOR);
        if (!Options.AllowDefaultLitIOR || !P->hasValueString() || !(Numbers(P)[0]>0.f))
            Reject(P,"DefaultLit requires IOR 1.5; use an explicit source conversion or opt in for previews");
    }
    const auto Color = Get("base_color"), Weight = Get(Open ? "base_weight" : "base");
    const auto Metal = Get(Open ? "base_metalness" : "metalness"), Roughness = Get("specular_roughness");
    Code += "surf.BaseColor="+Color+"*"+Weight+";\nsurf.Emissive="+Glow+"*"+Emission+";\n";
    Code += "surf.Roughness="+Roughness+";\nsurf.Metallic="+Metal+";\n";
    const auto Normal = Open ? "geometry_normal" : "normal";
    if (C.Node->getInput(Normal))
    {
        const auto N = Get(Normal);
        Code += "surf.Normal=normalize("+N+");\n";
    }
}
} // namespace Maho::AssetCompiler::Detail
