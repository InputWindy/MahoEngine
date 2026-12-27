// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <VirtualShadowMap/Types.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace Maho
{
class FRDGGraphView;
class IRHIResources;
}

namespace Maho::GPUDriven
{
struct FScene;
struct FSurface;

// Immutable geometry relative to the scene origin. Create once per change,
// import during graph declaration on its driver thread. Import returns false
// on failure, leaving Out unchanged. An empty selection imports an empty value.
// The result and all imported handles belong only to the current graph.
// Keep the device, this object, masked albedo images and their registrations
// alive until all consuming graphs retire. Destroy on the render driver before
// shutting down the device. None of these calls waits for GPU completion.
class IShadowCasters
{
public:
    virtual ~IShadowCasters() = default;
    // Only on device loss. Release CPU references without calling a dead device.
    virtual void OnDeviceFault() noexcept = 0;
    [[nodiscard]] virtual bool Import(FRDGGraphView& Graph, VirtualShadow::FPageGeometry& Out) const = 0;
};

// Borrow scene and surface rows only during this synchronous call. Mask is
// independent of the camera mask. Use the finest enabled LOD of selected rigid
// meshes and instances. Translucent sections do not cast. Deformed geometry
// and virtual cuts require a separate producer. The caller supplies the actual
// ShaderRead texture descriptions and matching live bindless slots. Rebuild
// and invalidate cached shadows when any contributing input changes.
// Returns null with Error on failure. Allocation exceptions may propagate.
[[nodiscard]] std::unique_ptr<IShadowCasters> CreateShadowCasters(IRHIResources& Device,
    const FScene& Scene, std::span<const FSurface> Surfaces, std::uint32_t Mask, std::string& Error);
} // namespace Maho::GPUDriven
