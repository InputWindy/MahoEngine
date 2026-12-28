// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include <RHI/IRHI.h>
#include <cstdint>

namespace Maho::HZB
{
// The host owns one pair per independent camera. Use Describe for both.
// Previous may be empty after a camera cut or resize. Submit a new history
// only after its producer has been accepted. RDG orders GPU accesses by handle.
// Keep images live until the last reader/writer retires.
struct FHistory
{
    FRHITextureHandle Previous{}, Current{};
    FRHIExtent2D SourceExtent{}; // Required on import. Exact depth grid before padding.
    std::uint64_t SourceId{};    // Stable scene/view and coordinate space.

    // Derive a candidate from the last accepted value. Keep that value intact
    // on cancellation, rejection or failure. A target alias is invalid even
    // on cuts: the previous producer must remain available for a retry.
    [[nodiscard]] FHistory Prepare(FRHITextureHandle Target, FRHIExtent2D Grid,
                                   std::uint64_t Id, bool CameraCut = false) const noexcept
    {
        if (!Target.IsValid() || Target == Current || !Grid.Width || !Grid.Height) return {};
        const bool Reuse = !CameraCut && SourceId == Id && SourceExtent == Grid;
        return {Reuse ? Current : FRHITextureHandle{}, Target, Grid, Id};
    }
    [[nodiscard]] static FRHITextureDesc Describe(FRHIExtent2D Extent) noexcept;
    // Logical bytes of one complete R32F pyramid. Zero for invalid size or
    // overflow. A host retaining a pair must provision both before use.
    [[nodiscard]] static std::uint64_t RequiredBytes(FRHIExtent2D Extent) noexcept;
};

} // namespace Maho::HZB
