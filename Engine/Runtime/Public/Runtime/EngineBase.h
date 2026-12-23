#pragma once

#include <Runtime/Async/Async.h>
#include <memory>

namespace Maho
{
// Projects derive their own configuration and keep it on their engine instance.
struct FEngineConfig {};

namespace Detail
{
int RunEngine(int argc, const char* const* argv);
}

class FEngineBase
{
public:
    FEngineBase();
    virtual ~FEngineBase();
    FEngineBase(const FEngineBase&) = delete;
    FEngineBase& operator=(const FEngineBase&) = delete;

protected:
    // Arguments are borrowed for this entry invocation. Parse into project-owned state.
    virtual bool OnParseCommandLine(int, const char* const*) { return true; }
    // Read once after parsing. Zero selects the backend's default.
    virtual unsigned GetWorkerCount() const noexcept { return 0; }
    virtual bool OnStartup() { return true; }
    virtual int OnRun() { return 0; }
    // Called once after successful startup, including when OnRun throws.
    virtual void OnShutdown() {}
protected:
    // Available from OnStartup. Project admission closes and accepted tasks
    // drain before OnShutdown or destruction following failed startup.
    [[nodiscard]] FTaskSystem& TaskSystem() const noexcept;
    [[nodiscard]] const FWorkerPool& WorkerPool() const noexcept;
    [[nodiscard]] bool IsAcceptingTasks() const noexcept;
private:
    friend int Detail::RunEngine(int, const char* const*);
    int Execute(int argc, const char* const* argv);
    [[nodiscard]] IAsyncContext& Project() const noexcept;
    struct FHost;
    std::unique_ptr<FHost> Host;
};
} // namespace Maho
