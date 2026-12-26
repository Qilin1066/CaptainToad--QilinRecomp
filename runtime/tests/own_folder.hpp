#pragma once
// A folder of this run's own for a test that can't clear it: one that ends in the program's stop, or keeps files open to
// its end. The test runs itself once more in it and clears it once that run is over.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <random>
#include <string>
#include <system_error>

#include <qilin/rt/file.hpp>

#if !defined(_WIN32)
#include <sys/wait.h>
#endif

namespace test {

// The run itself: nothing, and `folder` is its folder. The one around it: what the run answered.
inline std::optional<int> in_own_folder(const std::string& name, int argc, char** argv, std::filesystem::path& folder) {
    constexpr const char* kFolder = "TOAD_TEST_FOLDER";
    folder = qilin::rt::environment_path(kFolder);
    if (!folder.empty()) return std::nullopt;
    folder = std::filesystem::temp_directory_path() / (name + "_" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(folder);
    std::string call;
    for (int k = 0; k < argc; ++k) call += (k ? " \"" : "\"") + std::string(argv[k]) + "\"";
#if defined(_WIN32)
    call = "\"" + call + "\"";  // (cmd takes the outer ones off)
    _wputenv_s(L"TOAD_TEST_FOLDER", folder.c_str());
#else
    setenv(kFolder, folder.c_str(), 1);
#endif
    std::fflush(stdout);
    int answer = std::system(call.c_str());
#if !defined(_WIN32)
    answer = WIFEXITED(answer) ? WEXITSTATUS(answer) : 1;
#endif
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    if (ec) std::printf("(%s is left: %s)\n", name.c_str(), ec.message().c_str());
    return answer;
}

}  // namespace test
