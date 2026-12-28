// Copyright (c) 2026 Maho Engine contributors.
#include "PreviewWindow.h"

#include <Core/Base/Platform.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace Maho::GraphicsValidation
{
namespace
{
[[noreturn]] void WindowError(const char* Operation, std::error_code Error)
{
    throw std::system_error(Error ? Error : std::make_error_code(std::errc::io_error), Operation);
}
}

FPreviewWindow::~FPreviewWindow()
{
    try
    {
        if (!Close())
            std::fputs("Preview surface still leased on shutdown\n", stderr);
    }
    catch (...)
    {
        std::fputs("Failed to release preview window on shutdown\n", stderr);
    }
}

void FPreviewWindow::Open()
{
    if (Id) throw std::logic_error("Preview window already open");
    Windows = GetWindow();
    Frames = GetInputFrames();
    if (!Windows || !Frames) throw std::runtime_error("Preview needs Window and Input");

    // Start after any previous session on the same input service.
    Cursor = 0;
    std::vector<FInputFrame> Previous;
    (void)Frames->ReadInputFrames(Cursor, Previous);
    Preset = -1;
    bClosing = bPinned = false;
    std::error_code Error;
    std::vector<HAL::FDisplayInfo> Displays;
    if (!Windows->GetDisplays(Displays, Error)) WindowError("Query displays", Error);
    if (Displays.empty()) throw std::runtime_error("Preview needs a desktop display");
    auto Display = std::ranges::find(Displays, true, &HAL::FDisplayInfo::Primary);
    if (Display == Displays.end()) Display = Displays.begin();
    const auto& Area = Display->WorkArea;

    // The Windows desktop is measured in pixels, but CreateWindow takes
    // logical client units. X11 and AppKit already use client units here.
    const double Scale = MAHO_PLATFORM_WINDOWS ? Display->Scale : 1.;
    if (!std::isfinite(Scale) || Scale < 1. || Area.Width <= 0 || Area.Height <= 0)
        throw std::runtime_error("Invalid preview display work area");
    // Reserve room for decorations in logical units. A 12x8 step keeps the
    // client exactly 3:2 at quarter-step desktop scaling, including 125%.
    constexpr unsigned FrameWidth = 32, FrameHeight = 64;
    static_assert(Width % 12 == 0 && Width / 12 * 8 == Height);
    const double Steps = std::min({Width / 12., (Area.Width / Scale - FrameWidth) / 12.,
                                   (Area.Height / Scale - FrameHeight) / 8.});
    if (Steps < 1.) throw std::runtime_error("Display work area too small for preview");
    const auto Units = static_cast<unsigned>(Steps);
    FWindowDesc Desc;
    Desc.Title = "Maho | Island Preview | WASD + RMB";
    Desc.Width = Units * 12;
    Desc.Height = Units * 8;
    Desc.bResizable = true;
    Id = Windows->CreateWindow(Desc, Error);
    if (!Id) WindowError("Create preview window", Error);
    if (!Windows->SetMainWindow(Id, Error)) WindowError("Select preview window", Error);
    const int X = Area.X + (Area.Width - static_cast<int>(std::ceil((Desc.Width + FrameWidth) * Scale))) / 2;
    const int Y = Area.Y + (Area.Height - static_cast<int>(std::ceil((Desc.Height + FrameHeight) * Scale))) / 2;
    if (!Windows->SetPosition(Id, X, Y, Error)) WindowError("Position preview window", Error);
}

HAL::FWindowSurface FPreviewWindow::AcquireSurface()
{
    if (!Id || bClosing) throw std::logic_error("Preview window is not open");
    HAL::FWindowSurface Surface;
    std::error_code Error;
    if (!Windows->AcquireSurface(Id, Surface, Error)) WindowError("Acquire preview surface", Error);
    return Surface;
}

HAL::FWindowMetrics FPreviewWindow::Metrics() const noexcept
{
    if (!Id || bClosing) return {};
    const auto State = Windows->GetMainWindow();
    return State.Id == Id && !State.bShouldClose ? State.Metrics : HAL::FWindowMetrics{};
}

bool FPreviewWindow::Drawable() const noexcept
{
    const auto Current = Metrics();
    return Current.PixelWidth > 0 && Current.PixelHeight > 0;
}

int FPreviewWindow::TakePreset() noexcept
{
    return std::exchange(Preset, -1);
}

void FPreviewWindow::SetSize(int ClientWidth, int ClientHeight)
{
    std::error_code Error;
    if (!Windows->SetSize(Id, ClientWidth, ClientHeight, Error))
        WindowError("Resize preview window", Error);
}

void FPreviewWindow::SetTitle(std::string_view Title)
{
    if (!Id || bClosing) return;
    std::error_code Error;
    if (!Windows->SetTitle(Id, Title, Error)) WindowError("Update preview title", Error);
}

void FPreviewWindow::ReleasePointer()
{
    bPinned = false;
    const auto State = Windows->GetMainWindow();
    if (State.Id != Id || !State.bCursorLocked) return;
    std::error_code Error;
    if (!Windows->SetCursorLocked(Id, false, Error)) WindowError("Release preview cursor", Error);
}

bool FPreviewWindow::Poll(FCameraInput& Out)
{
    Out = {};
    if (!Id) return false;
    std::error_code Error;
    if (!Windows->PollEvents(Events, Error)) WindowError("Poll preview window", Error);
    const auto State = Windows->GetMainWindow();
    using E = HAL::EWindowEvent;
    using K = HAL::EKey;
    bool Reset = false;
    for (const auto& Event : Events)
    {
        if (Event.Type == E::FilesDropped)
        {
            std::vector<std::filesystem::path> Ignored;
            if (!Windows->DrainDroppedFiles(Ignored, Error)) WindowError("Drain preview drops", Error);
        }
        if (Event.Window && Event.Window != Id) continue;
        if (Event.Type == E::Destroyed && Event.Window == Id)
        {
            Id = 0;
            return false;
        }
        Reset |= Event.Type == E::FocusLost || Event.Type == E::CaptureLost || Event.Type == E::Resync;
    }
    if (State.Id != Id) throw std::runtime_error("Preview lost its main window");

    // Interpret this batch in the mode that produced it. A capture change
    // below only affects the next batch, avoiding a jump on the first drag.
    if (!Frames->PollEvents(Cursor + 1, Events, Id, State.Metrics, State.bCaptured))
        throw std::runtime_error("Preview input timeline is no longer current");
    std::vector<FInputFrame> Batch;
    if (Frames->ReadInputFrames(Cursor, Batch) != EInputFrameRead::Complete || Batch.size() != 1)
        throw std::runtime_error("Preview input history discontinuity");
    const auto& Frame = Batch.front();
    const auto Pressed = [&](K Key) { return Frame.KeysPressed[static_cast<std::size_t>(Key)]; };
    const auto Down = [&](K Key) { return Frame.KeysDown[static_cast<std::size_t>(Key)]; };
    bClosing |= State.bShouldClose || Pressed(K::Escape);
    if (bClosing || Reset || !State.Metrics.Focused || State.Metrics.PixelWidth <= 0 || State.Metrics.PixelHeight <= 0)
    {
        Preset = -1;
        ReleasePointer();
        return !bClosing;
    }

    if (Pressed(K::Tab)) bPinned = !bPinned;
    const bool Look = bPinned || Frame.ButtonsDown[static_cast<std::size_t>(HAL::EMouseButton::Right)];
    if (Look != State.bCursorLocked && !Windows->SetCursorLocked(Id, Look, Error))
    {
        // Focus can be withdrawn between the poll and the capture request.
        if (!Look || (Error != std::errc::resource_unavailable_try_again && Error != std::errc::device_or_resource_busy))
            WindowError("Capture preview cursor", Error);
        bPinned = false;
        return true;
    }
    if (Look && State.bCaptured)
    {
        Out.MouseX = Frame.MouseDeltaX;
        Out.MouseY = Frame.MouseDeltaY;
    }
    Out.Forward = static_cast<float>(Down(K::W) - Down(K::S));
    Out.Right = static_cast<float>(Down(K::D) - Down(K::A));
    Out.Up = static_cast<float>(Down(K::E) - Down(K::Q));
    Out.Fast = Down(K::LeftShift) || Down(K::RightShift);
    Out.Slow = Down(K::LeftControl) || Down(K::RightControl);
    Out.Wheel = Frame.WheelDeltaY;
    Out.Reset = Pressed(K::R);
    // USB keyboard usages are consecutive in the order 1..9,0.
    for (int Index = 0; Index < 10; ++Index)
        if (Pressed(static_cast<K>(static_cast<int>(K::Digit1) + Index))) Preset = Index;
    return true;
}

bool FPreviewWindow::Close()
{
    bClosing = true;
    if (Id)
    {
        ReleasePointer();
        std::error_code Error;
        if (!Windows->DestroyWindow(Id, Error))
        {
            if (Error == std::errc::operation_in_progress) return false;
            WindowError("Destroy preview window", Error);
        }
        Id = 0;
    }
    Frames.Reset();
    Windows.Reset();
    return true;
}
} // namespace Maho::GraphicsValidation
