// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <cstdint>
#include <filesystem>

namespace Maho
{
class FWorkerPool;
class FTaskSystem;

namespace GraphicsValidation
{
// Empty Scene selects the embedded calibration scene. Reference is a separate,
// read-only directory of previously reviewed P6 images of the same resolution.
struct FOptions
{
    std::filesystem::path Scene, Reference, LinearReference;
    std::filesystem::path Output = "Saved/SceneReplay";
    std::uint32_t Width = 384, Height = 256, Frames = 16, ShadowPool = 32;
    std::uint32_t ShadowPageTarget = UINT32_MAX;
    bool RequireTimings = false;
    bool DeferRejections = false; // Control trace: same faults after the measured camera sequence.
    bool IsleMaterials = false, AnimateMaterials = false, LayeredMaterials = false;
    bool ProgramMaterials = false, SoftSun = false, CaptureHistory = false;
    bool IsleSky = false; // v1 manifest hemisphere colors on uncovered pixels
    bool SortedAlpha = false, SingleQueue = false, Temporal = false, LinearCasters = false;
};

// Single driver, headless, exclusive RHI device. Returns false on a failed
// image or status check. Setup and I/O errors can throw std::exception.
[[nodiscard]] bool Replay(const FOptions&, const FWorkerPool&, FTaskSystem&);
} // namespace GraphicsValidation
} // namespace Maho
