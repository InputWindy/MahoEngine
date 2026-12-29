// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/Surface.h>
#include <Material/SurfaceDocument.h>

#include <algorithm>
#include <cmath>
#include <span>
#include <string_view>

namespace Maho::GPUDriven
{
struct FSurfaceProperty
{
    std::string_view Property; // FSurfaceParameter::Property, in source component order.
    FShaderFloat4 Value{};
};

struct FSurfaceSample
{
    std::string_view Name; // FSurfaceTexture::Name, independent of the path or GUID.
    FSurfaceImage Image{};
};

// Construct a fresh row before attachment. The caller resolves texture identities
// and registers each image with the requested Clamp/Nearest sampler and SRGB
// decoding (or supplies already linear data). Handles follow FSurface lifetime
// rules. Failure leaves Out unchanged. No per-instance values live in Doc.
[[nodiscard]] inline bool BindSurfaceDocument(const FSurfaceDocument& Doc, FAssetGuid Material,
    std::span<const FSurfaceProperty> Properties, std::span<const FSurfaceSample> Samples,
    FSurface& Out, std::string& Error)
{
    Error.clear();
    const auto Fail = [&](std::string_view Reason, std::string_view Field = {})
    {
        Error = Doc.Program.Name + " / " + std::string(Reason);
        if (!Field.empty()) Error += " [" + std::string(Field) + "]";
        return false;
    };
    if (!Material.IsValid() || Doc.Model > EDocumentModel::Unlit || Doc.Blend > EDocumentBlend::Translucent
        || Doc.Program.Name.empty() || Doc.Program.Body.empty() || !Doc.Program.IsValid())
        return Fail("Invalid surface identity, model, blend or program");
    const auto Usage = Doc.Program.Inputs();
    if (Usage.OpticalOpacity != (Doc.Blend == EDocumentBlend::Translucent)
        || (Doc.Blend == EDocumentBlend::Opaque && !Doc.Program.Silhouette.Coverage.empty()))
        return Fail("Opacity and blend mode disagree");
    if (Doc.Parameters.size() != Usage.Values || Doc.Textures.size() != Usage.Textures)
        return Fail("Document fields do not match program bindings");
    for (const auto& P : Properties)
        if (P.Property.empty() || std::ranges::find(Doc.Parameters, P.Property, &FSurfaceParameter::Property) == Doc.Parameters.end()
            || std::ranges::count(Properties, P.Property, &FSurfaceProperty::Property) != 1)
            return Fail("Unknown or duplicate property", P.Property);
    for (const auto& S : Samples)
        if (std::ranges::find(Doc.Textures, S.Name, &FSurfaceTexture::Name) == Doc.Textures.end()
            || std::ranges::count(Samples, S.Name, &FSurfaceSample::Name) != 1)
            return Fail("Unknown or duplicate sample", S.Name);

    FSurface Row;
    Row.Material = Material;
    Row.Program = Doc.Program;
    Row.Model = Doc.Model == EDocumentModel::Unlit ? ESurfaceModel::Unlit : ESurfaceModel::DefaultLit;
    Row.Blend = Doc.Blend == EDocumentBlend::Translucent ? ESurfaceBlend::Translucent : ESurfaceBlend::Opaque;
    for (const auto& Param : Doc.Parameters)
    {
        const auto It = std::ranges::find(Properties, Param.Property, &FSurfaceProperty::Property);
        if (Param.Required && It == Properties.end()) return Fail("Missing required property", Param.Property);
        const auto& Value = It == Properties.end() ? Param.Value : It->Value;
        if (Param.Property.empty() || std::ranges::count(Doc.Parameters, Param.Property, &FSurfaceParameter::Property) != 1
            || std::ranges::count(Doc.Parameters, Param.Name, &FSurfaceParameter::Name) != 1
            || !std::ranges::all_of(Value, [](float V) { return std::isfinite(V); }) || !Row.Bind(Param.Name, Value))
            return Fail("Invalid parameter binding", Param.Name);
    }
    for (const auto& Texture : Doc.Textures)
    {
        const auto It = std::ranges::find(Samples, Texture.Name, &FSurfaceSample::Name);
        if (It == Samples.end()) return Fail("Missing texture", Texture.Name);
        if (std::ranges::count(Doc.Textures, Texture.Name, &FSurfaceTexture::Name) != 1
            || It->Image.BindlessIndex == KInvalidBindlessIndex || !Row.Bind(Texture.Name, It->Image))
            return Fail("Invalid texture binding", Texture.Name);
    }
    Out = std::move(Row);
    return true;
}
} // namespace Maho::GPUDriven
