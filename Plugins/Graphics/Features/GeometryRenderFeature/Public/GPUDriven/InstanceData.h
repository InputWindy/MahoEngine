// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Material/VertexFactories/Standard.h>

namespace Maho::GPUDriven
{
// One raw word on the rigid object, shared by all its sections and views.
// The producer chooses the payload (for example packUnorm4x8 or a table
// index). This is not a stable object ID. Reinitialize on every new occupant.
// New object records read zero. Skin uses the same storage for a different
// purpose. Never set it on fixed factories or change a published CPU scene.
//
// In GPUDriven material Surface and Coverage expressions, GetInstanceWord()
// returns this uint. Direct raster, opaque visibility resolve and in-graph
// depth views read the same object row. Vertex expressions, Forward draws
// and standalone shadow caster coverage cannot access this stream. Masked
// coverage that reads the word has no previous-word history for motion.
struct FRigidInstanceWord
{
    static constexpr void Set(FVertexObjectData& Row, std::uint32_t Word) noexcept { Row.Padding[0] = Word; }
    [[nodiscard]] static constexpr std::uint32_t Get(const FVertexObjectData& Row) noexcept { return Row.Padding[0]; }

    // Read by Draw.ObjectIndex, never the compacted draw ID. For a compact
    // WriteRanges output, store at the zero-based index within that range.
    // Preserve the rest of the source record verbatim.
    static constexpr std::string_view Shader = R"glsl(
#define LoadInstanceWord(bufferName,objectIndex) uint(bufferName[(objectIndex)*36u+33u])
#define StoreInstanceWord(bufferName,objectIndex,value) bufferName[(objectIndex)*36u+33u] = uint(value)
)glsl";
};
static_assert(sizeof(FVertexObjectData) == 36 * sizeof(std::uint32_t)
    && offsetof(FVertexObjectData, Padding) == 33 * sizeof(std::uint32_t));
} // namespace Maho::GPUDriven
