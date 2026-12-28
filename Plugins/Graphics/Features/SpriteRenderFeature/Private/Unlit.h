// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include "Batch.h"

namespace Maho::Sprite
{
template<>
struct Detail::TLighting<FNoPlane>
{
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
    MAHO_END_SHADER_PARAMETERS()

    static constexpr std::string_view Code = R"glsl(
vec3 SpriteWorld() { return vec3(gl_FragCoord.xy, 0.0); }
vec3 SpriteNormal() { return vec3(0, 0, 1); }
float SpriteVisibility(FMaterialPixelParams mp) { return 1.0; }
)glsl";
    static void Emit(std::string& Out) { Out += Code; }
    static void Hash(FMaterialHasher& H) noexcept { H.AppendText(Code); }
    static bool Prepare(const FRenderFrameContext&, FNoPlane, FParameters&) noexcept { return true; }
};
} // namespace Maho::Sprite
