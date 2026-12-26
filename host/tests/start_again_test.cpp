// start_again.hpp: the program begun again has the arguments it was started with, an empty one and one with a space too.
// (Run with them: see CMakeLists.txt.)
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include "qilin/host/start_again.hpp"

static int fail(const char* what) {
    std::printf("FAIL: %s\n", what);
    return 1;
}

int main(int argc, char** argv) {
    static const char* const kWant[] = {"one", "two words", "", "last"};
    bool same = argc == 5;
    for (int i = 1; same && i < argc; ++i) same = std::strcmp(argv[i], kWant[i - 1]) == 0;
    if (!same) return fail("the arguments");
    if (!qilin::host::can_start_again()) return 0;
    const char* const file = std::getenv("QILIN_START_AGAIN_TEST");
    if (file) {  // the second start
        std::ofstream(file) << "there";
        return 0;
    }
    std::error_code ec;
    const std::string mark = "start_again_test.mark";
    std::filesystem::remove(mark, ec);
#if defined(_WIN32)
    _putenv_s("QILIN_START_AGAIN_TEST", mark.c_str());
#else
    setenv("QILIN_START_AGAIN_TEST", mark.c_str(), 1);
#endif
    if (!qilin::host::start_again()) return fail("not begun again");
    for (int i = 0; i < 100; ++i) {  // (Windows: the other process is on its own)
        if (std::filesystem::exists(mark, ec)) {
            std::filesystem::remove(mark, ec);
            std::puts("begun again");
            return 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return fail("the second start never came");
}
