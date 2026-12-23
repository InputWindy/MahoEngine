#pragma once

#include <RuntimeExport.h>
#include <Core/Module/ServiceRegistry.h>
#include <atomic>
#include <memory>
#include <string_view>

namespace Maho
{
class FTaskSystem;
class FWorkerPool;
class FThreadedServer;

namespace Detail
{
// The default argument is evaluated at the call site, including static plugins.
#if defined(MAHO_LOGICAL_MODULE_NAME)
static constexpr std::string_view AsyncModuleName = MAHO_LOGICAL_MODULE_NAME;
#else
static constexpr std::string_view AsyncModuleName{};
#endif

struct IMailbox
{
    virtual ~IMailbox() = default;
    virtual void Close() noexcept = 0;
};

class FThreadPool;
} // namespace Detail

// Each instance owns its task graph, frame ledger and admission boundary.
// Only the driving thread submits to the task system. Mailboxes and server
// posting are multi-producer.
class IAsyncContext
{
public:
    [[nodiscard]] virtual bool IsAccepting() const noexcept = 0;
    [[nodiscard]] virtual FTaskSystem& TaskSystem() noexcept = 0;
    [[nodiscard]] virtual const FWorkerPool& WorkerPool() noexcept = 0;

    // Internal lifetime protocol used by the typed mailbox and server facades.
    [[nodiscard]] virtual bool RegisterMailbox(std::weak_ptr<Detail::IMailbox> box) = 0;

protected:
    ~IAsyncContext() = default;

private:
    friend class FThreadedServer;
    virtual Detail::FThreadPool& Threads() noexcept = 0;
    virtual bool BeginPost() noexcept = 0;
    virtual void EndPost() noexcept = 0;
};

class IAsyncRuntime
{
public:
    [[nodiscard]] virtual IAsyncContext& Project() noexcept = 0;
    [[nodiscard]] virtual IAsyncContext* ForModule(std::string_view name) noexcept = 0;

protected:
    ~IAsyncRuntime() = default;
};
} // namespace Maho
