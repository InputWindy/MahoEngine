// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include <RHI/IRHI.h>

namespace Maho::HZB
{
// The host owns one pair per independent camera. Use Describe for both.
// Previous may be empty after a camera cut or resize. Submit a new history
// only after its producer has been accepted. RDG orders GPU accesses by handle.
// Keep images live until the last reader/writer retires.
struct FHistory
{
    FRHITextureHandle Previous{}, Current{};
    [[nodiscard]] static FRHITextureDesc Describe(FRHIExtent2D Extent) noexcept;
};

} // namespace Maho::HZB
