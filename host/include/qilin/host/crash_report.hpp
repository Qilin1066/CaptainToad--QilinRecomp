// What a crash says, for the program's own crash handler: which fault, where in which module, one
// report at a time, and on Windows a box with the reason where no one sees the program's messages.
// The program keeps its handlers and its log (runtime/src/main.cpp here); this is the part that is the same for all.
//
// Nothing here allocates. The POSIX side calls only what a signal handler may.
//
// Runtime code: no std::format (macOS 10.15).
#pragma once

#include <cstddef>

#if !defined(_WIN32)
#include <signal.h>
#endif

namespace qilin::host {

// One report at a time: the first thread to crash returns from this and reports; another waits for
// it to end the program (its lines came in the middle of the first's, or ended the program halfway
// through it), and ends the program itself after ten seconds without a box on the screen. A crash
// inside the report, on its own thread, ends the program at once with the exit code 70.
void begin_crash_report();

#if defined(_WIN32)
// "toy.exe+0x1A2B3C (00007FF6...)": modules load at a different place each run, so the bare address
// says nothing that a debugger or a map file could look up.
void describe_code_address(const void* address, char* out, std::size_t size);
// An unhandled exception (an EXCEPTION_POINTERS*): its kind, the address it read or wrote, where.
// Of a C++ exception nobody caught (Microsoft's), its type and message.
void describe_exception(const void* exception_pointers, char* out, std::size_t size);
// What called the place describe_exception was last told of, "module+0x1234 < module+0x5678 < ...", the nearest first,
// up to twenty; empty where it can't be told. Without it a fault in a graphics driver or the C library says nothing of
// what the program was doing. On the thread that crashed, and once the fault's own line is written: a damaged stack may
// end the report here.
const char* crash_callers();
// A minidump of the program as describe_exception found it: every thread's stack and registers, which a debugger opens.
// Some hundred KB, with whatever the stacks hold (names of folders, the player's too): only where it was asked for.
bool write_crash_dump(const char* utf8_path);
// Whether it is a C++ exception nobody caught (which the C library's own filter turns into
// std::terminate).
bool is_cxx_exception(const void* exception_pointers);
// What ends a program on Windows past any exception filter, silently or with a box of the system's:
// std::abort, an invalid argument to the C library, a pure virtual call. `report` gets what it was,
// on the thread it was on (after begin_crash_report), and ends the program; returning ends it with 70.
void report_c_library_stops(void (*report)(const char* what));
#else
// A signal: its kind, what its code adds (nothing mapped there, a misaligned address...), the
// address, and the instruction that faulted with the program's own place in memory, where this
// platform says. The same, but for the first, only for a real fault (`info`).
void describe_signal(int signal_number, const siginfo_t* info, const void* context, char* out, std::size_t size);
// The signals a crash comes as. SIGTRAP among them: a check the compiler puts in is one on ARM64.
inline constexpr int kCrashSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP};
// Remembers where the program was loaded, for describe_signal: once, before the handlers are set.
void prepare_signal_reports();
// What called the place describe_signal was last told of, as on Windows (above); empty for an abort. In the handler,
// once the fault itself is written: it isn't safe there by the letter, and ends the program where it hangs.
const char* crash_callers();
// The end of a handler that lets the system end the program as it would have (with its core dump
// or crash report): the default taken back, and the signal raised again when the handler returns.
void end_with_signal(int signal_number);
#endif

// The reason the program is about to stop, in a box, where the program has no console a player
// would see and nothing collects its messages (started by a double click: the window simply
// vanished). Nothing where the messages go to a file or a pipe (a launcher shows them itself), in a
// shared console, with QILIN_NO_STOP_BOX set, or on phones. `text` is UTF-8. Windows' box is waited for; macOS' and
// Linux's (zenity, kdialog or xmessage, whichever there is) stays when the program ends. Not in a signal handler.
void show_stop_reason(const char* title, const char* text);
// Whether the program's messages are seen without that box.
bool messages_are_seen();

}  // namespace qilin::host
