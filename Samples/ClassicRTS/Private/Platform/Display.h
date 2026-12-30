#pragma once

#include <Input/IInputFrames.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{
class FWorkerPool;
class FTaskSystem;
} // namespace Maho

namespace Maho::Skirmish
{
// Destination in the 800 x 600 canvas. Source in atlas pixels, from top left.
struct FQuad
{
    float X, Y, W, H, U, V, SW, SH;
    bool Terrain{};
};

// Construct and drive on the engine thread. Destroy before gameplay and the
// worker pool. The atlas is borrowed only during construction.
class FDisplay final
{
  public:
    static constexpr unsigned CanvasWidth = 800, CanvasHeight = 600, AtlasSide = 8192;
    FDisplay(const FWorkerPool& Pool, unsigned Width, unsigned Height, std::string_view Title, bool bOffscreen,
             std::span<const std::uint8_t> AtlasRGBA, bool bResizeTest = false);
    ~FDisplay();
    FDisplay(const FDisplay&) = delete;
    FDisplay& operator=(const FDisplay&) = delete;

    // False on close. Input is borrowed until the next Poll. Mouse position
    // and delta, including individual pointer events, use canvas units.
    [[nodiscard]] bool Poll();
    [[nodiscard]] bool ToggleFullscreen();
    [[nodiscard]] bool SelectTerrain(int Index);
    void AddTerrain(int Index, unsigned Width, unsigned Height, std::span<const std::uint8_t> Pixels);
    [[nodiscard]] const FInputFrame& Input() const noexcept;
    // Points in the black bars stay outside the logical canvas.
    static void MapInput(FInputFrame& Frame, unsigned PixelWidth, unsigned PixelHeight);

    // Caller advances Tasks once per frame. False means a recoverable surface
    // change skipped presentation. The next Poll handles resizing.
    [[nodiscard]] bool Present(FTaskSystem& Tasks, std::span<const FQuad> Quads);
    // Offscreen only, after a successful Present. Tightly packed sRGB RGBA8.
    [[nodiscard]] std::vector<std::uint8_t> Readback();

  private:
    struct FImpl;
    std::unique_ptr<FImpl> Impl;
};
} // namespace Maho::Skirmish
