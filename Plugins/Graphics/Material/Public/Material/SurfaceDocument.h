// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Asset/AssetTypes.h>
#include <Material/SurfaceCompiler.h>
#include <array>

namespace Maho
{
enum class EDocumentModel : std::uint8_t { Lit, Unlit };
enum class EDocumentBlend : std::uint8_t { Opaque, Translucent };

// Name is the program binding. Property is the external geometry or interface
// name, never a source-language identifier interpolated into shader code.
struct FSurfaceParameter
{
    std::string Name, Property;
    std::array<float,4> Value{};
    bool Required{};
};

// Offline translation owns the relative path. Cooking resolves it to a logical
// texture identity. The caller provides a compatible view at binding time.
struct FSurfaceTexture
{
    std::string Name, Path;
    FAssetGuid Guid{};
    bool SRGB{}, Clamp{}, Nearest{};
};

struct FSurfaceDocument
{
    FMaterialSource Source;
    FMaterialSurfaceProgram Program;
    EDocumentModel Model = EDocumentModel::Lit;
    EDocumentBlend Blend = EDocumentBlend::Opaque;
    std::vector<FSurfaceParameter> Parameters;
    std::vector<FSurfaceTexture> Textures;
};
} // namespace Maho
