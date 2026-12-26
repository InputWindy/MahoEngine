// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderScene/RenderSceneTypes.h>

#include <cstdint>

namespace Maho
{
struct FRenderFrameContext;
struct FRDGTextureHandle;
struct FRDGBufferHandle;

namespace Gameplay
{
/// Slots are project-defined, e.g. vertex/index streams or textures in a material.
/// Texture and buffer slots are independent. A zero asset GUID is invalid.
struct FRenderResourceKey
{
    FAssetGuid Asset{};
    std::uint32_t Slot = 0;

    constexpr bool operator==(const FRenderResourceKey&) const noexcept = default;
};

/// Optional driver-thread bridge. The host selects one frozen scene per graph.
/// Publish before binding resources. Bind only what this graph needs, once per
/// key and kind. Duplicate, invalid and foreign bindings fail without replacement.
/// Publishing and binding can throw on allocation failure. Lookup returns an
/// empty snapshot or handle on a miss. No asset loading or fallback is implied.
///
/// The framework clears the blackboard for each graph. Use these methods only
/// during declaration. Capture snapshots and handles by value in recording code,
/// declare all resource accesses to RDG and keep external resources alive through
/// GPU use. Never save a graph handle in the scene or reuse it on the next graph.
class FRenderSceneGraphics final
{
public:
    FRenderSceneGraphics() = delete;
    [[nodiscard]] static bool Publish(const FRenderFrameContext&, FRenderSceneSnapshot);
    [[nodiscard]] static FRenderSceneSnapshot FindScene(const FRenderFrameContext&) noexcept;

    [[nodiscard]] static bool BindTexture(const FRenderFrameContext&, FRenderResourceKey, FRDGTextureHandle);
    [[nodiscard]] static bool BindBuffer(const FRenderFrameContext&, FRenderResourceKey, FRDGBufferHandle);
    [[nodiscard]] static FRDGTextureHandle FindTexture(const FRenderFrameContext&, FRenderResourceKey) noexcept;
    [[nodiscard]] static FRDGBufferHandle FindBuffer(const FRenderFrameContext&, FRenderResourceKey) noexcept;
};
} // namespace Gameplay
} // namespace Maho
