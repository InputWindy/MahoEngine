// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Material/GeometryDeformation.h>

namespace Maho::AssetCompiler
{
struct FMaterialXOptions
{
    // Required for a document with more than one material.
    std::string Material;
    // Strict by default. A preview may explicitly accept DefaultLit's fixed
    // dielectric reflectance for a constant non-default source IOR.
    bool AllowDefaultLitIOR{};
};

// Explicit recipe for a single cook. A directory cook uses the same recipe
// for every .mtlx input. Use separate asset identities for coexisting variants.
struct FMaterialXVariant
{
    ESurfaceOutput Outputs = ESurfaceOutput::Surface;
    std::string Material;
    std::vector<Geometry::FDeformation> Deformations;
};

// Synchronous offline operation. Each invocation owns its working document.
// The input must be a self-contained UTF-8 document. Filenames stay unresolved.
// Failure preserves Out and sets Error. No GPU, window or service is required.
[[nodiscard]] bool CompileMaterialX(std::string_view Xml, const FMaterialXOptions& Options,
    FSurfaceDocument& Out, std::string& Error);

// Explicit offline specialization by Maho surface outputs. Surface selects
// the original complete program. Unlit maps its emission to BaseColor.
// Missing outputs are not evaluated, including optical opacity if omitted.
// Bind only the resulting document's fields, never another variant's slots.
// FCompileOptions::MaterialXVariant selects the same outputs in a production cook.
[[nodiscard]] bool CompileMaterialXOutputs(std::string_view Xml, const FMaterialXOptions& Options,
    ESurfaceOutput Outputs, FSurfaceDocument& Out, std::string& Error);
} // namespace Maho::AssetCompiler
