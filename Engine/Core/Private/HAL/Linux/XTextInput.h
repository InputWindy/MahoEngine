#pragma once

#include "../WindowInternal.h"
#include <X11/Xlib.h>
#include <algorithm>
#include <climits>
#include <cstdlib>
#include <cwchar>

namespace Maho::HAL::Detail
{
// Lives in a stable window node. All callbacks run synchronously inside Xlib
// on the owner thread. XDestroyIC detaches them before that node is erased.
class FXTextInput
{
public:
    long Open(XIM method, FWindowEvents& events, FWindowId id, ::Window window)
    {
        Events = &events;
        Id = id;
        if (!method) return 0;
        XIMStyles* styles = nullptr;
        XGetIMValues(method, XNQueryInputStyle, &styles, nullptr);
        if (styles)
        {
            for (const auto preedit : {XIMPreeditCallbacks, XIMPreeditPosition, XIMPreeditNothing, XIMPreeditNone})
                for (const auto status : {XIMStatusNothing, XIMStatusNone})
                {
                    const auto style = preedit | status;
                    if (!Context && std::find(styles->supported_styles, styles->supported_styles + styles->count_styles,
                                              style) != styles->supported_styles + styles->count_styles)
                        Create(method, window, style);
                }
            XFree(styles);
        }
        long mask = 0;
        if (Context) XGetICValues(Context, XNFilterEvents, &mask, nullptr);
        return mask;
    }

    void Close() noexcept
    {
        Clear();
        Events = nullptr;
        if (Context) XDestroyIC(Context);
        Context = nullptr;
        if (Font) XFreeFontSet(Connection, Font);
        Font = nullptr;
    }

    bool Set(const FTextInputState* state, bool focused)
    {
        if (!Context) return state == nullptr;
        const auto session = state ? state->Session : 0;
        if (Session != session || (!state && Enabled))
        {
            Reset();
            if (focused && !state) XUnsetICFocus(Context);
            Session = session;
            if (focused && state && !Enabled) XSetICFocus(Context);
            Enabled = state != nullptr;
        }
        if (!state) return true;
        // XIM's spot is the baseline, in client coordinates. Some callback
        // implementations accept the same hint as the over-the-spot style.
        if (UseSpot)
        {
            const auto& rect = state->Caret;
            XPoint spot{static_cast<short>(std::clamp(rect.X, SHRT_MIN, SHRT_MAX)),
                        static_cast<short>(std::clamp<long long>(static_cast<long long>(rect.Y) + rect.Height,
                                                                SHRT_MIN, SHRT_MAX))};
            auto list = XVaCreateNestedList(0, XNSpotLocation, &spot, nullptr);
            if (!list) return false;
            XSetICValues(Context, XNPreeditAttributes, list, nullptr);
            XFree(list);
        }
        return true;
    }

    void Focus(bool focused)
    {
        if (!Context || !Enabled) return;
        if (focused)
            XSetICFocus(Context);
        else
        {
            Reset();
            XUnsetICFocus(Context);
        }
    }

    XIC Active() const noexcept { return Enabled ? Context : nullptr; }
    std::uint64_t Session = 0;

private:
    XIC Context = nullptr;
    bool Enabled = true; // retain normal XIM commits until an explicit stop
    FWindowEvents* Events = nullptr;
    FWindowId Id = 0;
    Display* Connection = nullptr;
    XFontSet Font = nullptr;
    bool UseSpot = false;
    std::u32string Preedit;
    int Position = 0;

    void Create(XIM method, ::Window window, XIMStyle style)
    {
        Connection = XDisplayOfIM(method);
        auto self = reinterpret_cast<XPointer>(this);
        XICCallback start{self, &Start};
        XIMCallback done{self, &Done}, draw{self, &Draw}, caret{self, &Caret};
        XPoint spot{};
        XVaNestedList list = nullptr;
        if (style & XIMPreeditCallbacks)
            list = XVaCreateNestedList(0, XNPreeditStartCallback, &start, XNPreeditDoneCallback, &done,
                                       XNPreeditDrawCallback, &draw, XNPreeditCaretCallback, &caret, nullptr);
        else if (style & XIMPreeditPosition)
        {
            if (!Font)
            {
                char** missing = nullptr;
                char* fallback = nullptr;
                int count = 0;
                Font = XCreateFontSet(Connection, "fixed", &missing, &count, &fallback);
                if (missing) XFreeStringList(missing);
            }
            if (!Font) return;
            list = XVaCreateNestedList(0, XNSpotLocation, &spot, XNFontSet, Font, nullptr);
        }
        if (list)
        {
            Context = XCreateIC(method, XNInputStyle, style, XNClientWindow, window, XNFocusWindow, window,
                                XNPreeditAttributes, list, nullptr);
            XFree(list);
            UseSpot = Context != nullptr;
        }
        else if (!(style & (XIMPreeditCallbacks | XIMPreeditPosition)))
            Context = XCreateIC(method, XNInputStyle, style, XNClientWindow, window, XNFocusWindow, window, nullptr);
    }

    void Reset() noexcept
    {
        Clear();
        const auto session = std::exchange(Session, 0);
        // Never commit an old field's pending text into a new field.
        if (auto* text = Xutf8ResetIC(Context)) XFree(text);
        Session = session;
    }

    void Clear() noexcept
    {
        Position = 0;
        if (Preedit.empty()) return;
        Preedit.clear();
        Emit();
    }

    void Emit() noexcept
    {
        if (!Events || !Session) return;
        try
        {
            FWindowEvent event{EWindowEvent::Composition, Id};
            auto& edit = event.Edit;
            edit.Session = Session;
            Position = std::clamp(Position, 0, static_cast<int>(Preedit.size()));
            int index = 0;
            for (auto ch : Preedit)
            {
                if (ch >= 0x10000)
                {
                    ch -= 0x10000;
                    edit.Text.push_back(static_cast<char16_t>(0xd800 + (ch >> 10)));
                    ch = 0xdc00 + (ch & 0x3ff);
                }
                edit.Text.push_back(static_cast<char16_t>(ch));
                if (++index == Position)
                    edit.SelectionStart = edit.SelectionEnd = static_cast<int>(edit.Text.size());
            }
            if (!edit.Text.empty())
            {
                edit.MarkedStart = 0;
                edit.MarkedEnd = static_cast<int>(edit.Text.size());
            }
            Events->Push(std::move(event));
        }
        catch (...) { Events->Resync(); }
    }

    static int Start(XIC, XPointer client, XPointer) noexcept
    {
        reinterpret_cast<FXTextInput*>(client)->Clear();
        return -1; // no application-set character limit
    }

    static void Done(XIM, XPointer client, XPointer) noexcept
    {
        reinterpret_cast<FXTextInput*>(client)->Clear();
    }

    static void Draw(XIM, XPointer client, XPointer data) noexcept
    {
        auto& self = *reinterpret_cast<FXTextInput*>(client);
        if (!self.Events || !self.Session || !data) return;
        const auto& change = *reinterpret_cast<XIMPreeditDrawCallbackStruct*>(data);
        try
        {
            // The change range and caret count characters, not UTF-8 bytes
            // or UTF-16 code units. A null text removes the changed range.
            const auto* text = change.text;
            if (!text || (text->encoding_is_wchar ? text->string.wide_char != nullptr
                                                 : text->string.multi_byte != nullptr))
            {
                std::u32string replacement;
                std::mbstate_t conversion{};
                const char* value = text && !text->encoding_is_wchar ? text->string.multi_byte : nullptr;
                for (int i = 0; text && i < text->length; ++i)
                {
                    wchar_t ch{};
                    if (value)
                    {
                        const auto bytes = std::mbrtowc(&ch, value, MB_CUR_MAX, &conversion);
                        if (!bytes) break;
                        if (bytes > MB_CUR_MAX) { self.Clear(); return; }
                        value += bytes;
                    }
                    else ch = text->string.wide_char[i];
                    if (ch < 0 || ch > 0x10ffff || (ch >= 0xd800 && ch <= 0xdfff))
                    {
                        self.Clear();
                        return;
                    }
                    replacement.push_back(static_cast<char32_t>(ch));
                }
                if (change.chg_first < 0 || change.chg_length < 0 ||
                    static_cast<std::size_t>(change.chg_first) > self.Preedit.size() ||
                    self.Preedit.size() + replacement.size() > INT_MAX / 2)
                {
                    self.Clear();
                    return;
                }
                self.Preedit.replace(change.chg_first, change.chg_length, replacement);
            }
            self.Position = change.caret;
            self.Emit();
        }
        catch (...) { self.Clear(); self.Events->Resync(); }
    }

    static void Caret(XIM, XPointer client, XPointer data) noexcept
    {
        auto& self = *reinterpret_cast<FXTextInput*>(client);
        if (!self.Events || !self.Session || !data) return;
        auto& caret = *reinterpret_cast<XIMPreeditCaretCallbackStruct*>(data);
        switch (caret.direction)
        {
        case XIMAbsolutePosition: self.Position = caret.position; break;
        case XIMForwardChar: ++self.Position; break;
        case XIMBackwardChar: --self.Position; break;
        case XIMLineStart: self.Position = 0; break;
        case XIMLineEnd: self.Position = static_cast<int>(self.Preedit.size()); break;
        default: break;
        }
        self.Emit();
        caret.position = self.Position;
    }
};
} // namespace Maho::HAL::Detail
