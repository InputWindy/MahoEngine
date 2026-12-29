// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <AssetCompiler/MaterialX.h>

#include <cmath>
#include <cstdio>
#include <string>
#include <string_view>

// Exercise the public offline API without an asset service, texture files or a GPU.
[[nodiscard]] inline bool MaterialXRegression()
{
    using namespace Maho;
    using namespace Maho::AssetCompiler;
    using namespace std::string_literals;
    bool Passed = true;
    FSurfaceDocument Doc;
    std::string Error;
    const auto Check = [&](bool Ok, const char* Case)
    {
        if (!Ok)
        {
            std::fprintf(stderr, "MaterialX regression [%s] %s\n", Case, Error.c_str());
            Passed = false;
        }
        return Ok;
    };
    const auto Accept = [&](const char* Case, std::string_view Xml)
    {
        return Check(CompileMaterialX(Xml, {}, Doc, Error) && Error.empty() && Doc.Program.IsValid()
            && Doc.Program.Name == "mat" && !Doc.Program.Body.empty(), Case);
    };
    const auto Reject = [&](const char* Case, std::string_view Xml)
    {
        const auto Before = Doc;
        Error.clear();
        Check(!CompileMaterialX(Xml, {}, Doc, Error) && !Error.empty()
            && Doc.Source.Surface == Before.Source.Surface && Doc.Program.Body == Before.Program.Body
            && Doc.Parameters.size() == Before.Parameters.size() && Doc.Textures.size() == Before.Textures.size(), Case);
    };
    const auto Surface = [](const std::string& Nodes, const std::string& Inputs)
    {
        return R"(<materialx version="1.39">)"s + Nodes
            + R"(<surface_unlit name="shader" type="surfaceshader" xpos="40">)" + Inputs
            + R"(</surface_unlit><surfacematerial name="mat" type="material">
                <input name="surfaceshader" type="surfaceshader" nodename="shader"/>
              </surfacematerial></materialx>)";
    };

    // The library defaults on these two ports are already in degrees.
    const auto Angle = [&](const std::string& Transform)
    {
        return Surface(R"(<texcoord name="uv" type="vector2">
              <input name="index" type="integer" value="1"/>
            </texcoord>)"s + Transform + R"(
            <extract name="x" type="float"><input name="in" type="vector2" nodename="p"/></extract>)",
            R"(<input name="emission" type="float" nodename="x"/>)");
    };
    if (Accept("place2d default rotation", Angle(R"(<place2d name="p" type="vector2">
            <input name="texcoord" type="vector2" nodename="uv"/>
            <input name="scale" type="vector2" value="2,3"/>
          </place2d>)")))
        Check(Doc.Program.Inputs().UVs == 2, "place2d UV channel");
    if (Accept("rotate2d default angle", Angle(R"(<rotate2d name="p" type="vector2">
            <input name="in" type="vector2" nodename="uv"/>
          </rotate2d>)")))
        Check(Doc.Program.Inputs().UVs == 2, "rotate2d UV channel");
    const auto Rotation = [&](const std::string& Unit)
    {
        return Angle(R"(<rotate2d name="p" type="vector2">
            <input name="in" type="vector2" nodename="uv"/>
            <input name="amount" type="float" value="30" unittype="angle" unit=")"s + Unit + R"("/>
          </rotate2d>)");
    };
    Accept("explicit angular units", Rotation("degree"));
    Reject("unsupported angular units", Rotation("radian"));

    // Emission is read before the color but a consumer can reference color first.
    // Reflection must match the actual slot and retain each interface default.
    const auto Graph = [](const std::string& Output)
    {
        return R"(<materialx version="1.38"><nodegraph name="G">
          <input name="gain" type="float" value="+0.75"/>
          <input name="tint" type="color3" value="0.5,0,1" colorspace="srgb_texture"/>
          <surface_unlit name="inner" type="surfaceshader">
            <input name="emission" type="float" interfacename="gain"/>
            <input name="emission_color" type="color3" interfacename="tint"/>
          </surface_unlit>
          <output name="shading" type="surfaceshader" nodename="inner" output=")"s + Output + R"("/>
        </nodegraph><surfacematerial name="mat" type="material">
          <input name="surfaceshader" type="surfaceshader" nodegraph="G" output="shading"/>
        </surfacematerial></materialx>)";
    };
    if (Accept("graph interface and explicit shader output", Graph("out")))
    {
        bool Gain = false, Tint = false;
        for (std::size_t I = 0; I < Doc.Parameters.size(); ++I)
        {
            const auto& P = Doc.Parameters[I];
            const auto* B = Doc.Program.Find(P.Name);
            if (!Check(B && B->Index == I && !P.Required, "parameter binding order")) continue;
            Gain |= P.Property == "G/gain" && B->Type == EMaterialInput::Float && P.Value[0] == .75f;
            Tint |= P.Property == "G/tint" && B->Type == EMaterialInput::Float3
                && std::abs(P.Value[0] - .21404114f) < 1e-6f && P.Value[1] == 0.f && P.Value[2] == 1.f;
        }
        Check(Gain && Tint && Doc.Parameters.size() == 2, "typed defaults and sRGB conversion");
    }
    Reject("unknown shader output inside graph", Graph("missing"));

    // A single-output node with an explicit 'out' and an implicit output has
    // one identity. A bad alias must still fail after the first reference.
    const auto Aliases = [&](const std::string& Output)
    {
        return Surface(R"(<image name="swatch" type="color3">
            <input name="file" type="filename" value="sample.png" colorspace="srgb_texture"/>
          </image><add name="sum" type="color3">
            <input name="in1" type="color3" nodename="swatch"/>
            <input name="in2" type="color3" nodename="swatch" output=")"s + Output + R"("/>
          </add>)", R"(<input name="emission_color" type="color3" nodename="sum"/>)");
    };
    if (Accept("single output aliases", Aliases("out")))
        Check(Doc.Textures.size() == 1 && Doc.Program.TextureCount == 1
            && Doc.Textures.front().Path == "sample.png" && Doc.Textures.front().SRGB, "single image binding");
    Reject("unknown image output", Aliases("missing"));

    Reject("double sign", Surface({}, R"(<input name="emission" type="float" value="+-0.25"/>)"));
    Reject("color default overflow", Surface(R"(<geompropvalue name="tint" type="color3">
          <input name="geomprop" type="string" value="paint"/>
          <input name="default" type="color3" colorspace="srgb_texture" value="1e30,1,1"/>
        </geompropvalue>)", R"(<input name="emission_color" type="color3" nodename="tint"/>)"));
    Reject("legacy parameter", Surface({}, R"(<parameter name="emission" type="float" value="0.25"/>)"));
    Reject("undeclared input type", Surface({}, R"(<input name="emission" value="0.25"/>)"));
    Reject("unknown input type", Surface({}, R"(<input name="emission" type="half" value="0.25"/>)"));
    Reject("channel override", Surface({},
        R"(<input name="emission_color" type="color3" value="1,0,0" channels="bgr"/>)"));
    Reject("unknown operation parameter", Surface({}, R"(<input name="unknown" type="float" value="0"/>)"));

    const auto Root = [](const std::string& Version, const std::string& Shader)
    {
        return "<materialx "s + Version + ">" + Shader + R"(<surfacematerial name="mat" type="material">
          <input name="surfaceshader" type="surfaceshader" nodename="S"/>
        </surfacematerial></materialx>)";
    };
    const std::string Plain = R"(<surface_unlit name="S" type="surfaceshader"/>)";
    const std::string Current = R"(version="1.39")";
    Reject("missing document version", Root({}, Plain));
    Reject("unsupported document version", Root(R"(version="1.37")", Plain));
    Reject("unsupported node version", Root(Current,
        R"(<surface_unlit name="S" type="surfaceshader" version="99.0"/>)"));
    Reject("extra attribute in place of an input", Root(Current,
        R"(<surface_unlit name="S" type="surfaceshader" emission="0.25"/>)"));
    Reject("undeclared node type", Root(Current, R"(<surface_unlit name="S"/>)"));
    Reject("custom implementation graph", Root(Current,
        R"(<nodegraph name="G" nodedef="ND_constant_color3"/>)" + Plain));
    Reject("implicit geometry binding", Surface({},
        R"(<input name="emission" type="float" value="0.5" defaultgeomprop="Nworld"/>)"));
    Reject("ambiguous property source", Surface(R"(
        <nodegraph name="G">
          <input name="gain" type="float" value="0.5"/>
          <constant name="local" type="float"><input name="value" type="float" interfacename="gain"/></constant>
          <output name="out" type="float" nodename="local"/>
        </nodegraph>
        <geompropvalue name="prop" type="float"><input name="geomprop" type="string" value="G/gain"/>
          <input name="default" type="float" value="0.5"/></geompropvalue>
        <add name="sum" type="float"><input name="in1" type="float" nodename="prop"/>
          <input name="in2" type="float" nodegraph="G" output="out"/></add>)",
        R"(<input name="emission" type="float" nodename="sum"/>)"));
    if (Accept("root scope", Surface(R"(
        <constant name="source" type="float"><input name="value" type="float" value="0.25"/></constant>
        <nodegraph name="G"><input name="gain" type="float" nodename="source"/>
          <constant name="source" type="float"><input name="value" type="float" value="0.75"/></constant>
          <constant name="local" type="float"><input name="value" type="float" interfacename="gain"/></constant>
          <output name="out" type="float" nodename="local"/></nodegraph>)",
        R"(<input name="emission" type="float" nodegraph="G" output="out"/>)")))
        Check(Doc.Program.Body.find("2.5e-01")!=std::string::npos,"root scope value");
    if (Accept("qualified graph", Root(Current + R"( namespace="ns")", R"(
        <nodegraph name="G"><constant name="a" type="float"><input name="value" type="float" value="0.25"/></constant>
          <output name="out" type="float" nodename="a"/></nodegraph>
        <nodegraph name="ns:G"><constant name="a" type="float"><input name="value" type="float" value="0.75"/></constant>
          <output name="out" type="float" nodename="a"/></nodegraph>
        <surface_unlit name="S" type="surfaceshader">
          <input name="emission" type="float" nodegraph="G" output="out"/></surface_unlit>)")))
        Check(Doc.Program.Body.find("7.5e-01")!=std::string::npos,"qualified graph value");
    if (Accept("unreachable emission", Root(Current, R"(
        <image name="t" type="color3"><input name="file" type="filename" value="absent.png"/></image>
        <standard_surface name="S" type="surfaceshader" nodedef="ND_standard_surface_surfaceshader_100">
          <input name="emission_color" type="color3" nodename="t"/></standard_surface>)")))
        Check(Doc.Textures.empty(),"zero emission should not load textures");
    Accept("recovery after invalid documents", Root(Current, Plain));
    return Passed;
}
