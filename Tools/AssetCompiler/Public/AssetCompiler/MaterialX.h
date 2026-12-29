// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Material/SurfaceDocument.h>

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

// Synchronous offline operation. Each invocation owns its working document.
// The input must be a self-contained UTF-8 document. Filenames stay unresolved.
// Failure preserves Out and sets Error. No GPU, window or service is required.
[[nodiscard]] bool CompileMaterialX(std::string_view Xml, const FMaterialXOptions& Options,
    FSurfaceDocument& Out, std::string& Error);
} // namespace Maho::AssetCompiler
