// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderScene/RenderSceneTypes.h>

#include <cmath>
#include <span>
#include <type_traits>

namespace Maho::Gameplay
{
// Synchronous, borrowed inputs. One operation per (nonzero Object, Kind) in a
// batch. Removals must exist. When changing Origin, the producer supplies new
// relative coordinates for all affected proxies in this same batch.
struct FRenderSceneUpdate
{
    FVec3d Origin{};
    std::span<const FRenderProxy> Upserts;
    std::span<const FRenderProxyKey> Removals;
};

// Numeric and logical requirements are shared by all backend implementations.
[[nodiscard]] inline bool IsValidRenderProxy(const FRenderProxy& P) noexcept
{
    if (!P.Object || !P.VisibilityMask || !P.Intent.IsValid()
        || P.Payload.valueless_by_exception() || !P.RelativePosition.IsFinite()
        || !P.Scale.IsFinite() || !P.RelativeWorldAabb.IsValid()
        || !P.Rotation.IsFinite() || std::abs(P.Rotation.LengthSq() - 1) > 0.001f) { return false; }

    return std::visit([](const auto& V) noexcept
    {
        using T = std::decay_t<decltype(V)>;
        if constexpr (std::is_same_v<T, FSpriteProxy>)
        {
            return V.Texture.IsValid() && V.UV.IsFinite() && V.Tint.IsFinite();
        }
        else if constexpr (std::is_same_v<T, FLightProxy>)
        {
            return V.Kind <= ELightKind::Spot && V.Color.IsFinite()
                && std::isfinite(V.Intensity) && V.Intensity >= 0
                && std::isfinite(V.Range) && (V.Kind == ELightKind::Directional || V.Range > 0)
                && std::isfinite(V.OuterConeRad)
                && (V.Kind != ELightKind::Spot || (V.OuterConeRad > 0 && V.OuterConeRad < KPi / 2));
        }
        else if constexpr (std::is_same_v<T, FCameraProxy>)
        {
            return V.Projection <= ECameraProjection::Perspective
                && std::isfinite(V.NearPlane) && std::isfinite(V.FarPlane) && V.FarPlane > V.NearPlane
                && std::isfinite(V.OrthoHeight) && std::isfinite(V.VerticalFovRad)
                && (V.Projection == ECameraProjection::Orthographic ? V.OrthoHeight > 0
                    : V.NearPlane > 0 && V.VerticalFovRad > 0 && V.VerticalFovRad < KPi);
        }
        else if constexpr (std::is_same_v<T, FDecalProxy>)
        {
            return V.Material.IsValid() && V.HalfExtents.IsFinite()
                && V.HalfExtents.X > 0 && V.HalfExtents.Y > 0 && V.HalfExtents.Z > 0
                && V.Opacity >= 0 && V.Opacity <= 1;
        }
        else { return V.IsValid(); }
    }, P.Payload);
}

// Caller-side construction keeps control blocks and destructors out of the
// unloadable provider. The calling code must outlive all copies of its snapshots.
// Providers may invoke these only inside Apply, never retain them.
struct FRenderSceneAllocator
{
    std::shared_ptr<FRenderScenePacket> (*Packet)();
    std::shared_ptr<FRenderProxyPage> (*Page)();
};

class IRenderScene
{
public:
    // Atomic update. False leaves both the scene and published packet intact.
    // Unchanged input preserves pointer identity. Revisions start at one.
    // Each subsequent publication must describe exactly the changed and
    // moved keys since its predecessor via FRenderScenePacket::SetChanges.
    // A rejected update must not consume the previous change set.
    [[nodiscard]] bool Apply(const FRenderSceneUpdate& Update) noexcept
    {
        return ApplyUpdate(Update, {
            [] { return std::make_shared<FRenderScenePacket>(); },
            [] { return std::make_shared<FRenderProxyPage>(); }});
    }

    // Empty before the first successful Apply. Previously acquired packets are
    // readable concurrently and survive scene destruction and provider unload.
    [[nodiscard]] virtual FRenderSceneSnapshot Snapshot() const noexcept = 0;

protected:
    virtual ~IRenderScene() = default;
    virtual bool ApplyUpdate(const FRenderSceneUpdate&, const FRenderSceneAllocator&) noexcept = 0;
};

// Module RenderScene. Hold the lease through DestroyScene. Calls including taking
// a snapshot are serial on the startup thread, without reentry. Stop rejects new
// scenes and writes. Existing borrowers can still read and destroy their scenes.
class IRenderSceneService
{
public:
    [[nodiscard]] virtual IRenderScene* CreateScene(ESpaceDimType Dimension) noexcept = 0;
    virtual void DestroyScene(IRenderScene* Scene) noexcept = 0;
protected:
    virtual ~IRenderSceneService() = default;
};
} // namespace Maho::Gameplay
