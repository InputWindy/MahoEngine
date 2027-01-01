// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <string>

namespace Maho::SurfaceTests
{
// Both single-output variants place their own image and scalar in slot zero.
inline std::string TwoImages(bool DynamicEmission)
{
    using namespace std::string_literals;
    return R"(<materialx version="1.39">
      <image name="T" type="color3"><input name="file" type="filename" value="base.png"/></image>
      <image name="E" type="color3"><input name="file" type="filename" value="glow.png"/></image>
      <geompropvalue name="gain" type="float">
        <input name="geomprop" type="string" value="power"/><input name="default" type="float" value="0"/>
      </geompropvalue>
      <geompropvalue name="F" type="float"><input name="geomprop" type="string" value="finish"/></geompropvalue>
      <geompropvalue name="N" type="vector3"><input name="geomprop" type="string" value="direction"/></geompropvalue>
      <standard_surface name="s" type="surfaceshader">
        <input name="base_color" type="color3" nodename="T"/>
        <input name="base" type="float" nodename="F"/>
        <input name="normal" type="vector3" nodename="N"/>
        <input name="specular_roughness" type="float" nodename="F"/>
        <input name="metalness" type="float" nodename="F"/>
        <input name="opacity" type="color3" value="0.5,0.5,0.5"/>
        <input name="emission_color" type="color3" nodename="E"/>
        <input name="emission" type="float" )"s
        + (DynamicEmission ? R"(nodename="gain"/>)" : R"(value="0"/>)") + R"(
      </standard_surface>
      <surfacematerial name="A" type="material">
        <input name="surfaceshader" type="surfaceshader" nodename="s"/>
      </surfacematerial>
    </materialx>)";
}
}
