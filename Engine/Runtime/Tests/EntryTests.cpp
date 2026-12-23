#include <EntryPoint.h>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <type_traits>

static_assert(std::is_empty_v<Maho::FEngineConfig>);

class FEntryTest final : public Maho::FEngineBase
{
    std::string_view Mode;

    bool OnParseCommandLine(int argc, const char* const* argv) override
    {
        std::puts("parse");
        if (argc < 1 || !argv || !argv[0] || argv[argc] != nullptr)
            return false;
        if (argc == 2)
        {
            Mode = argv[1];
            return Mode != "bad-args";
        }
        return argc == 3 && std::string_view(argv[1]) == "one two" &&
               std::string_view(argv[2]) == "中文";
    }

    bool OnStartup() override
    {
        std::puts("startup");
        if (Mode == "throw-start")
            throw std::runtime_error("test startup failure");
        return Mode != "bad-start";
    }

    int OnRun() override
    {
        std::puts("run");
        if (Mode == "throw")
            throw std::runtime_error("test run failure");
        return Mode == "test-exit" ? 37 : 0;
    }

    void OnShutdown() override
    {
        std::puts("shutdown");
        if (Mode == "throw-stop")
            throw std::runtime_error("test shutdown failure");
    }

public:
    ~FEntryTest() override { std::puts("destroy"); }
};

MAHO_IMPLEMENT_ENGINE(FEntryTest)
