#include <Maho.h>
#include <EntryPoint.h>
#include <cstdio>
#include <string>
#include <vector>

std::string ReadGreeting();
#if MAHO_PLATFORM_IOS
void ShowIOSStatus(int code);
#endif

struct FSampleConfig : Maho::FEngineConfig
{
    std::vector<std::string> Arguments;
};

class FMinimalApp final : public Maho::FEngineBase
{
    FSampleConfig Config;

    bool OnParseCommandLine(int argc, const char* const* argv) override
    {
        for (int i = 1; i < argc; ++i)
            Config.Arguments.emplace_back(argv[i]);
        return true;
    }

    int OnRun() override
    {
        Maho::InstallFatalHandlers();
        const auto greeting = ReadGreeting();
        const int code = greeting.empty() ? 2 : 0;
        if (greeting.empty())
            Maho::ReportError("Cannot read bundled Assets/hello.txt");
        else
        {
            std::printf("%s\n", greeting.c_str());
            for (std::size_t i = 0; i < Config.Arguments.size(); ++i)
                std::printf("argv[%zu]=%s\n", i + 1, Config.Arguments[i].c_str());
        }
#if MAHO_PLATFORM_IOS
        ShowIOSStatus(code);
#endif
        return code;
    }
};

MAHO_IMPLEMENT_ENGINE(FMinimalApp)
