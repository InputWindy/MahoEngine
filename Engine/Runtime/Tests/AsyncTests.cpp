#include <EntryPoint.h>

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <span>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

namespace
{
using namespace Maho;

#define REQUIRE(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "AsyncTests %d: %s\n", __LINE__, #expr); std::_Exit(2); \
} } while (false)

void Add(TWrite<int> value, int amount) { *value += amount; }

class FAsyncTests final : public FEngineBase
{
    std::string_view Mode;
    TMailbox<std::unique_ptr<int>> Imports;
    TMailbox<std::shared_ptr<int>> Pending;
    FThreadedServer AssetIO{"AssetIO"};
    std::weak_ptr<int> Capture;
    std::atomic<int> Completed{0};
    bool Shutdown = false;

    unsigned GetWorkerCount() const noexcept override { return 1; }

    bool OnParseCommandLine(int argc, const char* const* argv) override
    {
        if (argc == 2)
            Mode = argv[1];
        return true;
    }

    void LeavePendingWork()
    {
        auto token = std::make_shared<int>(0);
        Capture = token;
        Pending.Push(token);
        const auto waitForStop = [this, token] {
            while (IsAcceptingTasks())
                std::this_thread::yield();
            ++Completed;
        };
        REQUIRE(AssetIO.TryPost(waitForStop));
        REQUIRE(TaskSystem().AddTask("Exit", [&](FTaskBuilder&) { return waitForStop; }).IsValid());
        REQUIRE(!Pending.Empty() && !AssetIO.IsIdle());
    }

    bool OnStartup() override
    {
        REQUIRE(IsAcceptingTasks() && WorkerPool().GetWorkerCount() == 1);
        REQUIRE(AssetIO.Initialize());
        REQUIRE(TaskSystem().Advance(1).Frame == 1);
        if (Mode.empty() || Mode == "throw-run")
            return true;
        LeavePendingWork();
        if (Mode == "throw-start")
            throw std::runtime_error("test startup failure");
        return false;
    }

    int OnRun() override
    {
        auto& system = TaskSystem();
        const auto caller = std::this_thread::get_id();
        AssetIO.Post([this, value = std::make_unique<int>(4)]() mutable {
            REQUIRE(AssetIO.IsServerThread());
            Imports.Push(std::move(value));
        });
        REQUIRE(AssetIO.Invoke([&] {
            REQUIRE(std::this_thread::get_id() != caller);
            return AssetIO.Invoke([this] {
                Imports.Emplace(std::make_unique<int>(2));
                return AssetIO.IsServerThread();
            });
        }));
        AssetIO.Flush();

        // Mix range and element writes. The final reader declares no explicit dependencies.
        std::array<int, 9> values{};
        int sum = 0;
        (void)system.ParallelFor("Fill", values.size(), 4, [&](FTaskBuilder& b) {
            auto out = b.WriteSpan(values);
            return [out](std::size_t begin, std::size_t end) {
                for (auto i = begin; i < end; ++i)
                    out[i] = static_cast<int>(i + 1);
            };
        });
        FTaskBuffer buffer;
        buffer.Begin();
        buffer.Record<&Add>(values.size());
        REQUIRE(buffer.End() == values.size());
        FTaskSupplies supplies;
        supplies.Add<&Add>(std::span{values}, 10);
        REQUIRE(system.Submit(buffer, supplies) == values.size());
        REQUIRE(system.Dispatch<&Add>(Write(values[0]), 3).IsValid());
        (void)system.AddTask("Sum", [&](FTaskBuilder& b) {
            auto in = b.ReadSpan(values);
            auto out = b.Write(sum);
            return [in, out] { for (int value : in) *out += value; };
        });
        system.Wait();
        REQUIRE(sum == 138);

        // Neither Flush nor a completed frame consumes another domain's messages.
        TEventChannel<std::unique_ptr<int>> delivered;
        REQUIRE(system.Advance(2).Frame == 2);
        REQUIRE(!Imports.Empty() && delivered.Empty());
        (void)system.AddTask("DrainImports", [&](FTaskBuilder& b) {
            auto inbox = b.Write(Imports);
            auto events = b.Write(delivered);
            return [inbox, events] { inbox->DrainTo(*events); };
        });
        int result = 0;
        auto consumer = system.AddTask("ReadImports", [&](FTaskBuilder& b) {
            auto events = b.Read(delivered);
            auto out = b.Write(result);
            return [events, out, base = std::make_unique<int>(10)] {
                for (const auto& value : *events)
                    *out = *out * *base + *value;
            };
        });
        system.Wait(consumer);
        REQUIRE(Imports.Empty() && delivered.Size() == 2 && result == 42);
        LeavePendingWork();
        if (Mode == "throw-run")
            throw std::runtime_error("test run failure");
        return 0;
    }

    void CheckDrained() const
    {
        REQUIRE(!IsAcceptingTasks() && Completed == 2);
        REQUIRE(Pending.Empty() && Capture.expired());
    }

    void OnShutdown() override
    {
        REQUIRE((Mode.empty() || Mode == "throw-run") && !Shutdown);
        CheckDrained();
        REQUIRE(!AssetIO.TryPost([] {}));
        Pending.Push(std::make_shared<int>(1));
        REQUIRE(Pending.Empty());
        REQUIRE(!TaskSystem().AddTask("Rejected", [](FTaskBuilder&) { return [] {}; }).IsValid());
        AssetIO.Shutdown();
        Shutdown = true;
    }

public:
    ~FAsyncTests() override
    {
        REQUIRE(Shutdown == (Mode.empty() || Mode == "throw-run"));
        CheckDrained();
        std::puts("drained");
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FAsyncTests)
