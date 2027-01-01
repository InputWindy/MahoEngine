#include "ImGuiBackend.h"
#include <Window/IWindow.h>
#include <imgui_internal.h>
#include <algorithm>
#include <cmath>
#include <cfloat>
#include <new>

namespace Maho::UIPrivate
{
namespace
{
using K = HAL::EKey;
using E = HAL::EWindowEvent;

// Feed runs before NewFrame. Active and OuterRectClipped still describe
// the last drawn windows here (FindHoveredWindowEx uses WasActive later).
// Only choose a primary contact. ImGui still resolves the actual target.
bool TouchTarget(const ImGuiContext& Context, const HAL::FWindowEvent& Event)
{
	if (!std::isfinite(Event.X) || !std::isfinite(Event.Y)) return false;
	if (!Context.OpenPopupStack.empty()) return true; // Outside tap dismisses the popup.
	const ImVec2 Point{std::floor(float(Event.X)), std::floor(float(Event.Y))};
	for (const ImGuiWindow* Window : Context.Windows)
		if (Window->Active && !Window->Hidden && !(Window->Flags & ImGuiWindowFlags_NoMouseInputs)
			&& Window->OuterRectClipped.ContainsWithPad(Point, Context.Style.TouchExtraPadding))
			return true;
	return false;
}

ImGuiKey Translate(K Key)
{
	const auto Value = static_cast<unsigned>(Key);
	const auto Range = [Value](K First, ImGuiKey Base)
	{
		return static_cast<ImGuiKey>(Base + Value - static_cast<unsigned>(First));
	};
	if (Key >= K::A && Key <= K::Z) return Range(K::A, ImGuiKey_A);
	if (Key >= K::Digit1 && Key <= K::Digit9) return Range(K::Digit1, ImGuiKey_1);
	if (Key >= K::F1 && Key <= K::F12) return Range(K::F1, ImGuiKey_F1);
	if (Key >= K::Keypad1 && Key <= K::Keypad9) return Range(K::Keypad1, ImGuiKey_Keypad1);
	if (Key >= K::LeftControl && Key <= K::RightMeta) return Range(K::LeftControl, ImGuiKey_LeftCtrl);
	switch (Key)
	{
	case K::Digit0: return ImGuiKey_0;
	case K::Enter: return ImGuiKey_Enter;
	case K::Escape: return ImGuiKey_Escape;
	case K::Backspace: return ImGuiKey_Backspace;
	case K::Tab: return ImGuiKey_Tab;
	case K::Space: return ImGuiKey_Space;
	case K::Minus: return ImGuiKey_Minus;
	case K::Equal: return ImGuiKey_Equal;
	case K::LeftBracket: return ImGuiKey_LeftBracket;
	case K::RightBracket: return ImGuiKey_RightBracket;
	case K::Backslash: return ImGuiKey_Backslash;
	case K::Semicolon: return ImGuiKey_Semicolon;
	case K::Apostrophe: return ImGuiKey_Apostrophe;
	case K::Grave: return ImGuiKey_GraveAccent;
	case K::Comma: return ImGuiKey_Comma;
	case K::Period: return ImGuiKey_Period;
	case K::Slash: return ImGuiKey_Slash;
	case K::CapsLock: return ImGuiKey_CapsLock;
	case K::PrintScreen: return ImGuiKey_PrintScreen;
	case K::ScrollLock: return ImGuiKey_ScrollLock;
	case K::Pause: return ImGuiKey_Pause;
	case K::Insert: return ImGuiKey_Insert;
	case K::Home: return ImGuiKey_Home;
	case K::PageUp: return ImGuiKey_PageUp;
	case K::Delete: return ImGuiKey_Delete;
	case K::End: return ImGuiKey_End;
	case K::PageDown: return ImGuiKey_PageDown;
	case K::Right: return ImGuiKey_RightArrow;
	case K::Left: return ImGuiKey_LeftArrow;
	case K::Down: return ImGuiKey_DownArrow;
	case K::Up: return ImGuiKey_UpArrow;
	case K::NumLock: return ImGuiKey_NumLock;
	case K::KeypadDivide: return ImGuiKey_KeypadDivide;
	case K::KeypadMultiply: return ImGuiKey_KeypadMultiply;
	case K::KeypadMinus: return ImGuiKey_KeypadSubtract;
	case K::KeypadPlus: return ImGuiKey_KeypadAdd;
	case K::KeypadEnter: return ImGuiKey_KeypadEnter;
	case K::Keypad0: return ImGuiKey_Keypad0;
	case K::KeypadPeriod: return ImGuiKey_KeypadDecimal;
	case K::NonUSBackslash: return ImGuiKey_Oem102;
	case K::Menu: return ImGuiKey_Menu;
	default: return ImGuiKey_None;
	}
}

void Gamepad(ImGuiIO& IO, const HAL::FGamepadState* Pad)
{
	using B = HAL::EGamepadButton;
	if (!Pad && !(IO.BackendFlags & ImGuiBackendFlags_HasGamepad)) return;
	if (Pad) IO.BackendFlags |= ImGuiBackendFlags_HasGamepad;
	else IO.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
	const HAL::FGamepadState Empty;
	const auto& P = Pad ? *Pad : Empty;
	const auto Button = [&](ImGuiKey Key, B Which) { IO.AddKeyEvent(Key, P.Pressed(Which)); };
	Button(ImGuiKey_GamepadFaceDown, B::South);
	Button(ImGuiKey_GamepadFaceRight, B::East);
	Button(ImGuiKey_GamepadFaceLeft, B::West);
	Button(ImGuiKey_GamepadFaceUp, B::North);
	Button(ImGuiKey_GamepadL1, B::LeftShoulder);
	Button(ImGuiKey_GamepadR1, B::RightShoulder);
	Button(ImGuiKey_GamepadL3, B::LeftStick);
	Button(ImGuiKey_GamepadR3, B::RightStick);
	Button(ImGuiKey_GamepadBack, B::Back);
	Button(ImGuiKey_GamepadStart, B::Start);
	Button(ImGuiKey_GamepadDpadUp, B::Up);
	Button(ImGuiKey_GamepadDpadDown, B::Down);
	Button(ImGuiKey_GamepadDpadLeft, B::Left);
	Button(ImGuiKey_GamepadDpadRight, B::Right);
	const auto Axis = [&](ImGuiKey Key, float Value)
	{
		const float V = std::isfinite(Value) ? std::clamp((Value - .15f) / .85f, 0.f, 1.f) : 0.f;
		IO.AddKeyAnalogEvent(Key, V > 0, V);
	};
	Axis(ImGuiKey_GamepadL2, P.LeftTrigger);
	Axis(ImGuiKey_GamepadR2, P.RightTrigger);
	Axis(ImGuiKey_GamepadLStickLeft, -P.LeftX);
	Axis(ImGuiKey_GamepadLStickRight, P.LeftX);
	Axis(ImGuiKey_GamepadLStickUp, P.LeftY);
	Axis(ImGuiKey_GamepadLStickDown, -P.LeftY);
	Axis(ImGuiKey_GamepadRStickLeft, -P.RightX);
	Axis(ImGuiKey_GamepadRStickRight, P.RightX);
	Axis(ImGuiKey_GamepadRStickUp, P.RightY);
	Axis(ImGuiKey_GamepadRStickDown, -P.RightY);
}

std::string Utf8(std::u16string_view Text)
{
	static_assert(sizeof(char16_t) == 2);
	std::string Result;
	for (std::size_t I = 0; I < Text.size(); ++I)
	{
		unsigned Scalar = Text[I];
		if (Scalar >= 0xd800 && Scalar < 0xdc00 && I + 1 < Text.size()
			&& Text[I+1] >= 0xdc00 && Text[I+1] < 0xe000)
			Scalar = 0x10000 + ((Scalar - 0xd800) << 10) + (Text[++I] - 0xdc00);
		else if (Scalar == 0 || (Scalar >= 0xd800 && Scalar < 0xe000)) Scalar = 0xfffd;
		char Bytes[5]{};
		ImTextCharToUtf8(Bytes, Scalar);
		Result += Bytes;
	}
	return Result;
}

std::u16string Utf16(std::string_view Text)
{
	std::u16string Result;
	for (std::size_t Offset = 0; Offset < Text.size();)
	{
		const auto Decoded = UIDecodeUtf8(Text, Offset);
		Offset += std::max(Decoded.ByteLength, 1u);
		auto Scalar = Decoded.Codepoint;
		if (Scalar > 0xffff)
		{
			Scalar -= 0x10000;
			Result.push_back(static_cast<char16_t>(0xd800 + (Scalar >> 10)));
			Scalar = 0xdc00 + (Scalar & 1023);
		}
		Result.push_back(static_cast<char16_t>(Scalar));
	}
	return Result;
}

bool SameState(const HAL::FTextInputState& A, const HAL::FTextInputState& B)
{
	return A.Session == B.Session && A.SelectionStart == B.SelectionStart && A.SelectionEnd == B.SelectionEnd
		&& A.MarkedStart == B.MarkedStart && A.MarkedEnd == B.MarkedEnd && A.Text == B.Text
		&& A.Caret.X == B.Caret.X && A.Caret.Y == B.Caret.Y && A.Caret.Height == B.Caret.Height;
}
} // namespace

void FBackend::RememberCommit()
{
	if (Replacement && Replacement->MarkedStart < 0)
	{
		CommittedId = Editing;
		CommittedText = std::move(Replacement->Text);
	}
}

void FBackend::EndSession()
{
	if (!Editing) return;
	// A trickled character has already lost its native session tag. Do not
	// deliver it to the next field, or reapply a canceled IME preview.
	auto& Queue = Context->InputEventsQueue;
	int Write = 0;
	for (const auto& Pending : Queue)
		if (Pending.Type != ImGuiInputEventType_Text) Queue[Write++] = Pending;
	Queue.resize(Write);
	ImGui::GetIO().InputQueueCharacters.resize(0);
	if (Context->InputTextDeactivatedState.ID == Editing)
		Context->InputTextDeactivatedState.ID = 0;
	Composition.clear();
	// A native editor may publish its final document and dismiss in one
	// batch. Keep that commit for the old node even after ending its session.
	RememberCommit();
	Replacement.reset();
	Editing = 0;
	Editor = {};
	Submit = false;
}

void FBackend::Cancel(bool All)
{
	auto& IO = ImGui::GetIO();
	if (All || Context->ActiveIdSource == ImGuiInputSource_Mouse) ImGui::ClearActiveID();
	Contact.reset();
	Capture.TouchId.reset();
	Buttons.reset();
	ButtonDowns.reset();
	CapturedButtons.reset();
	IO.ClearInputMouse();
	if (!All)
	{
		// Trickle preserves fast taps across updates. A canceled contact must never
		// resurface on a later tick. Keep unrelated keyboard/character events intact.
		auto& Queue = Context->InputEventsQueue;
		int Write = 0;
		for (const auto& Pending : Queue)
			if (Pending.Type != ImGuiInputEventType_MousePos && Pending.Type != ImGuiInputEventType_MouseButton
				&& Pending.Type != ImGuiInputEventType_MouseWheel)
				Queue[Write++] = Pending;
		Queue.resize(Write);
	}
	if (All)
	{
		IO.ClearEventsQueue();
		IO.ClearInputKeys();
		Held.reset();
		Pressed.reset();
		CapturedKeys.reset();
		EndSession();
	}
}

void FBackend::Feed(const HAL::FWindowEvent& Event)
{
	auto& IO = ImGui::GetIO();
	const auto T = Event.Type;
	if (T == E::FocusLost || T == E::Destroyed || T == E::Quit || T == E::Resync)
	{
		Cancel(true);
		Focused = T == E::Resync && (!Window || Metrics.Focused);
		IO.AddFocusEvent(Focused);
		return;
	}
	if (T == E::FocusGained || T == E::Created)
	{
		Focused = T == E::FocusGained || Event.Metrics.Focused;
		IO.AddFocusEvent(Focused);
		return;
	}
	if (!Focused) return;
	const bool CurrentSession = Editing && Editor.Session && Editor.Session == Event.Edit.Session;
	const auto Move = [&]
	{
		if (std::isfinite(Event.X) && std::isfinite(Event.Y))
			IO.AddMousePosEvent(float(Event.X), float(Event.Y));
	};
	const auto Button = [&](unsigned Index, bool Down)
	{
		if (Index >= Buttons.size()) return;
		if (Down && !Buttons[Index]) ButtonDowns.set(Index);
		Buttons.set(Index, Down);
		IO.AddMouseButtonEvent(int(Index), Down);
	};
	switch (T)
	{
	case E::MouseMove: case E::MouseDown: case E::MouseUp: case E::Wheel:
		if (Locked || Contact) break;
		IO.AddMouseSourceEvent(ImGuiMouseSource_Mouse);
		Move();
		if (T == E::MouseDown || T == E::MouseUp) Button(static_cast<unsigned>(Event.Button), T == E::MouseDown);
		if (T == E::Wheel && std::isfinite(Event.DeltaX) && std::isfinite(Event.DeltaY))
			IO.AddMouseWheelEvent(-float(Event.DeltaX), float(Event.DeltaY));
		break;
	case E::CaptureLost: case E::CaptureGained:
		Locked = T == E::CaptureGained;
		Cancel(false);
		IO.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
		IO.AddMouseButtonEvent(0, false);
		break;
	case E::TouchDown: case E::TouchMove: case E::TouchUp: case E::TouchCancel:
		if (T == E::TouchDown && !Contact && !Buttons.any())
		{
			if (!TouchTarget(*Context, Event))
			{
				// Tapping the game can close an editor without reserving the
				// primary pointer for the rest of a gameplay drag.
				if (Editing && Editing == ImGui::GetActiveID())
				{
					ImGui::ClearActiveID();
					EndSession();
				}
				break;
			}
			Contact = Event.TouchId;
			Capture.TouchId = Contact;
		}
		if (!Contact || Event.TouchId != *Contact) break;
		IO.AddMouseSourceEvent(Event.Pointer == HAL::EPointerType::Pen || Event.Pointer == HAL::EPointerType::Eraser
			? ImGuiMouseSource_Pen : ImGuiMouseSource_TouchScreen);
		if (T == E::TouchCancel)
		{
			Cancel(false);
			IO.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
			IO.AddMouseButtonEvent(0, false);
			break;
		}
		Move();
		if (T != E::TouchMove) Button(0, T == E::TouchDown);
		if (T == E::TouchUp)
		{
			Contact.reset();
			IO.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
		}
		break;
	case E::KeyDown: case E::KeyUp:
	{
		const ImGuiKey Key = Translate(Event.Key);
		if (Key == ImGuiKey_None || (T == E::KeyDown && Event.Repeat)) break;
		const auto Code = static_cast<unsigned>(Event.Key);
		const bool Down = T == E::KeyDown;
		if (Down && !Held[Code]) Pressed.set(Code);
		Held.set(Code, Down);
		const auto Mod = [&](ImGuiKey Flag, K A, K B)
		{
			if (A == Event.Key || B == Event.Key) IO.AddKeyEvent(Flag, Held[unsigned(A)] || Held[unsigned(B)]);
		};
		Mod(ImGuiMod_Ctrl, K::LeftControl, K::RightControl);
		Mod(ImGuiMod_Shift, K::LeftShift, K::RightShift);
		Mod(ImGuiMod_Alt, K::LeftAlt, K::RightAlt);
		Mod(ImGuiMod_Super, K::LeftMeta, K::RightMeta);
		IO.AddKeyEvent(Key, Down);
		break;
	}
	case E::Text:
		if ((!Event.Edit.Session || CurrentSession)
			&& (Event.TextSource == HAL::ETextSource::Committed || (Editing && !PublishedWindow))
			&& Event.Codepoint >= 32 && Event.Codepoint <= 0x10ffff
			&& !(Event.Codepoint >= 0xd800 && Event.Codepoint < 0xe000))
		{
			IO.AddInputCharacter(Event.Codepoint);
			Composition.clear();
		}
		break;
	case E::TextEdit:
		if (CurrentSession)
		{
			if (Event.Edit.MarkedStart >= 0) RememberCommit();
			Replacement = Event.Edit;
			Composition.clear();
		}
		break;
	case E::Composition:
		if (CurrentSession) Composition = Event.Edit.Text;
		break;
	case E::TextAction:
		if (CurrentSession) Submit = true;
		break;
	case E::TextCancelled:
		if (CurrentSession)
		{
			ImGui::ClearActiveID();
			EndSession();
		}
		break;
	default: break;
	}
}

void FBackend::ReadInput(FServiceRegistry& Services)
{
	Capture = {};
	Capture.TouchId = Contact;
	Pressed.reset();
	ButtonDowns.reset();
	Submit = EditorVisible = false;
	CommittedId = 0;
	CommittedText.clear();
	Replacement.reset();
	auto Input = GetInputFrames(Services);
	if (!Input)
	{
		if (Cursor) Cancel(true);
		Cursor = Window = 0;
		Metrics = {};
		return;
	}
	std::vector<FInputFrame> Frames;
	Capture.InputOverflow = Input->ReadInputFrames(Cursor, Frames) == EInputFrameRead::Overflow;
	Capture.LastInputFrame = Cursor;
	if (Capture.InputOverflow) Cancel(true);
	auto& IO = ImGui::GetIO();
	for (const auto& Frame : Frames)
	{
		if (Window != Frame.Window || Metrics.Generation != Frame.Metrics.Generation)
		{
			Cancel(true);
			Window = Frame.Window;
		}
		Metrics = Frame.Metrics;
		if (Locked != Frame.bCursorLocked) Cancel(false);
		Locked = Frame.bCursorLocked;
		const bool HasFocus = !Window || Metrics.Focused;
		if (HasFocus != Focused)
		{
			if (!HasFocus) Cancel(true);
			Focused = HasFocus;
			IO.AddFocusEvent(Focused);
		}
		for (const auto& Event : Frame.Events) Feed(Event);
		Gamepad(IO, !Focused || Frame.Gamepads.empty() ? nullptr : &Frame.Gamepads.front());
	}
}

void FBackend::InputText(const FUINode& Node, const char* Label, FUIEvent& Event)
{
	const auto Id = ImGui::GetID(Label);
	const bool Matching = Editing && Editing == Id;
	const bool Replaced = Matching && Replacement.has_value();
	// Never publish a native marked range to the declarative tree. Dropping the
	// session then simply discards its temporary composition, including on cancel.
	std::string Preview;
	const bool Marked = Matching && (Replaced ? Replacement->MarkedStart : Editor.MarkedStart) >= 0;
	if (Marked && !Replaced) Preview = Utf8(Editor.Text);
	Event.StringValue = Node.TextValue;
	auto& Value = Marked ? Preview : Event.StringValue;
	bool Changed = false;
	if (Id == CommittedId && (!Replaced || Marked))
	{
		auto Final = Utf8(CommittedText);
		Changed = Final != Node.TextValue;
		Event.StringValue = std::move(Final);
		CommittedId = 0;
	}
	if (Replaced)
	{
		Editor = std::move(*Replacement);
		Replacement.reset();
		auto Native = Utf8(Editor.Text);
		if (!Marked) Changed = Native != Node.TextValue;
		Value = std::move(Native);
		if (auto* State = ImGui::GetInputTextState(Id))
		{
			// The native editor supplies UTF-16 offsets. ImGui stores UTF-8 byte offsets.
			const auto Offset = [&](int N)
			{
				return int(Utf8(std::u16string_view(Editor.Text).substr(0, std::max(N, 0))).size());
			};
			State->ReloadUserBufAndKeepSelection();
			State->ReloadSelectionStart = Offset(Editor.SelectionStart);
			State->ReloadSelectionEnd = Offset(Editor.SelectionEnd);
		}
	}
	struct FResize
	{
		std::string& String;
		bool Failed = false;
	} Buffer{Value};
	const auto Resize = [](ImGuiInputTextCallbackData* D) noexcept -> int
	{
		auto& B = *static_cast<FResize*>(D->UserData);
		try { B.String.resize(static_cast<std::size_t>(D->BufTextLen)); }
		catch (...)
		{
			B.Failed = true;
			D->BufTextLen = static_cast<int>(B.String.size());
			D->BufSize = D->BufTextLen + 1;
		}
		D->Buf = B.String.data();
		return 0;
	};
	const bool Enter = ImGui::InputText(Label, Value.data(), Value.capacity()+1,
		ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackResize, Resize, &Buffer);
	if (Buffer.Failed) throw std::bad_alloc{};
	const bool Submitted = Enter || (Matching && Submit);
	if (Changed || (!Marked && (Submitted || (!Replaced && ImGui::IsItemEdited()))))
	{
		Event.Type = Submitted ? EUIEventType::TextSubmitted : EUIEventType::TextChanged;
	}
	if (Submitted && Matching && Submit) ImGui::ClearActiveID();
	if (!ImGui::IsItemActive() || !Focused) return;
	EditorVisible = true;
	if (Editing != Id)
	{
		EndSession();
		Editing = Id;
		Editor = {};
		Editor.Session = ++Owner.NextSession;
		if (!Editor.Session) Editor.Session = ++Owner.NextSession;
		Composition.clear();
	}
	if (!Replaced && ImGui::IsItemEdited()) Editor.MarkedStart = Editor.MarkedEnd = -1;
	Editor.Text = Utf16(Value);
	if (auto* State = ImGui::GetInputTextState(Id))
	{
		const auto Offset = [&](int N)
		{
			return int(Utf16(std::string_view(Value).substr(0, std::max(N, 0))).size());
		};
		Editor.SelectionStart = Offset(State->GetSelectionStart());
		Editor.SelectionEnd = Offset(State->GetSelectionEnd());
		if (Editor.SelectionStart > Editor.SelectionEnd) std::swap(Editor.SelectionStart, Editor.SelectionEnd);
	}
}

void FBackend::ShowComposition()
{
	if (Composition.empty() || !EditorVisible || Editor.MarkedStart >= 0 || !Focused) return;
	const auto Text = Utf8(Composition);
	const auto& Ime = Context->PlatformImeData;
	const auto Size = ImGui::CalcTextSize(Text.c_str());
	auto* Draw = ImGui::GetForegroundDrawList();
	const auto Pos = Ime.InputPos;
	const ImVec2 End{Pos.x + Size.x, Pos.y + Size.y};
	Draw->AddRectFilled(Pos, End, ImGui::GetColorU32(ImGuiCol_FrameBg));
	Draw->AddText(Pos, ImGui::GetColorU32(ImGuiCol_Text), Text.c_str());
	Draw->AddLine({Pos.x, End.y}, End, ImGui::GetColorU32(ImGuiCol_Text));
}

void FBackend::CloseEditor() noexcept
{
	if (!PublishedWindow) return;
	auto OwnerEntry = Owner.Editors.find(PublishedWindow);
	if (OwnerEntry != Owner.Editors.end() && OwnerEntry->second == this)
	{
		try
		{
			std::error_code Error;
			auto WindowService = GetWindow(*Owner.Services);
			if (!WindowService || !WindowService->SetTextInput(PublishedWindow, nullptr, Error))
				Capture.TextSessionFailed = true;
		}
		catch (...) { Capture.TextSessionFailed = true; }
		Owner.Editors.erase(OwnerEntry);
	}
	PublishedWindow = 0;
	Published.reset();
}

void FBackend::FinishInput()
{
	auto& IO = ImGui::GetIO();
	const bool Visible = HasVisibleView && Focused;
	if (!EditorVisible || !Visible || Editing != ImGui::GetActiveID())
	{
		if (Editing && Editing == ImGui::GetActiveID()) ImGui::ClearActiveID();
		EndSession();
	}
	Capture.Text = Editing != 0;
	Capture.TextSession = Editor.Session;
	Capture.Mouse = Visible && IO.WantCaptureMouse;
	Capture.Keyboard = Visible && (IO.WantCaptureKeyboard || Capture.Text);
	if (Capture.Mouse) CapturedButtons |= ButtonDowns;
	if (Capture.Keyboard) CapturedKeys |= Pressed;
	Capture.Keys = CapturedKeys;
	Capture.Buttons = CapturedButtons;
	if (!Capture.Buttons[0]) Capture.TouchId.reset();
	CapturedKeys &= Held;
	CapturedButtons &= Buttons;
	if (!Editing || PublishedWindow != Window) CloseEditor();
	if (!Editing || !Window) return;

	const auto& Ime = Context->PlatformImeData;
	Editor.Caret = {int(Ime.InputPos.x), int(Ime.InputPos.y), 1, std::max(1, int(Ime.InputLineHeight))};
	if (Published && SameState(*Published, Editor)) return;
	std::error_code Error;
	auto WindowService = GetWindow(*Owner.Services);
	if (!WindowService)
	{
		Capture.TextSessionFailed = true;
		return;
	}
	// SetTextInput(window, nullptr) has no session argument. Only a context that
	// owns this window's editor can change it, including during shutdown.
	const auto [Entry, Inserted] = Owner.Editors.try_emplace(Window, this);
	if (Entry->second != this)
	{
		Capture.TextSessionFailed = true;
		return;
	}
	PublishedWindow = Window;
	if (!WindowService->SetTextInput(Window, &Editor, Error))
	{
		if (Inserted)
		{
			Owner.Editors.erase(Entry);
			PublishedWindow = 0;
		}
		Capture.TextSessionFailed = true;
		return;
	}
	Published = Editor;
}
} // namespace Maho::UIPrivate
