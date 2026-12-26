// Copyright (c) 2026 Maho Engine contributors.
#include <UIFeature/UIFeature.h>
#include <Core/Diagnostics/Fatal.h>

#include <algorithm>
#include <utility>

namespace Maho
{
bool FUIFeature::OnAttach(const FGameplayContext& Context)
{
    if (Registry || !Context.Registry || !Context.Services ||
        !Context.Registry->RegisterComponent<FUIViewComponent>() || !UI.Initialize(*Context.Services))
        return false;
    Registry = Context.Registry;
    return true;
}

void FUIFeature::SetOptions(const FUIUpdateOptions& Options)
{
    Scope.assign(Options.RenderScope);
    Settings = Options;
    Settings.RenderScope = Scope;
}

void FUIFeature::OnBeginFrame(const FGameplayTickContext& Context)
{
    if (!Registry || Context.Registry != Registry) { Context.Fail(); return; }
    if (Context.StepDeltaTime == 0) return;
    if (!Context.Synchronize<FUIViewComponent>()) { Context.Fail(); return; }

    VisibleKeys.clear();
    std::as_const(*Registry).Query().ForEach([this](const FUIViewComponent& Owner)
    {
        if (Owner.bVisible && Owner.ViewKey) VisibleKeys.push_back(Owner.ViewKey);
    });
    std::sort(VisibleKeys.begin(), VisibleKeys.end());
    if (!UI.Update(static_cast<float>(Context.StepDeltaTime), Settings, VisibleKeys)) Context.Fail();
}

void FUIFeature::OnDetach(const FGameplayContext& Context) noexcept
{
    if (Registry != Context.Registry) return;
    if (!UI.Shutdown()) ReportFatal("UI feature detached outside its driver or within an update");
    VisibleKeys.clear();
    Registry = nullptr;
}
} // namespace Maho
