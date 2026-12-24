#pragma once

#import <Foundation/Foundation.h>
#include <Core/HAL/Window.h>

#include <algorithm>
#include <climits>
#include <utility>

namespace Maho::HAL::Detail
{
inline NSRange Selection(const FTextInputState& edit)
{
    return NSMakeRange(edit.SelectionStart, edit.SelectionEnd - edit.SelectionStart);
}

inline NSRange Mark(const FTextInputState& edit)
{
    if (edit.MarkedStart < 0)
        return NSMakeRange(NSNotFound, 0);
    return NSMakeRange(edit.MarkedStart, edit.MarkedEnd - edit.MarkedStart);
}

inline NSRange RelativeSelection(const FTextInputState& edit)
{
    const int start = std::clamp(edit.SelectionStart, edit.MarkedStart, edit.MarkedEnd);
    const int end = std::clamp(edit.SelectionEnd, edit.MarkedStart, edit.MarkedEnd);
    return NSMakeRange(start - edit.MarkedStart, end - start);
}

inline NSString* Document(const FTextInputState& edit)
{
    return [[NSString alloc] initWithBytes:edit.Text.data() length:edit.Text.size() * sizeof(char16_t)
                                  encoding:NSUTF16LittleEndianStringEncoding];
}

inline bool SameDocument(const FTextInputState& a, const FTextInputState& b)
{
    return a.Session == b.Session && a.Text == b.Text &&
           a.SelectionStart == b.SelectionStart && a.SelectionEnd == b.SelectionEnd &&
           a.MarkedStart == b.MarkedStart && a.MarkedEnd == b.MarkedEnd;
}

// Native text controls own edits, deletion and composition. Only copy a
// snapshot when their document or selection changed. Moving the caret alone
// must not cancel a composition by resetting the native input context.
template<class Send>
void PublishDocument(FTextInputState& prior, NSString* text, NSRange selection,
                     NSRange mark, Send&& send) noexcept
{
    if (!prior.Session || selection.location == NSNotFound)
        return;
    try
    {
        const NSUInteger length = text.length;
        if (length > INT_MAX || selection.location > length || selection.length > length - selection.location)
        {
            send(FWindowEvent{EWindowEvent::Resync});
            return;
        }
        FWindowEvent event{EWindowEvent::TextEdit};
        auto& state = event.Edit;
        state.Session = prior.Session;
        state.Keyboard = prior.Keyboard;
        state.Caret = prior.Caret;
        state.SelectionStart = static_cast<int>(selection.location);
        state.SelectionEnd = static_cast<int>(NSMaxRange(selection));
        state.Text.resize(length);
        for (NSUInteger i = 0; i < length; ++i)
            state.Text[i] = [text characterAtIndex:i];
        if (mark.location <= length && mark.length && mark.length <= length - mark.location)
        {
            state.MarkedStart = static_cast<int>(mark.location);
            state.MarkedEnd = static_cast<int>(NSMaxRange(mark));
        }
        if (SameDocument(prior, state))
            return;
        if (prior.MarkedStart >= 0 || state.MarkedStart >= 0)
        {
            FWindowEvent preedit{EWindowEvent::Composition};
            preedit.Edit.Session = state.Session;
            preedit.Edit.Keyboard = state.Keyboard;
            preedit.Edit.Caret = state.Caret;
            if (state.MarkedStart >= 0)
            {
                preedit.Edit.Text = state.Text.substr(mark.location, mark.length);
                const auto local = RelativeSelection(state);
                preedit.Edit.SelectionStart = static_cast<int>(local.location);
                preedit.Edit.SelectionEnd = static_cast<int>(NSMaxRange(local));
                preedit.Edit.MarkedStart = 0;
                preedit.Edit.MarkedEnd = static_cast<int>(mark.length);
            }
            send(std::move(preedit));
        }
        prior = state;
        send(std::move(event));
    }
    catch (...)
    {
        send(FWindowEvent{EWindowEvent::Resync});
    }
}
} // namespace Maho::HAL::Detail
