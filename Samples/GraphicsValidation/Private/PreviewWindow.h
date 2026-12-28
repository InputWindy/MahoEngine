// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include "EditorCamera.h"

#include <Input/IInputFrames.h>
#include <Window/IWindow.h>

namespace Maho::GraphicsValidation
{
// The preview owns the main window and drives the input timeline. Call on
// the host thread and release the renderer before destroying the window.
class FPreviewWindow final
{
public:
    static constexpr unsigned Width = 1440, Height = 960;

    FPreviewWindow() = default;
    FPreviewWindow(const FPreviewWindow&) = delete;
    FPreviewWindow& operator=(const FPreviewWindow&) = delete;
    ~FPreviewWindow();

    void Open();
    [[nodiscard]] HAL::FWindowSurface AcquireSurface();
    // False requests exit. The native window stays alive until Close.
    [[nodiscard]] bool Poll(FCameraInput& Out);
    // Last polled metrics, empty after close or loss of the main window.
    [[nodiscard]] HAL::FWindowMetrics Metrics() const noexcept;
    [[nodiscard]] bool Drawable() const noexcept;
    [[nodiscard]] int TakePreset() noexcept; // 1..9 -> 0..8, 0 -> 9, no input -> -1
    void SetSize(int ClientWidth, int ClientHeight);
    void SetTitle(std::string_view Title);
    // False means the presentation owner must finish releasing its lease.
    // Keep pumping and retry. All other failures are reported by exception.
    [[nodiscard]] bool Close();

private:
    void ReleasePointer();
    TServiceLease<IWindow> Windows;
    TServiceLease<IInputFrames> Frames;
    HAL::FWindowId Id{};
    std::uint64_t Cursor{};
    bool bPinned{}, bClosing{};
    int Preset = -1;
    std::vector<HAL::FWindowEvent> Events;
};
} // namespace Maho::GraphicsValidation
