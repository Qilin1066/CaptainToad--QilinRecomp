#pragma once
// Running another program (the kit's Python, for the lifter) with this
// process's standard output and error, and waiting for it.
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace toad {

// Why a program of the download didn't start and what the player can do about it, by the system's error code (GetLastError
// on Windows, errno elsewhere). Empty for a code that says nothing of its own.
enum class System { Windows, MacOS, Linux };
std::string start_advice(System system, int code);

// The program's exit code, or -1 with `error` set when it couldn't start
// (or ended by a signal: -1 too, with the signal in `error`).
int run_program(const std::filesystem::path& program, const std::vector<std::string>& args, std::string& error);

// Bytes of memory free now (macOS, which doesn't say: a third of what the Mac has), or 0.
uint64_t free_memory();

// Windows' command-line quoting of one argument (CommandLineToArgvW's rules).
std::wstring quote_windows_argument(const std::wstring& arg);

// How much of the game's code to lift (recomp --reach): `wanted`, "full" or "short"; full when it is empty, or when the
// game has called something that a short lift left out (lift-full.txt, runtime/src/left_out.hpp). "" for anything else.
std::string lift_reach(const std::filesystem::path& game, const std::string& wanted);

}  // namespace toad
