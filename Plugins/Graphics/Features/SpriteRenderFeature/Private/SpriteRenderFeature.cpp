// Copyright (c) 2026 Maho Engine contributors.
#include "Batch.h"

namespace Maho::Sprite
{
template<>
struct Detail::TLighting<FNoPlane>
{
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
    MAHO_END_SHADER_PARAMETERS()

    static constexpr std::string_view Code = "float SpriteVisibility() { return 1.0; }\n";
    static void Emit(std::string& Out) { Out += Code; }
    static void Hash(FMaterialHasher& H) noexcept { H.AppendText(Code); }
    static bool Prepare(const FRenderFrameContext&, FNoPlane, FParameters&) noexcept { return true; }
};

template class TBatchBackend<FNoPlane>;
} // namespace Maho::Sprite
