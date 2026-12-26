#pragma once
// What the runtime core needs from the host operating system: fixed-address memory, threads, time, files and the
// log. platform.cpp implements it for Windows and for POSIX systems (Linux, macOS, Android).
#include <cstdint>
#include <cstdio>
#include <string>
#include <system_error>
#include <vector>

namespace nx::plat {

// ---- memory: guest addresses are host addresses, so ranges are reserved at fixed addresses ----
bool reserve(uint64_t addr, uint64_t size);  // exactly at addr, no access
bool commit(uint64_t addr, uint64_t size);   // read/write (within a reservation)
void decommit(uint64_t addr, uint64_t size);
void release(uint64_t addr, uint64_t size);  // a reservation, given back whole
// The process's own mappings in [lo, hi), one line each ("  mapped <start>..<end> tag <t> protection <p>", Linux and
// Android: "  mapped <start>..<end> <path>").
std::string mappings(uint64_t lo, uint64_t hi);
// The same, each with what it is: a program or library's path, or the kind of memory (Linux: /proc/self/maps;
// Windows: VirtualQuery, a whole allocation each; Apple systems: vm_region).
struct Mapped {
    uint64_t start, end;
    std::string what;
};
std::vector<Mapped> mapped(uint64_t lo, uint64_t hi);
// One past the highest address the process can map (2^39 on a 39-bit arm64 Linux, 2^47 on x86-64); 0 when not known.
uint64_t address_top();
// Windows: what the player should change when Exploit protection moved the program in memory (Mandatory ASLR) or,
// with `failed`, when the guest's ranges could not be reserved (it may have scattered the process's own memory);
// empty when there is nothing to say. Elsewhere empty.
std::string address_space_advice(bool failed);

// ---- threads and time ----
using ThreadFn = void (*)(void*);
void start_thread(ThreadFn fn, void* arg, size_t stack_size);
[[noreturn]] void exit_thread();
[[noreturn]] void exit_process(int code);
// Register before starting the guest. Called only for orderly guest exits.
void set_guest_exit_cleanup(void (*cleanup)());
[[noreturn]] void exit_guest();
void sleep_ns(int64_t ns);
// Windows: the system's timer at 1 ms for this process, so the guest's timed waits (events, condition variables,
// address waits) end when they should rather than at the next 15.6 ms tick. Elsewhere nothing.
void fine_timer();
void yield();
void set_thread_name(const char* name);
// The calling thread runs the game: ahead of the computer's other work (qilin/rt/game_priority.hpp); on a Mac the
// program is also kept from being put to sleep in slices.
void game_thread();
int64_t current_thread_id();
uint64_t monotonic_ns();

// ---- files (UTF-8 paths) ----
FILE* fopen_utf8(const std::string& path, const char* mode);
// Positional read without changing the stream cursor. EOF is a short read
// without an error. A failed read may have completed part of the request.
uint64_t read_at(FILE* f, int64_t offset, void* buffer, uint64_t size, std::error_code* error = nullptr);
int64_t file_size(FILE* f);

// This process's memory, in bytes: what of it is in the computer's memory now, the most that ever was, and what is its
// own whether in memory or paged out (0: this system doesn't say).
struct MemoryUsed {
    uint64_t resident = 0, most = 0, own = 0;
};
MemoryUsed memory_used();
// What of it is in memory now by kind: the pages from `from` up to `to` (the game's own memory), those of files and
// programs (their code, mapped files), and the rest, which this program and the graphics driver asked for. A slow look
// (every page). All 0: this system doesn't say.
struct MemoryKinds {
    uint64_t within = 0, files = 0, rest = 0;
};
MemoryKinds memory_kinds(uint64_t from, uint64_t to);

// ---- faults ----
// Called on what ends the program without its asking, in any thread: an access violation, any other exception nothing
// handles, a fatal signal, an abort, the C library stopping it. `what` says which and where, in words
// (qilin/host/crash_report.hpp); one report at a time. On POSIX it runs in the signal's handler. It should end the
// process.
using FaultFn = void (*)(const char* what);
void set_fault_handler(FaultFn fn);
// A spare stack for that report when the thread's own has overflowed (start_thread's threads get one).
void prepare_fault_stack();

// ---- output ----
void log_line(const char* line);  // stderr (and the debugger on Windows)

}  // namespace nx::plat
