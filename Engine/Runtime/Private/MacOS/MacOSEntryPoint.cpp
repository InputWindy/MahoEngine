#include "../MahoMain.h"
#include <cstdio>
#include <cstdlib>
#include <exception>

int main(int argc, char* argv[])
{
    try {
        return MahoMain(argc, argv);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "MahoMain: %s\n", error.what());
    } catch (...) {
        std::fputs("MahoMain: unhandled exception\n", stderr);
    }
    return EXIT_FAILURE;
}
