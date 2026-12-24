#pragma once
#include "../WindowInternal.h"

#include <X11/extensions/XInput2.h>
#include <algorithm>
#include <map>

namespace Maho::HAL::Detail
{
struct FXContact
{
    EPointerType Type;
    double TiltX = 0, TiltY = 0;
    bool HasX = false, HasY = false;
};
using FXContacts = std::map<std::uint64_t, FXContact>;

inline void CancelContacts(FWindowEvents& events, FWindowId window, FXContacts& contacts, int device = -1)
{
    for (auto it = contacts.begin(); it != contacts.end();)
    {
        if (device >= 0 && (it->first >> 32) != static_cast<unsigned>(device))
        {
            ++it;
            continue;
        }
        FWindowEvent event{EWindowEvent::TouchCancel, window};
        event.Pointer = it->second.Type;
        event.TouchId = it->first;
        events.Push(std::move(event));
        it = contacts.erase(it);
    }
}

class FXPointerInput
{
    struct FAxis
    {
        int Index = -1;
        double Min = 0, Max = 0;

        bool Read(const XIValuatorState& state, double& value) const noexcept
        {
            if (Index < 0 || Index / 8 >= state.mask_len || !state.mask || !state.values ||
                !XIMaskIsSet(state.mask, Index))
                return false;
            // XI2 packs only changed axes into values[], in mask-bit order.
            const double* cursor = state.values;
            for (int i = 0; i < Index; ++i)
                if (XIMaskIsSet(state.mask, i)) ++cursor;
            value = *cursor;
            return true;
        }
    };

    struct FDevice
    {
        EPointerType Type = EPointerType::Mouse;
        FAxis Pressure, TiltX, TiltY;
        bool Touch = false;

        bool Pen() const noexcept { return Type == EPointerType::Pen || Type == EPointerType::Eraser; }
        void Sample(const XIValuatorState& values, FXContact& contact, FWindowEvent& event) const
        {
            double pressure = 0;
            if (Pressure.Max > Pressure.Min && Pressure.Read(values, pressure))
                event.Pressure = std::clamp((pressure - Pressure.Min) / (Pressure.Max - Pressure.Min), 0., 1.);
            if (Pen())
            {
                // Changes can update only one axis. Preserve the other one
                // within the same stroke, never across independent contacts.
                if (TiltX.Read(values, contact.TiltX)) contact.HasX = true;
                if (TiltY.Read(values, contact.TiltY)) contact.HasY = true;
                event.HasTilt = contact.HasX && contact.HasY;
                event.TiltX = contact.TiltX;
                event.TiltY = contact.TiltY;
            }
        }
    };

public:
    bool Open(Display* connection, int minor)
    {
        HasTouch = minor >= 2;
        unsigned char bits[XIMaskLen(XI_HierarchyChanged)]{};
        XISetMask(bits, XI_HierarchyChanged);
        XIEventMask mask{XIAllDevices, static_cast<int>(sizeof(bits)), bits};
        if (XISelectEvents(connection, DefaultRootWindow(connection), &mask, 1) != Success)
            return false;
        return Refresh(connection);
    }

    bool Select(Display* connection, ::Window window)
    {
        unsigned char bits[XIMaskLen(XI_TouchEnd)]{};
        XISetMask(bits, XI_Motion);
        XISetMask(bits, XI_ButtonPress);
        XISetMask(bits, XI_ButtonRelease);
        if (HasTouch)
        {
            XISetMask(bits, XI_TouchBegin);
            XISetMask(bits, XI_TouchUpdate);
            XISetMask(bits, XI_TouchEnd);
        }
        XIEventMask mask{XIAllMasterDevices, static_cast<int>(sizeof(bits)), bits};
        return XISelectEvents(connection, window, &mask, 1) == Success;
    }

    bool Refresh(Display* connection)
    {
        const auto pressure = XInternAtom(connection, "Abs Pressure", False);
        const auto mtPressure = XInternAtom(connection, "Abs MT Pressure", False);
        const auto tiltX = XInternAtom(connection, "Abs Tilt X", False);
        const auto tiltY = XInternAtom(connection, "Abs Tilt Y", False);
        int count = 0;
        std::unique_ptr<XIDeviceInfo, decltype(&XIFreeDeviceInfo)> list(
            XIQueryDevice(connection, XIAllDevices, &count), XIFreeDeviceInfo);
        if (!list) return false;
        std::map<int, FDevice> devices;
        for (int i = 0; i < count; ++i)
        {
            const auto& info = list.get()[i];
            if (info.use != XISlavePointer || !info.enabled) continue;
            auto& device = devices[info.deviceid];
            const std::string_view name = info.name ? info.name : "";
            bool absolute = false;
            for (int j = 0; j < info.num_classes; ++j)
            {
                const auto* cls = info.classes[j];
                if (cls->type == XITouchClass && HasTouch)
                {
                    device.Touch = true;
                    device.Type = reinterpret_cast<const XITouchClassInfo*>(cls)->mode == XIDirectTouch
                        ? EPointerType::Finger : EPointerType::Touchpad;
                }
                if (cls->type != XIValuatorClass) continue;
                const auto& v = *reinterpret_cast<const XIValuatorClassInfo*>(cls);
                if (v.mode != XIModeAbsolute) continue;
                if (v.number == 0) absolute = true;
                const FAxis axis{v.number, v.min, v.max};
                if (v.label == mtPressure || (v.label == pressure && device.Pressure.Index < 0))
                    device.Pressure = axis;
                if (v.label == tiltX) device.TiltX = axis;
                if (v.label == tiltY) device.TiltY = axis;
            }
            if (!device.Touch)
            {
                // Some drivers expose a touchpad as a relative mouse only.
                if (name.find("Touchpad") != name.npos || name.find("TouchPad") != name.npos)
                    device.Type = EPointerType::Touchpad;
                else if (absolute && (device.Pressure.Index >= 0 || device.TiltX.Index >= 0))
                    device.Type = name.find("eraser") != name.npos || name.find("Eraser") != name.npos
                        ? EPointerType::Eraser : EPointerType::Pen;
            }
        }
        Devices.swap(devices);
        return true;
    }

    bool IsRelative(int source) const
    {
        const auto it = Devices.find(source);
        return it == Devices.end() || (!it->second.Pen() && !it->second.Touch);
    }

    // Return false for the server's mouse emulation of an already delivered
    // touch or pen. A relative-only touchpad still supplies pointer and wheel.
    bool Read(const XIDeviceEvent& input, FXContacts& contacts, FWindowEvent& event) const
    {
        const auto it = Devices.find(input.sourceid);
        const FDevice device = it == Devices.end() ? FDevice{} : it->second;
        const bool touch = input.evtype >= XI_TouchBegin && input.evtype <= XI_TouchEnd;
        event.X = input.event_x;
        event.Y = input.event_y;
        event.Pointer = device.Type;
        if (!touch && !device.Pen())
        {
            if (device.Type == EPointerType::Finger || (device.Touch && (input.flags & XIPointerEmulated)))
                return false;
            return true;
        }
        if (touch && !device.Touch) event.Pointer = EPointerType::Finger;
        if (!touch && input.evtype != XI_Motion && input.detail != 1) return false;
        const auto id = (static_cast<std::uint64_t>(input.sourceid) << 32) |
                        static_cast<unsigned>(touch ? input.detail : 0);
        event.TouchId = id;
        if (input.evtype == XI_TouchBegin || input.evtype == XI_ButtonPress)
        {
            if (!contacts.emplace(id, FXContact{event.Pointer}).second) return false;
            event.Type = EWindowEvent::TouchDown;
        }
        else if (input.evtype == XI_TouchEnd || input.evtype == XI_ButtonRelease)
        {
            event.Type = EWindowEvent::TouchUp;
        }
        else
        {
            event.Type = EWindowEvent::TouchMove;
        }
        const auto contact = contacts.find(id);
        if (contact == contacts.end()) return false;
        device.Sample(input.valuators, contact->second, event);
        if (event.Type == EWindowEvent::TouchUp) contacts.erase(contact);
        return true;
    }

private:
    bool HasTouch = false;
    std::map<int, FDevice> Devices;
};
} // namespace Maho::HAL::Detail
