// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RDG/IRDG.h>

namespace Maho::Shadow
{
// Positions and the reverse-Z [0,1] camera matrix use the same origin as
// the scene. Direction is light travel, opposite the direction to the sun.
struct FShadowView
{
    FShaderMatrix4 ViewProjection{};
    FShaderFloat3 Camera{};
    FShaderFloat3 Direction{0,0,-1};
    float MaterialTime = 0; // Same frozen sample as the camera's current geometry.
};

// Immutable device geometry. Use a single RDG service and device on their
// driver. Keep the packet, borrowed registrations, images, RDG lease and
// device alive until all consuming graphs retire. Destroy before shutdown.
// Imports track their own graph submission through RDG on the driver.
// Acceptance allows reuse but does not retire staging. No GPU waits.
class IShadowCasters
{
public:
    IShadowCasters() = default;
    IShadowCasters(const IShadowCasters&) = delete;
    IShadowCasters& operator=(const IShadowCasters&) = delete;
    virtual ~IShadowCasters() = default;

    // Only on loss. Release references without calling a dead device.
    virtual void OnDeviceFault() noexcept = 0;
};
} // namespace Maho::Shadow
