// Copyright (c) 2026 Maho Engine contributors.
#include "Compiler.h"

namespace Maho::AssetCompiler::Detail
{
void FTranslation::Surface(FCall& C)
{
    const auto& Op = C.Node->getCategory();
    const bool Unlit = Op=="surface_unlit", Open = Op=="open_pbr_surface";
    if (!Unlit && !Open && Op!="standard_surface") Reject(C.Node,"unsupported surface model");
    using E = ESurfaceOutput;
    const auto Need = [&](E Output) { return UsesAnySurfaceOutput(Outputs, Output); };
    if (Unlit && Outputs!=E::Surface && Need(E::Emissive | E::Metallic | E::Roughness | E::Normal))
        Reject(C.Node,"unlit exposes BaseColor and OpticalOpacity only");

    // Resolve the surface parameters for the target lighting model. Unsupported
    // layers are accepted only when their contribution is provably zero.
    auto& Code = Result.Source.Surface;
    const auto Get = [&](const std::string& Key) { return Read(C.Input(Key),EPoint::Center).Code; };
    // Only a literal on the weight port proves a color is unreachable.
    // A connection can expose an override even if its current default is zero.
    const auto FixedZero = [](const FInput& P) { return P->hasValueString() && Numbers(P)[0] == 0.f; };
    const auto Disabled = [&](const std::string& Weight, const std::string& Prefix)
    {
        const auto P = C.Input(Weight);
        if (!FixedZero(P)) Reject(P,"unsupported active layer");
        for (const auto& In : C.Node->getInputs())
            if (In->getName().starts_with(Prefix)) C.Consumed.insert(In->getName());
    };
    const auto Opacity = C.Input(Open ? "geometry_opacity" : "opacity");
    if (Need(E::OpticalOpacity) && !C.IsDefault(Opacity->getName()))
    {
        std::string Alpha;
        if (Opacity->getType()=="float") Alpha = Read(Opacity,EPoint::Center).Code;
        else if (Opacity->hasValueString())
        {
            const auto RGB = Numbers(Opacity);
            if (RGB[0]!=RGB[1] || RGB[0]!=RGB[2]) Reject(Opacity,"colored opacity requires a different blend model");
            Alpha = Literal(Opacity)+".x";
        }
        else
        {
            const auto RGB = Read(Opacity,EPoint::Center);
            if (!RGB.SameRGB) Reject(Opacity,"a scalar alpha is required for blending");
            Alpha = RGB.Code+".x";
        }
        Result.Blend = EDocumentBlend::Translucent;
        Code += "SetOpticalOpacity("+Alpha+");\n";
    }
    // Mark known inactive ports as handled without following their connections.
    // Definition still checks the port types and Finish still rejects unknown
    // active inputs. Feature layers and IOR keep their strict validation below.
    const auto Strength = C.Input(Open ? "emission_luminance" : "emission");
    const bool Emit = Need(Unlit ? E::BaseColor : E::Emissive);
    std::string Emission, Glow;
    C.Consumed.insert("emission_color");
    if (Emit)
    {
        const bool Dark = FixedZero(Strength);
        Emission = Read(Strength,EPoint::Center).Code;
        Glow = Dark ? "vec3(0.0)"s : Get("emission_color");
    }
    if (Unlit)
    {
        Result.Model = EDocumentModel::Unlit;
        Disabled("transmission","transmission_");
        if (Emit) Code += "surf.BaseColor="+Glow+"*"+Emission+";\nsurf.Emissive=vec3(0.0);\n";
        if (Code.empty()) Code = "{}\n"; // The selected opacity has its default value.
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
    const auto Selected = [&](E Output, const std::string& Key)
    {
        const auto P = C.Input(Key);
        return Need(Output) ? Read(P,EPoint::Center).Code : std::string{};
    };
    const auto Albedo = C.Input("base_color");
    const auto Weight = C.Input(Open ? "base_weight" : "base");
    std::string Base;
    if (Need(E::BaseColor))
    {
        if (FixedZero(Weight)) Base = "vec3(0.0)";
        else
        {
            Base = Read(Albedo,EPoint::Center).Code;
            Base += "*" + Read(Weight,EPoint::Center).Code;
        }
    }
    const auto Metal = Selected(E::Metallic,Open ? "base_metalness" : "metalness");
    const auto Roughness = Selected(E::Roughness,"specular_roughness");
    if (Need(E::BaseColor)) Code += "surf.BaseColor="+Base+";\n";
    if (Emit) Code += "surf.Emissive="+Glow+"*"+Emission+";\n";
    if (Need(E::Roughness)) Code += "surf.Roughness="+Roughness+";\n";
    if (Need(E::Metallic)) Code += "surf.Metallic="+Metal+";\n";
    const auto Normal = Open ? "geometry_normal" : "normal";
    C.Consumed.insert(Normal);
    if (Need(E::Normal) && C.Node->getInput(Normal))
    {
        const auto N = Get(Normal);
        Code += "surf.Normal=normalize("+N+");\n";
    }
    if (Code.empty()) Code = "{}\n"; // No override for the selected host defaults.
}
} // namespace Maho::AssetCompiler::Detail
