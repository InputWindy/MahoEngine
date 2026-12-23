#include <EntryPoint.h>
#include <string_view>

int MahoMain(int argc, char* argv[])
{
    if (argc < 1 || !argv || !argv[0] || argv[argc] != nullptr)
        return 1;
    if (argc == 2 && std::string_view(argv[1]) == "test-exit")
        return 37;
    return (argc == 3 && std::string_view(argv[1]) == "one two" &&
            std::string_view(argv[2]) == "中文") ? 0 : 2;
}
