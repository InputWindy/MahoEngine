#pragma once
// Explicit context selection per UI owner. Never retain plugin state on a worker.
struct ImGuiContext;
extern thread_local ImGuiContext* MahoCurrentUI;
#define GImGui MahoCurrentUI
