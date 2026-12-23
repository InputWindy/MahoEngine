#include <Maho.h>
#include <atomic>
#include <cstring>
#include <exception>
#include <thread>
#include <vector>
#include <stdexcept>

static_assert(MAHO_COMPILER_CLANG + MAHO_COMPILER_MSVC + MAHO_COMPILER_GCC == 1);
static_assert(MAHO_BUILD_DEVELOPMENT == MAHO_DO_CHECK);
static_assert(MAHO_BUILD_DEVELOPMENT == MAHO_DO_ENSURE);
static_assert(sizeof(void*) == 8);

std::atomic<int> Reports{};
void Count(bool, const char*) { ++Reports; }
void FailOnce() { MAHO_ENSURE(false); }

int main(int argc, char** argv)
{
    if (argc == 2 && std::strcmp(argv[1], "fatal") == 0)
    {
        MAHO_VERIFY(false);
        return 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "terminate") == 0)
    {
        Maho::InstallFatalHandlers();
        try { throw std::runtime_error("Maho terminate test"); }
        catch (...) { std::terminate(); }
    }
    if (argc == 2 && std::strcmp(argv[1], "check") == 0)
    {
        MAHO_CHECK(false);
        return 0;
    }
    int checks = 0;
    int verifies = 0;
    MAHO_CHECK(++checks == 1);
    MAHO_CHECKF(++checks == 2, "count=%d", checks);
    MAHO_VERIFY(++verifies == 1);
    if (checks != 2 * MAHO_BUILD_DEVELOPMENT || verifies != 1)
        return 1;

    Maho::SetErrorSink(Count);
    Maho::ReportError("expected test diagnostic");
    std::vector<std::thread> workers;
    for (int n = 0; n < 8; ++n)
        workers.emplace_back(FailOnce);
    for (auto& worker : workers)
        worker.join();
    Maho::SetErrorSink(nullptr);
    if (Reports != 1 + MAHO_BUILD_DEVELOPMENT)
        return 2;

    Maho::FModuleManager empty;
    if (!empty.InstallBatch({}) || empty.InstalledCount() != 0 || !empty.UninstallAll())
        return 5;

    Maho::FServiceRegistry registry;
    int value = 7;
    if (!registry.Register(&value))
        return 3;
    auto lease = registry.Acquire<int>();
    if (!lease || &*lease != &value || !registry.Unregister(&value) ||
        registry.Count() != 0 || registry.Acquire<int>() || *lease != 7)
        return 4;
    return 0;
}
