#pragma once

#include <Runtime/Async/Async.h>
#include <Core/Module/Module.h>

namespace Maho
{
// The engine alone drives these operations. A backend is owned by one entry
// invocation and must join its threads before destruction returns.
class IAsyncHost : public IAsyncRuntime
{
public:
    virtual ~IAsyncHost() = default;
    virtual void DrainProject() noexcept = 0;
    // Nonblocking. Close admission on first poll, including startup rollback.
    [[nodiscard]] virtual EModuleStopStatus PollStop(std::string_view module) noexcept = 0;
};

// The build manifest supplies a unique nonempty ExpectedName for each owner.
// Supply MAHO_ASYNC_SOURCE at configure time to replace the default backend.
[[nodiscard]] RUNTIME_API std::unique_ptr<IAsyncHost> CreateAsyncHost(
    unsigned workers, std::span<const FModuleSource> modules);
} // namespace Maho
