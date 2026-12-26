// Copyright (c) 2026 Maho Engine contributors.
#include <Core/Module/Module.h>
#include "ImGuiBackend.h"

#include <algorithm>
#include <memory>
#include <vector>

namespace
{
using namespace Maho;

class FImGuiModule final : public IModule, public IUIBackend
{
public:
	bool Startup(FModuleContext& Context) override
	{
		State.Services = &Context.Services;
		State.Driver = std::this_thread::get_id();
		return Context.Services.Register<IUIBackend>(this);
	}

	void RequestStop(FModuleContext&) noexcept override
	{
		State.Stopping.store(true, std::memory_order_release);
	}

	bool IsStopping() const noexcept override
	{
		return State.Stopping.load(std::memory_order_acquire);
	}

	void Shutdown(FModuleContext& Context) noexcept override
	{
		// The manager has drained all service leases. No context can still be in use.
		Contexts.clear();
		try { (void)Context.Services.Unregister<IUIBackend>(this); }
		catch (...) {} // Module teardown also removes its remaining registrations.
	}

	IUIBackendContext* CreateContext() noexcept override
	{
		if (!State.OnDriver() || IsStopping()) return nullptr;
		try
		{
			return Contexts.emplace_back(std::make_unique<UIPrivate::FBackend>(State)).get();
		}
		catch (...) { return nullptr; }
	}

	void DestroyContext(IUIBackendContext* Context) noexcept override
	{
		if (!State.OnDriver() || !Context) return;
		const auto It = std::find_if(Contexts.begin(), Contexts.end(),
			[Context](const auto& Entry) { return Entry.get() == Context; });
		if (It != Contexts.end() && !(*It)->IsUpdating()) Contexts.erase(It);
	}

private:
	UIPrivate::FBackendState State;
	std::vector<std::unique_ptr<UIPrivate::FBackend>> Contexts;
};
} // namespace

MAHO_IMPLEMENT_MODULE(FImGuiModule, "UI", nullptr)
