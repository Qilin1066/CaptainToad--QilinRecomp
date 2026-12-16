// Where the runtime's messages go, and what a crash says (system.cpp).
//
// Everything rt::log and rt::fatal print goes to stderr and, once a log file
// is set, to it too: on Windows the game's console closes with it, so the
// file is what's left to read after a crash. A crash the runtime didn't
// catch itself (an access violation, an illegal instruction) is reported by
// install_crash_handler's handler: what happened, and the guest's registers
// and call stack on the thread it happened on.
#pragma once

#include <cstdio>

namespace qilin::rt {

struct Cpu;

// Mirror the messages to `file` (open for writing; nullptr: stderr only).
void set_log_file(std::FILE* file);
// The guest CPU this host thread runs (for a crash's call stack).
void set_thread_cpu(Cpu* c);
Cpu* thread_cpu();
// The log file's path, named after a fatal error or crash.
void set_log_path(const char* path);
// The game and its version ("<the game> QilinRecomp <version>"), once at the start: kept with
// the platform after it ("<the game> QilinRecomp <version> (Linux x86-64)"), the log's first line,
// and named in a fatal error's and a crash's report: a report sent on its own says which build it
// came from.
void set_build(const char* text);
// That line (nullptr before set_build).
const char* build();
// What this runtime was compiled for: "<OS> <arch>" ("Windows x86-64", "macOS ARM64").
const char* platform();
// Report a crash: `what`, then this thread's guest registers and call stack.
void report_crash(const char* what);
// What this host thread is, for a crash or fatal error on it ("the GPU
// thread"): a string that lives as long as the program.
void set_thread_role(const char* role);
// Report crashes the program didn't catch, then end it (exit code 70, as
// fatal). Also an exception nothing caught (std::terminate).
void install_crash_handler();
// On POSIX, a stack of its own for the handler on this thread, so a stack
// overflow is reported too (the handler can't run on the stack that ran out).
// Each thread that may overflow calls it once; elsewhere it does nothing.
void prepare_crash_stack();

}  // namespace qilin::rt
