#include <Maho.h>
#include <EntryPoint.h>
#include <cstdio>
#include <string>

std::string ReadGreeting();
#if MAHO_PLATFORM_IOS
void ShowIOSStatus(int code);
#endif

static int RunSample(int argc, char* argv[])
{
    Maho::InstallFatalHandlers();
    const auto greeting = ReadGreeting();
    if (greeting.empty())
    {
        Maho::ReportError("Cannot read bundled Assets/hello.txt");
        return 2;
    }
    std::printf("%s\n", greeting.c_str());
    for (int i = 1; i < argc; ++i)
        std::printf("argv[%d]=%s\n", i, argv[i]);
    return 0;
}

int MahoMain(int argc, char* argv[])
{
    const int code = RunSample(argc, argv);
#if MAHO_PLATFORM_IOS
    ShowIOSStatus(code);
#endif
    return code;
}
