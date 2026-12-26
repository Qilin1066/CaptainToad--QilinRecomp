// iPadOS and iOS (ios.hpp): QILIN_IOS builds only. As Toy Commander's
// host/src/ios.cpp, with this game's names.
#include "qilin/host/ios.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <SDL3/SDL.h>
#include <TargetConditionals.h>
#include <execinfo.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <system_error>

#include "qilin/host/display.hpp"
#include "qilin/host/paths.hpp"
#include "qilin/host/vulkan.hpp"
#include "qilin/path.hpp"
#include "qilin/program_name.hpp"

// Calls fn(arg) with the stack pointer at `top` (rounded down to 16 bytes),
// and puts the caller's back after it. The frame pointer chain runs on into
// the caller's frame, so backtraces cross over. fn must not throw.
extern "C" int qilin_call_on_stack(void* arg, int (*fn)(void*), void* top);
#if defined(__aarch64__)
asm(R"(
	.text
	.globl _qilin_call_on_stack
	.p2align 2
_qilin_call_on_stack:
	stp x29, x30, [sp, #-16]!
	mov x29, sp
	and x2, x2, #0xfffffffffffffff0
	mov sp, x2
	blr x1
	mov sp, x29
	ldp x29, x30, [sp], #16
	ret
)");
#elif defined(__x86_64__)
asm(R"(
	.text
	.globl _qilin_call_on_stack
	.p2align 4
_qilin_call_on_stack:
	pushq %rbp
	movq %rsp, %rbp
	andq $-16, %rdx
	movq %rdx, %rsp
	callq *%rsi
	movq %rbp, %rsp
	popq %rbp
	retq
)");
#else
#error "no stack switch for this processor (host/src/ios.cpp)"
#endif

namespace qilin::host::ios {

namespace {
std::filesystem::path g_log_file;

// The game's menu, under which it stands still: menu.cpp knows the key (a menu already open stays). The system tells
// these on threads of its own.
void pause_game() {
    (void)SDL_RunOnMainThread(
        [](void*) {
            SDL_Window* const window = SDL_GetKeyboardFocus();
            if (!window) return;
            for (const bool down : {true, false}) {
                SDL_Event e{};
                e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
                e.key.windowID = SDL_GetWindowID(window);
                e.key.scancode = SDL_SCANCODE_MEDIA_PAUSE;
                e.key.key = SDLK_MEDIA_PAUSE;
                e.key.down = down;
                (void)SDL_PushEvent(&e);
            }
        },
        nullptr, false);
}

// `key`'s number in a notification's facts, or 0.
int number_in(CFDictionaryRef facts, CFStringRef key) {
    const void* const number = facts ? CFDictionaryGetValue(facts, key) : nullptr;
    int value = 0;
    if (!number || CFGetTypeID(number) != CFNumberGetTypeID() || !CFNumberGetValue(static_cast<CFNumberRef>(number), kCFNumberIntType, &value)) return 0;
    return value;
}

// AVAudioSession's word that the sound goes another way: the headphones unplugged or out of reach (its reason 2, the old
// device gone), after which the speaker plays on aloud.
void on_route_change(CFNotificationCenterRef, void*, CFNotificationName, const void*, CFDictionaryRef facts) {
    if (number_in(facts, CFSTR("AVAudioSessionRouteChangeReasonKey")) == 2) pause_game();
}

// ... and that something took it (type 1, begun): a call that rings in a banner over the game, which stays in front.
// (Reason 1 is the app's own time in the background, told on its return.)
void on_interruption(CFNotificationCenterRef, void*, CFNotificationName, const void*, CFDictionaryRef facts) {
    if (number_in(facts, CFSTR("AVAudioSessionInterruptionTypeKey")) == 1 && number_in(facts, CFSTR("AVAudioSessionInterruptionReasonKey")) != 1)
        pause_game();
}
}  // namespace

void leave_out_of_backup(const std::filesystem::path& folder) {
    const std::string path = folder.string();
    const CFURLRef url = CFURLCreateFromFileSystemRepresentation(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(path.data()),
                                                                 CFIndex(path.size()), true);
    if (!url) return;
    CFURLSetResourcePropertyForKey(url, kCFURLIsExcludedFromBackupKey, kCFBooleanTrue, nullptr);  // (refused: it stays in it)
    CFRelease(url);
}

bool self_test() {
    static const bool on = [] {
        const char* v = std::getenv("QILIN_IOS_SELFTEST");
        return v && *v && *v != '0';
    }();
    return on;
}

std::filesystem::path documents() {
    // An app's HOME is its own container; Documents is made with it.
    const char* home = std::getenv("HOME");
    if (!home || !*home) die("no HOME: can't find the app's Documents folder");
    return std::filesystem::path(home) / "Documents";
}

void start(const char* log_name, const char* old_log_name) {
    // The home indicator hidden, and a swipe from any edge kept for the game
    // first (a second swipe goes to the system): SDL's "2". Landscape only.
    SDL_SetHint(SDL_HINT_IOS_HIDE_HOME_INDICATOR, "2");
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
#if TARGET_OS_SIMULATOR
    // The Simulator's Metal (GPU family Apple 2, argument buffers tier 1)
    // aborts in MoltenVK's argument-buffer descriptors at the first
    // vkUpdateDescriptorSets (Toy Commander's finding): MoltenVK binds
    // resources directly there instead. A real iPad keeps MoltenVK's default.
    setenv("MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS", "0", 0);
#endif
    if (!SDL_Init(SDL_INIT_VIDEO)) die("SDL can't start: %s", SDL_GetError());
    const CFNotificationCenterRef center = CFNotificationCenterGetLocalCenter();  // (the names are their constants' own)
    CFNotificationCenterAddObserver(center, nullptr, on_route_change, CFSTR("AVAudioSessionRouteChangeNotification"), nullptr,
                                    CFNotificationSuspensionBehaviorDeliverImmediately);
    CFNotificationCenterAddObserver(center, nullptr, on_interruption, CFSTR("AVAudioSessionInterruptionNotification"), nullptr,
                                    CFNotificationSuspensionBehaviorDeliverImmediately);
    const std::filesystem::path data = user_folder();
    const char* log = std::getenv("QILIN_LOG");
    if (log && std::strcmp(log, "console") == 0) return;
    // Nobody sees an app's stderr: it goes to the data folder, which the
    // Files app shows, for a report (the self test's too: CI reads it from
    // the Simulator's app container). The last start's is kept beside it.
    std::error_code ec;
    const std::filesystem::path file = data / log_name;
    std::filesystem::rename(file, data / old_log_name, ec);
    // (Not freopen: failing, it would close stderr all the same, and every
    // later message would write to a closed stream. Opened first, then put
    // under stderr's descriptor, as Billy Hatcher's.)
    const int fd = open(file.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    std::fflush(stderr);
    const bool moved = dup2(fd, STDERR_FILENO) >= 0;
    close(fd);
    if (moved) g_log_file = file;  // (stderr is unbuffered already: the same stream, a new file under it)
}

const std::filesystem::path& log_file() { return g_log_file; }

void tell(const char* title, const char* text) {
    std::fprintf(stderr, "%s: %s: %s\n", g_program_name, title, text);
    if (self_test()) return;
    if (!SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, title, text, nullptr))
        std::fprintf(stderr, "%s: can't show the message: %s\n", g_program_name, SDL_GetError());
}

bool ask(const char* title, const char* text, const char* yes, const char* no) {
    std::fprintf(stderr, "%s: %s: %s\n", g_program_name, title, text);
    if (self_test()) return false;
    const SDL_MessageBoxButtonData buttons[] = {
        {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, yes},
        {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, no},
    };
    SDL_MessageBoxData box{};
    box.flags = SDL_MESSAGEBOX_INFORMATION;
    box.title = title;
    box.message = text;
    box.numbuttons = 2;
    box.buttons = buttons;
    int pressed = 0;
    if (!SDL_ShowMessageBox(&box, &pressed)) {
        std::fprintf(stderr, "%s: can't show the message: %s\n", g_program_name, SDL_GetError());
        return false;
    }
    return pressed == 1;
}

void show_fatal(const char* message) {
    if (self_test()) return;  // the log has it
    static bool showing = false;  // a stop while showing one: the first is enough
    if (showing) return;
    showing = true;
    std::string text = message;
    if (!g_log_file.empty())
        text += "\n\nThe log is in the Files app: On My iPad, " + std::string(app_title()) + ", qilin, " + std::string(g_program_name) + ", " + utf8_path(g_log_file.filename()) + ".";
    if (!SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, (std::string(app_title()) + " stopped").c_str(), text.c_str(), nullptr))
        std::fprintf(stderr, "%s: can't show the message: %s\n", g_program_name, SDL_GetError());
}

int run_on_big_stack(int (*body)(void*), void* arg, size_t bytes) {
    // A guard region below it: running off the end faults at once.
    constexpr size_t kGuard = 64 * 1024;
    bytes = (bytes + kGuard - 1) & ~(kGuard - 1);
    void* p = mmap(nullptr, bytes + kGuard, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) die("can't make the game's stack (%zu MB)", bytes >> 20);
    if (mprotect(p, kGuard, PROT_NONE) != 0) die("can't guard the game's stack");
    return qilin_call_on_stack(arg, body, static_cast<char*>(p) + kGuard + bytes);
}

namespace {
// The self test's diagnosis (CI's Simulator keeps no crash report): what
// ended the program, with a backtrace.
void say_where(const char* what) {
    std::fprintf(stderr, "QILIN_IOS_SELFTEST: ended by %s\n", what);
    void* frames[64];
    const int n = backtrace(frames, 64);
    backtrace_symbols_fd(frames, n, 2);
}
void on_signal(int sig) {
    say_where(sig == SIGSEGV ? "SIGSEGV" : sig == SIGBUS ? "SIGBUS" : sig == SIGABRT ? "SIGABRT" : sig == SIGILL ? "SIGILL" : sig == SIGTRAP ? "SIGTRAP" : "a signal");
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}
}  // namespace

void self_test_display() {
    for (int sig : {SIGSEGV, SIGBUS, SIGABRT, SIGILL, SIGTRAP, SIGPIPE}) std::signal(sig, on_signal);
    std::atexit([] { say_where("exit()"); });
    Display::Options o;
    o.fullscreen = true;
    Display display(o);
    std::fprintf(stderr, "QILIN_IOS_SELFTEST: drawing with %s\n", display.device_name().c_str());
    static const uint8_t grey[4] = {48, 48, 48, 255};
    for (int frame = 0; frame < 60; ++frame) {
        if (!display.poll()) {
            std::fprintf(stderr, "QILIN_IOS_SELFTEST: the window was closed at frame %d\n", frame);
            break;
        }
        if (frame < 3 || frame % 20 == 0) std::fprintf(stderr, "QILIN_IOS_SELFTEST: frame %d\n", frame);
        display.present(1, 1, grey, 4.0f / 3.0f, 480);
    }
    std::fprintf(stderr, "QILIN_IOS_SELFTEST: passed\n");
    std::fflush(nullptr);
    std::_Exit(0);  // what a quit does: no teardown
}

}  // namespace qilin::host::ios
