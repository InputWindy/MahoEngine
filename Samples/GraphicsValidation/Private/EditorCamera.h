// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <memory>
#include <string_view>

namespace Maho::GraphicsValidation
{
struct FCamera;

// Signed axes W-S, D-A and E-Q. Mouse travel is in pixels, right/down
// positive, accumulated only while looking. Wheel is measured in detents.
struct FCameraInput
{
    float Forward{}, Right{}, Up{}, MouseX{}, MouseY{}, Wheel{};
    bool Fast{}, Slow{}, Reset{};
};

// Single driver thread, including destruction before engine shutdown.
// Spawn compiles the script once. ResetLens adopts a new authored home pose.
// Copy View() into the shot before the next tick. Errors throw to the host.
class FEditorCamera
{
public:
    FEditorCamera();
    ~FEditorCamera();
    FEditorCamera(const FEditorCamera&) = delete;
    FEditorCamera& operator=(const FEditorCamera&) = delete;

    void Spawn(const FCamera& Lens, std::string_view LuaSource, float Aspect);
    void SetAspect(float Aspect);
    void ResetLens(const FCamera& Lens);
    const FCamera& Tick(const FCameraInput& Input, double Seconds);
    [[nodiscard]] const FCamera& View() const;

private:
    struct FSession;
    std::unique_ptr<FSession> State;
};
} // namespace Maho::GraphicsValidation
