#if defined(_MSC_VER)
#  define _CRT_SECURE_NO_WARNINGS
#endif
#include <Core/Diagnostics/Assertion.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Runtime/Async/Async.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>

namespace
{
using namespace Maho;

struct FAsyncConsumer final : IModule
{
    TServiceLease<IAsyncRuntime> Runtime;
    IAsyncContext* Scope = nullptr;
    FThreadedServer AssetIO{"AssetIO"};
    TMailbox<std::unique_ptr<std::string>> Completed;
    TEventChannel<std::unique_ptr<std::string>> Events;
    std::atomic<bool> Entered{false};
    std::atomic<bool> Release{false};

    // Hold only the last capture, after the callback itself has returned.
    struct FCapture
    {
        FAsyncConsumer& Owner;
        bool Invoked = false;
        explicit FCapture(FAsyncConsumer& owner) : Owner(owner) {}
        ~FCapture()
        {
            if (!Invoked) // Rejection must not block the submitting thread.
                return;
            Owner.Entered.store(true);
            Owner.Entered.notify_one();
            Owner.Release.wait(false);
            std::puts("capture");
        }
    };

    bool Startup(FModuleContext& context) override
    {
        auto log = GetLog(context.Services);
        MAHO_VERIFY(log);
        log->SetConsoleStream(ELogConsoleStreamType::None);
        Runtime = context.Services.Acquire<IAsyncRuntime>();
        MAHO_VERIFY(Runtime);
        Scope = Runtime->ForModule(MAHO_LOGICAL_MODULE_NAME);
        MAHO_VERIFY(Scope && Scope->IsAccepting());
        MAHO_VERIFY(AssetIO.Initialize());
        AssetIO.Post([this] {
            MAHO_VERIFY(AssetIO.IsServerThread());
            Completed.Push(std::make_unique<std::string>("plugin-start"));
        });
        AssetIO.Flush();
        MAHO_VERIFY(!Completed.Empty());

        auto& tasks = Scope->TaskSystem();
        tasks.Advance(1);
        const auto drain = tasks.AddTask("DrainMailbox", [this](FTaskBuilder& builder) {
            auto box = builder.Write(Completed);
            auto out = builder.Write(Events);
            return [box, out] { box->DrainTo(*out); };
        });
        const auto consume = tasks.AddTask("ConsumeImports", [this](FTaskBuilder& builder) {
            auto in = builder.Read(Events);
            return [in] {
                MAHO_VERIFY(in->Size() == 1);
                auto writer = GetLog();
                MAHO_VERIFY(writer);
                for (const auto& event : *in)
                    writer->LogRaw(ELogLevel::Info, "Async", *event);
            };
        });
        MAHO_VERIFY(drain.IsValid() && consume.IsValid());
        tasks.Wait();
        MAHO_VERIFY(Completed.Empty());
        Events.Clear();

        // The next batch is never consumed. The host must release it on both
        // normal shutdown and startup rollback, while the DLL is still loaded.
        AssetIO.Post([this, token = std::make_unique<FCapture>(*this)] {
            Completed.Push(std::make_unique<std::string>("unconsumed"));
            token->Invoked = true;
        });
        Entered.wait(false);
        MAHO_VERIFY(!Completed.Empty());
        std::puts("plugin");
        return !std::getenv("MAHO_TEST_FAIL_ASYNC_PLUGIN");
    }

    void RequestStop(FModuleContext&) noexcept override
    {
        MAHO_VERIFY(!Entered.load() || !AssetIO.IsIdle());
        std::puts("stop");
    }

    EModuleStopStatus PollStop(FModuleContext&) noexcept override
    {
        if (Entered.load() && !Release.load())
        {
            // The engine fence must have closed this owner without blocking
            // the host or closing the Log dependency's separate scope.
            MAHO_VERIFY(!Scope->IsAccepting());
            try { MAHO_VERIFY(!AssetIO.TryPost([] {})); }
            catch (...) { return EModuleStopStatus::Failed; }
            Release.store(true);
            Release.notify_one();
        }
        return AssetIO.IsIdle() ? EModuleStopStatus::Ready : EModuleStopStatus::Pending;
    }

    void Shutdown(FModuleContext& context) override
    {
        MAHO_VERIFY(AssetIO.IsIdle() && Completed.Empty());
        AssetIO.Shutdown();
        auto log = GetLog(context.Services);
        MAHO_VERIFY(log);
        log->LogRaw(ELogLevel::Info, "Async", "plugin-shutdown");
        std::puts("shutdown");
    }

    ~FAsyncConsumer() override
    {
        MAHO_VERIFY(AssetIO.IsIdle() && Completed.Empty());
        std::puts("destroy");
    }
};

constexpr const char* Dependencies[] = {"Log", nullptr};
} // namespace

MAHO_IMPLEMENT_MODULE(FAsyncConsumer, "AsyncConsumer", Dependencies)
