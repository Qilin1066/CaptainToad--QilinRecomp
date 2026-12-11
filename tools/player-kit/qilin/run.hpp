#pragma once
// Running another program (the kit's Python, for the lifter) with this
// process's standard output and error, and waiting for it.
#include <filesystem>
#include <string>
#include <vector>

namespace toad {

// The program's exit code, or -1 with `error` set when it couldn't start
// (or ended by a signal: -1 too, with the signal in `error`).
int run_program(const std::filesystem::path& program, const std::vector<std::string>& args, std::string& error);

// Windows' command-line quoting of one argument (CommandLineToArgvW's rules).
std::wstring quote_windows_argument(const std::wstring& arg);

}  // namespace toad
