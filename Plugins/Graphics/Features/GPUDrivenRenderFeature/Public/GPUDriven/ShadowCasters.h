// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/VirtualGeometry.h>
#include <VirtualShadowMap/Types.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace Maho
{
class FRDGGraphView;
struct FRDGExecution;
class IRHIResources;
}

namespace Maho::GPUDriven
{
struct FScene;
struct FSurface;
namespace Private { struct FShadowObserver; }

// Immutable geometry relative to the scene origin. Create once per change,
// import during graph declaration on its driver thread. Import returns false
// on failure, leaving Out unchanged. An empty selection imports an empty value.
// The result and all imported handles belong only to the current graph.
// Keep the device, this object, masked albedo images and their registrations
// alive until all consuming graphs retire. Destroy on the render driver before
// shutting down the device. None of these calls waits for GPU completion.
class IShadowCasters
{
    // The driver tracks only a weak registration, never ownership of the
    // producer. Identity is stable from the first import through teardown.
    friend class FShadowRenderFeature;
    mutable std::shared_ptr<Private::FShadowObserver> Registration;

public:
    IShadowCasters() = default;
    IShadowCasters(const IShadowCasters&) = delete;
    IShadowCasters& operator=(const IShadowCasters&) = delete;
    virtual ~IShadowCasters() = default;
    // Only on device loss. Release CPU references without calling a dead device.
    virtual void OnDeviceFault() noexcept = 0;
    [[nodiscard]] virtual bool Import(FRDGGraphView& Graph, VirtualShadow::FPageGeometry& Out) const = 0;
    // The GPU Driven feature forwards Observe once per actually imported
    // producer. Serialize declaration, observation and destruction on the
    // driver. Keep the producer alive until observation and GPU retirement.
    // Independent users pass each execution on the same declaration driver
    // before the next import. No wait. Keep the RDG lease through teardown.
    virtual void Observe(const FRDGExecution&) const noexcept {}
};

// The optional sections bind the same object-space NanoMesh hierarchy
// as BuildNanoMeshTree, before expanding the source scene. Supply complete
// resident positions, indices, cluster records and UV0 for masks. NormalizedError
// and OneSided are camera policies and never affect shadow coverage.
// Each selected candidate may have either a DAG or authored LODs.
// Borrow scene and surface rows only during this synchronous call. Mask is
// independent of the camera mask. Authored LOD hints refer to a 1024-pixel
// reference view. NanoMesh uses world errors instead. Each directional level
// selects independently. Translucent sections do not cast. Deformed geometry
// and virtual cuts require a separate producer. The caller supplies the actual
// ShaderRead texture descriptions and matching live bindless slots. Rebuild
// and invalidate cached shadows when any contributing input changes.
// Returns null with Error on failure. Allocation exceptions may propagate.
[[nodiscard]] std::unique_ptr<IShadowCasters> CreateShadowCasters(IRHIResources& Device,
    const FScene& Scene, std::span<const FSurface> Surfaces, std::uint32_t Mask, std::string& Error,
    std::span<const FNanoSection> Sections = {});
} // namespace Maho::GPUDriven
