#include <Runtime/Async/AsyncHost.h>
#include <Core/Diagnostics/Assertion.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <latch>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;

template<class T>
concept AcceptsReadSpan = requires(FTaskBuilder& builder, T&& input) {
    ReadSpan(std::forward<T>(input));
    builder.ReadSpan(std::forward<T>(input));
};
static_assert(AcceptsReadSpan<std::vector<int>&> && AcceptsReadSpan<const std::vector<int>&>);
static_assert(AcceptsReadSpan<std::span<int>> && !AcceptsReadSpan<std::vector<int>>);

void WaitForStop(IAsyncHost& host, std::string_view module)
{
    auto status = host.PollStop(module);
    while (status == EModuleStopStatus::Pending)
    {
        std::this_thread::yield();
        status = host.PollStop(module);
    }
    MAHO_VERIFY(status == EModuleStopStatus::Ready);
}

void CheckShutdownRace()
{
    FThreadedServer target{"Target"}, producer{"Producer"};
    MAHO_VERIFY(target.Initialize() && producer.Initialize());
    std::latch started(1);
    int accepted = 0, executed = 0;
    producer.Post([&] {
        while (target.TryPost([&] { ++executed; }))
        {
            if (++accepted == 1)
                started.count_down();
            if (accepted == 1024)
                break;
        }
        try
        {
            target.Invoke([&] { ++executed; });
            ++accepted;
        }
        catch (const std::logic_error&) {}
    });
    started.wait();
    target.Shutdown();
    producer.Flush();
    MAHO_VERIFY(executed == accepted && accepted > 0);
}

void CheckGraphTrace(IAsyncHost& host)
{
    auto& trace = GetTaskTrace();
    trace.Clear();
    trace.SetEnabled(true);
    auto& first = host.ForModule("First")->TaskSystem();
    auto& second = host.ForModule("Second")->TaskSystem();
    first.Advance(1);
    second.Advance(1);
    auto a = first.AddTask("FirstRoot", [](FTaskBuilder&) { return [] {}; });
    auto b = second.AddTask("SecondRoot", [](FTaskBuilder&) { return [] {}; });
    MAHO_VERIFY(a.IsValid() && b.IsValid());
    (void)first.AddTask("Child", [a](FTaskBuilder& builder) {
        builder.DependsOn(a);
        return [] {};
    });
    first.Wait();
    second.Wait();
    trace.SetEnabled(false);
#if MAHO_WITH_TRACE
    MAHO_VERIFY(trace.RecordedEventCount() == 3 && trace.RecordedEdgeCount() == 1);
    const auto dot = trace.ExportGraphvizDot();
    auto node = [&](std::string_view name) {
        auto label = dot.find(" [label=\"" + std::string(name));
        MAHO_VERIFY(label != std::string::npos);
        auto start = dot.rfind(' ', label - 1) + 1;
        return dot.substr(start, label - start);
    };
    MAHO_VERIFY(node("FirstRoot") != node("SecondRoot"));
    MAHO_VERIFY(dot.find(node("FirstRoot") + " -> " + node("Child")) != std::string::npos);
#else
    MAHO_VERIFY(trace.RecordedEventCount() == 0 && trace.RecordedEdgeCount() == 0);
#endif
    trace.Clear();
}

void CheckOwners(IAsyncHost& host)
{
    auto* first = host.ForModule("First");
    auto* second = host.ForModule("Second");
    MAHO_VERIFY(first && second && first != second && !host.ForModule("Unknown"));
    MAHO_VERIFY(host.PollStop("Unknown") == EModuleStopStatus::Failed);
    MAHO_VERIFY(&first->WorkerPool() == &second->WorkerPool());
    MAHO_VERIFY(&first->TaskSystem() != &second->TaskSystem());

    FThreadedServer audio{"Audio", "First"}, other{"Audio", "Second"};
    MAHO_VERIFY(audio.Initialize() && other.Initialize());
    const auto id = audio.Invoke([] { return std::this_thread::get_id(); });
    MAHO_VERIFY(id != other.Invoke([] { return std::this_thread::get_id(); }));

    // Two different producers transfer move-only messages to a single consumer.
    TMailbox<std::unique_ptr<int>> messages{"First"};
    auto produce = [&](int offset) {
        for (int i = 0; i < 128; ++i)
            messages.Push(std::make_unique<int>(offset + i));
    };
    audio.Post([&] { produce(0); });
    other.Post([&] { produce(128); });
    audio.Flush();
    other.Flush();
    std::vector<std::unique_ptr<int>> out;
    out.push_back(std::make_unique<int>(256));
    messages.Drain(out);
    MAHO_VERIFY(messages.Empty() && out.size() == 257 && *out.front() == 256);
    std::sort(out.begin(), out.end(), [](auto& a, auto& b) { return *a < *b; });
    for (int i = 0; i < 257; ++i)
        MAHO_VERIFY(*out[i] == i);

    // Even a message that was never drained must finish destruction before
    // the host can unload this module. Poll must not run its destructor inline.
    std::latch destroying(1), release(1);
    TMailbox<std::shared_ptr<void>> pending{"First"};
    pending.Emplace(nullptr, [&](void*) {
        destroying.count_down();
        release.wait();
    });
    MAHO_VERIFY(host.PollStop("First") == EModuleStopStatus::Pending);
    destroying.wait();
    MAHO_VERIFY(host.PollStop("First") == EModuleStopStatus::Pending);
    MAHO_VERIFY(!audio.TryPost([] {}));
    messages.Emplace(std::make_unique<int>(0));
    MAHO_VERIFY(messages.Empty());
    MAHO_VERIFY(other.Invoke([] { return 42; }) == 42);
    release.count_down();
    WaitForStop(host, "First");
    MAHO_VERIFY(pending.Empty());
    MAHO_VERIFY(!first->IsAccepting() && second->IsAccepting());

    // An exception crosses Invoke synchronously; the same server remains usable.
    bool caught = false;
    try { other.Invoke([&] { if (other.IsServerThread()) throw 7; }); }
    catch (int error) { caught = error == 7; }
    MAHO_VERIFY(caught);
    other.Shutdown();
    caught = false;
    try { other.Invoke([] {}); }
    catch (const std::logic_error&) { caught = true; }
    MAHO_VERIFY(caught && other.Initialize());
    MAHO_VERIFY(other.Invoke([&] { return other.IsServerThread(); }));
    other.Shutdown();
}

void AddValue(TWrite<int> dst, int n) { *dst += n; }

void CheckTaskSystem(FTaskSystem& tasks)
{
    // Force multiple arena growths and reuse of graph slots while frames retire.
    std::array<int, 400> values{};
    FTaskBuffer buffer;
    buffer.Begin();
    buffer.Record<&AddValue>(values.size());
    MAHO_VERIFY(buffer.End() == values.size());
    FTaskSupplies supplies;
    for (auto& value : values)
        supplies.Add<&AddValue>(Write(value), 1);
    for (std::uint64_t frame = 1; frame <= 8; ++frame)
    {
        auto advance = tasks.Advance(frame);
        MAHO_VERIFY(advance.RetiredFrame == (frame <= 2 ? 0 : frame - 2));
        MAHO_VERIFY(tasks.Submit(buffer, supplies) == values.size());
    }
    tasks.Wait();
    for (int value : values)
        MAHO_VERIFY(value == 8);

    auto batch = tasks.Dispatch<&AddValue>(std::span{values}, 1);
    tasks.Wait(batch);
    for (int value : values)
        MAHO_VERIFY(value == 9);
}

void CheckMailboxLifetime()
{
    TMailbox<int> previous;
    auto& registry = GetServiceRegistry();
    for (int run = 0; run < 2; ++run)
    {
        auto host = CreateAsyncHost(1, {});
        MAHO_VERIFY(registry.Register<IAsyncRuntime>(host.get()));
        previous.Push(run);
        MAHO_VERIFY(previous.Empty() == (run != 0));
        host->DrainProject();
        MAHO_VERIFY(previous.Empty());
        MAHO_VERIFY(registry.Unregister<IAsyncRuntime>(host.get()));
    }
    previous.Push(2);
    MAHO_VERIFY(previous.Empty());
}

void CheckConsumerStop(IAsyncHost& host)
{
    // The provider cannot release the only worker until the consumer stops.
    std::latch destroying(1), release(1);
    std::atomic<bool> destroyed{false};
    std::atomic<bool> completed{false};
    auto& work = host.ForModule("Consumer")->TaskSystem();
    work.Advance(1);
    MAHO_VERIFY(work.AddTask("PendingConsumer", [&](FTaskBuilder&) {
        return [&] { completed = true; };
    }).IsValid());
    TMailbox<std::shared_ptr<void>> pending{"Consumer"};
    pending.Emplace(nullptr, [&](void*) {
        MAHO_VERIFY(completed);
        destroying.count_down();
        release.wait();
        destroyed = true;
    });
    MAHO_VERIFY(!pending.Empty());
    while (!destroying.try_wait())
    {
        MAHO_VERIFY(host.PollStop("Consumer") == EModuleStopStatus::Pending);
        std::this_thread::yield();
    }
    MAHO_VERIFY(host.PollStop("Consumer") == EModuleStopStatus::Pending);
    release.count_down();
    WaitForStop(host, "Consumer");
    MAHO_VERIFY(destroyed && pending.Empty() && host.ForModule("Provider")->IsAccepting());
}

struct FChunkCounts
{
    int Copies = 0;
    std::atomic<int> Completed{0};
};

struct FThrowingChunk
{
    std::shared_ptr<FChunkCounts> Counts;

    explicit FThrowingChunk(const std::shared_ptr<FChunkCounts>& counts) : Counts(counts) {}
    FThrowingChunk(FThrowingChunk&&) noexcept = default;
    FThrowingChunk(const FThrowingChunk& other) : Counts(other.Counts)
    {
        if (++Counts->Copies == 3)
            throw 3;
    }

    void operator()(std::size_t, std::size_t) const { ++Counts->Completed; }
};

void CheckParallelForFailure(FTaskSystem& tasks)
{
    // With the worker occupied the driver executes every chunk. A shared
    // mutable functor would leak one chunk's private state into the next.
    std::array<int, 8> results{};
    auto batch = tasks.ParallelFor("PrivateState", results.size(), 1, [&](FTaskBuilder& b) {
        auto out = b.WriteSpan(results);
        return [out, state = std::array<int, 32>{}](std::size_t first, std::size_t) mutable {
            out[first] = ++state[0];
        };
    });
    tasks.Wait(batch);
    for (int result : results)
        MAHO_VERIFY(result == 1);

    auto counts = std::make_shared<FChunkCounts>();
    bool caught = false;
    try
    {
        (void)tasks.ParallelFor("ThrowOnCopy", 4, 1, [&](FTaskBuilder&) {
            return FThrowingChunk{counts};
        });
    }
    catch (int error) { caught = error == 3; }

    // Before Wait can help, either no chunks were submitted or both earlier
    // chunks finished and released their captures during unwinding.
    MAHO_VERIFY(caught && counts.use_count() == 1);
    const int completed = counts->Completed;
    MAHO_VERIFY(completed == 0 || completed == 2);
    int value = 0;
    MAHO_VERIFY(tasks.Dispatch<&AddValue>(Write(value), 1).IsValid());
    tasks.Wait();
    MAHO_VERIFY(value == 1 && counts->Completed == completed);
}

void CopyValue(TWrite<int> dst, TRead<int> src) { *dst = *src; }

void CheckReadSupplies(FTaskSystem& tasks)
{
    std::array<int, 4> values{10, 20, 30, 40}, dispatched{}, submitted{};
    FTaskBuffer buffer;
    buffer.Begin();
    buffer.Record<&CopyValue>();
    MAHO_VERIFY(buffer.End() == 1);
    FTaskSupplies supplies;
    for (std::size_t i = 0; i < values.size(); ++i)
    {
        // Reads must see the preceding task's write, even though both supply
        // arenas are cleared and reused before any of these tasks can run.
        MAHO_VERIFY(tasks.Dispatch<&AddValue>(Write(values[i]), 1).IsValid());
        MAHO_VERIFY(tasks.Dispatch<&CopyValue>(Write(dispatched[i]), Read(values[i])).IsValid());
        supplies.Add<&CopyValue>(Write(submitted[i]), Read(values[i]));
        MAHO_VERIFY(tasks.Submit(buffer, supplies) == 1);
        supplies.Clear();
    }
    tasks.Wait();
    constexpr std::array<int, 4> expected{11, 21, 31, 41};
    MAHO_VERIFY(values == expected && dispatched == expected && submitted == expected);
}

void CheckIsolatedWait()
{
    constexpr FModuleSource modules[]{{nullptr, nullptr, "Provider"}, {nullptr, nullptr, "Consumer"}};
    auto host = CreateAsyncHost(1, modules);
    auto& registry = GetServiceRegistry();
    MAHO_VERIFY(registry.Register<IAsyncRuntime>(host.get()));
    auto& plugin = host->ForModule("Provider")->TaskSystem();
    auto& project = host->Project().TaskSystem();
    std::latch occupied(1), resume(1);
    std::atomic<bool> ranPlugin{false};
    plugin.Advance(1);
    project.Advance(1);
    (void)plugin.AddTask("OccupyWorker", [&](FTaskBuilder&) {
        return [&] { occupied.count_down(); resume.wait(); };
    });
    occupied.wait();
    CheckConsumerStop(*host);
    (void)plugin.AddTask("PluginOnly", [&](FTaskBuilder&) {
        return [&] { ranPlugin = true; };
    });
    CheckParallelForFailure(project);
    CheckReadSupplies(project);
    bool ranProject = false;
    (void)project.AddTask("ProjectOnly", [&](FTaskBuilder&) {
        return [&] { ranProject = true; };
    });
    host->DrainProject();
    MAHO_VERIFY(ranProject && !ranPlugin);
    resume.count_down();
    plugin.Wait();
    MAHO_VERIFY(ranPlugin);
    WaitForStop(*host, "Provider");
    MAHO_VERIFY(registry.Unregister<IAsyncRuntime>(host.get()));
}
} // namespace

int main()
{
    using namespace Maho;
    CheckMailboxLifetime();
    CheckIsolatedWait();
    constexpr FModuleSource modules[]{{nullptr, nullptr, "First"}, {nullptr, nullptr, "Second"}};
    auto host = CreateAsyncHost(2, modules);
    auto& registry = GetServiceRegistry();
    MAHO_VERIFY(registry.Register<IAsyncRuntime>(host.get()));
    CheckShutdownRace();
    CheckGraphTrace(*host);
    CheckOwners(*host);
    CheckTaskSystem(host->Project().TaskSystem());
    host->DrainProject();
    MAHO_VERIFY(registry.Unregister<IAsyncRuntime>(host.get()));
}
