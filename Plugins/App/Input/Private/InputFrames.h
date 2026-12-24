// Adapted from Maho2 Plugins/Platform (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <Input/IInputFrames.h>

#include <algorithm>
#include <array>
#include <mutex>
#include <utility>

namespace Maho
{
class FInputFrames final : public IInputFrames
{
public:
    bool PollEvents(std::uint64_t FrameNumber, std::span<const HAL::FWindowEvent> Events,
                    HAL::FWindowId Window, const HAL::FWindowMetrics& Metrics, bool bCursorLocked,
                    FInputDeviceSamples Devices) override
    {
        // Only the driver writes. Until publication the previous slot is
        // immutable, so constructing the next snapshot need not block readers.
        const auto& Previous = History[(WriteIndex + History.size() - 1) % History.size()];
        if (FrameNumber <= Previous.FrameNumber)
            return false;

        FInputFrame Frame;
        Frame.FrameNumber = FrameNumber;
        Frame.Window = Window;
        Frame.Metrics = Metrics;
        Frame.WindowWidth = static_cast<std::uint32_t>(std::max(0, Metrics.Width));
        Frame.WindowHeight = static_cast<std::uint32_t>(std::max(0, Metrics.Height));
        Frame.bCursorLocked = bCursorLocked;
        Frame.Gamepads.assign(Devices.Gamepads.begin(), Devices.Gamepads.end());
        Frame.Motion = Devices.Motion;

        if (Previous.Window == Window && Previous.Metrics.Generation == Metrics.Generation)
        {
            Frame.KeysDown = Previous.KeysDown;
            Frame.ButtonsDown = Previous.ButtonsDown;
            Frame.Touches = Previous.Touches;
            Frame.MouseX = Previous.MouseX;
            Frame.MouseY = Previous.MouseY;
            Frame.bHasMousePosition = Previous.bHasMousePosition && Previous.bCursorLocked == bCursorLocked;
        }

        using E = HAL::EWindowEvent;
        const auto Selected = [Window](const HAL::FWindowEvent& Event) {
            return Event.Window == Window || Event.Type == E::Quit || Event.Type == E::DisplaysChanged ||
                   (!Event.Window && Event.Type == E::Resync);
        };
        Frame.Events.reserve(std::count_if(Events.begin(), Events.end(), Selected));
        for (const auto& Event : Events)
        {
            if (!Selected(Event))
                continue;
            Frame.Events.push_back(Event);
            Apply(Frame, Event);
        }

        // Commit only after all event and device copies succeeded.
        // The overwritten slot is destroyed after releasing the lock.
        std::lock_guard Lock(HistoryMutex);
        LastOverwritten = History[WriteIndex].FrameNumber;
        std::swap(History[WriteIndex], Frame);
        UpdateSamples(History[WriteIndex]);
        WriteIndex = (WriteIndex + 1) % History.size();
        return true;
    }

    EInputFrameRead ReadInputFrames(std::uint64_t& Cursor, std::vector<FInputFrame>& Out) const override
    {
        std::vector<FInputFrame> Result;
        EInputFrameRead Status;
        {
            std::lock_guard Lock(HistoryMutex);
            // The next write replaces the oldest slot. Before the first wrap,
            // the initial empty slots (number zero) are skipped naturally.
            Status = Cursor < LastOverwritten ? EInputFrameRead::Overflow : EInputFrameRead::Complete;
            for (std::size_t Index = 0; Index < History.size(); ++Index)
            {
                const auto& Frame = History[(WriteIndex + Index) % History.size()];
                if (Frame.FrameNumber > Cursor)
                    Result.push_back(Frame);
            }
        }
        if (!Result.empty())
            Cursor = Result.back().FrameNumber;
        Out.swap(Result);
        return Status;
    }

    std::span<const FRawKeySample> GetKeySamples() const noexcept override
    {
        return {Samples.data(), SampleCount};
    }

private:
    template<std::size_t N>
    static void Button(std::size_t Index, bool bDown, bool bRepeat, std::bitset<N>& Down,
                       std::bitset<N>& Pressed, std::bitset<N>& Released) noexcept
    {
        if (Index >= N || Down[Index] == bDown)
            return;
        Down[Index] = bDown;
        if (!bDown)
            Released[Index] = true;
        else if (!bRepeat)
            Pressed[Index] = true;
    }

    static void CancelPointer(FInputFrame& Frame) noexcept
    {
        Frame.ButtonsReleased |= Frame.ButtonsDown;
        Frame.ButtonsDown.reset();
        Frame.bHasMousePosition = false;
        Frame.MouseDeltaX = Frame.MouseDeltaY = 0;
        Frame.WheelDeltaX = Frame.WheelDeltaY = 0;
    }

    static void Contact(FInputFrame& Frame, const HAL::FWindowEvent& Event)
    {
        auto& Contacts = Frame.Touches;
        const auto Found = std::find_if(Contacts.begin(), Contacts.end(),
            [&](const auto& Sample) { return Sample.TouchId == Event.TouchId; });
        using E = HAL::EWindowEvent;
        if (Found == Contacts.end())
        {
            // A late move after a cancellation cannot revive an old stroke.
            if (Event.Type == E::TouchDown)
                Contacts.push_back(Event);
        }
        else if (Event.Type == E::TouchUp || Event.Type == E::TouchCancel)
            Contacts.erase(Found);
        else
            *Found = Event;
    }

    static void Apply(FInputFrame& Frame, const HAL::FWindowEvent& Event)
    {
        using E = HAL::EWindowEvent;
        switch (Event.Type)
        {
        case E::KeyDown:
        case E::KeyUp:
            if (Event.Key != HAL::EKey::Unknown)
                Button(static_cast<std::size_t>(Event.Key), Event.Type == E::KeyDown, Event.Repeat,
                       Frame.KeysDown, Frame.KeysPressed, Frame.KeysReleased);
            break;
        case E::MouseDown:
        case E::MouseUp:
            Button(static_cast<std::size_t>(Event.Button), Event.Type == E::MouseDown, false,
                   Frame.ButtonsDown, Frame.ButtonsPressed, Frame.ButtonsReleased);
            [[fallthrough]];
        case E::MouseMove:
        case E::Wheel:
        {
            const auto X = static_cast<float>(Event.X);
            const auto Y = static_cast<float>(Event.Y);
            if (Event.Type == E::MouseMove && !Frame.bCursorLocked && Frame.bHasMousePosition)
            {
                Frame.MouseDeltaX += X - Frame.MouseX;
                Frame.MouseDeltaY += Y - Frame.MouseY;
            }
            if (Event.Type == E::Wheel)
            {
                Frame.WheelDeltaX += static_cast<float>(Event.DeltaX);
                Frame.WheelDeltaY += static_cast<float>(Event.DeltaY);
            }
            Frame.MouseX = X;
            Frame.MouseY = Y;
            Frame.bHasMousePosition = true;
            break;
        }
        case E::RawMotion:
            if (Frame.bCursorLocked)
            {
                Frame.MouseDeltaX += static_cast<float>(Event.DeltaX);
                Frame.MouseDeltaY += static_cast<float>(Event.DeltaY);
            }
            break;
        case E::TouchDown:
        case E::TouchMove:
        case E::TouchUp:
        case E::TouchCancel:
            Contact(Frame, Event);
            break;
        case E::CaptureLost:
            CancelPointer(Frame);
            Frame.bCursorLocked = false;
            break;
        case E::FocusLost:
        case E::Destroyed:
        case E::Quit:
        case E::Resync:
            CancelPointer(Frame);
            Frame.KeysReleased |= Frame.KeysDown;
            Frame.KeysDown.reset();
            Frame.Touches.clear();
            if (Event.Type != E::Resync)
                Frame.bCursorLocked = false;
            break;
        default:
            break; // Text, file drops and other payloads remain available in Events.
        }
    }

    void UpdateSamples(const FInputFrame& Frame) noexcept
    {
        SampleCount = 0;
        for (std::size_t Key = 1; Key < Frame.KeysDown.size(); ++Key)
        {
            const bool bDown = Frame.KeysDown[Key];
            if (bDown || Frame.KeysReleased[Key])
                Samples[SampleCount++] = {static_cast<std::int32_t>(Key), {bDown ? 1.f : 0.f, 0, 0}, bDown};
        }
    }

    mutable std::mutex HistoryMutex;
    std::array<FInputFrame, KInputFrameHistory> History{};
    std::size_t WriteIndex = 0;
    std::uint64_t LastOverwritten = 0;
    std::array<FRawKeySample, 256> Samples{};
    std::size_t SampleCount = 0;
};
} // namespace Maho
