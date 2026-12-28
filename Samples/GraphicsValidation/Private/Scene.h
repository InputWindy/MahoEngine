// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GraphicsValidation/SceneReplay.h>
#include <GPUDriven/View.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace Maho::GraphicsValidation
{
using FClock = std::chrono::steady_clock;
using FImage = std::vector<std::byte>;
using FCount = std::uint32_t;
inline double Elapsed(FClock::time_point Start)
{
    return std::chrono::duration<double, std::milli>(FClock::now()-Start).count();
}
inline void Require(bool Test, const char* Why)
{
    if (!Test) throw std::runtime_error(Why);
}
struct FCamera
{
    FCount Id{};
    std::string Name;
    FShaderFloat3 Eye{0,0,1};
    float Near = .1f, Far = 10.f;
    FShaderMatrix4 VP = FVertexObjectData::Identity;
    // Camera, rotation, projection and the coordinate system stay in sync.
    [[nodiscard]] FCamera Translated(float X) const
    {
        auto Out = *this;
        Out.Eye[0] += X;
        for (unsigned I = 0; I < 4; ++I) Out.VP[I+12] -= X*VP[I];
        return Out;
    }
};

struct FDelivery
{
    std::uint64_t Vertices{}, Indices{}, TextureBytes{};
    std::array<std::uint64_t,3> Triangles{};
    FCount Srgb{}, Casters{}, Masked{}, Translucent{}, Unlit{};
    FCount Rows{};
};

class FScene
{
public:
    explicit FScene(IRHI& RHI) : Device(RHI) {}
    FScene(const FScene&) = delete;
    FScene& operator=(const FScene&) = delete;
    ~FScene();
    void Load(const FOptions&);

    IRHI& Device;
    std::vector<GPUDriven::FSurfaceImage> Images;
    std::vector<GPUDriven::FSurface> Materials;
    std::vector<FCamera> Cameras;
    std::shared_ptr<const GPUDriven::FScene> Geometry;
    std::shared_ptr<const GPUDriven::FHierarchy> Hierarchy;
    FDelivery Delivery;
};
} // namespace Maho::GraphicsValidation
