// The system around the game, answered on the host: one user account, the application's own environment
// (nn::oe), the clock (nn::time), add-on content (nn::aoc), error and shop applets, parental controls, and the
// SDK's diagnostics (nn::diag).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include <nx/runtime.h>
#include <qilin/rt/options.hpp>

#if TOAD_REPLAY
#include <nx/replay/replay.hpp>
#endif

#include "kernel.h"
#include "process.hpp"

namespace nx {

std::vector<int32_t> installed_aoc();  // hle_fs.cpp

namespace {

// ---- nn::account: one user, always the one picked --------------------------------------------------------------

constexpr uint64_t kUid[2] = {0x0000000000000001ull, 0x544f4144'51494c4eull};

void account_initialize(CPU&) {}
NX_HLE("_ZN2nn7account10InitializeEv", account_initialize);

// ListAllUsers(int* count, Uid* out, int max)
void list_all_users(CPU& c) {
    const int max = int32_t(c.x[2]);
    if (max > 0 && c.x[1]) {
        st<uint64_t>(c.x[1], kUid[0]);
        st<uint64_t>(c.x[1] + 8, kUid[1]);
    }
    st<int32_t>(c.x[0], max > 0 ? 1 : 0);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn7account12ListAllUsersEPiPNS0_3UidEi", list_all_users);

// A UserHandle is three words; the uid and a "valid" mark.
void write_handle(uint64_t h) {
    st<uint64_t>(h, kUid[0]);
    st<uint64_t>(h + 8, kUid[1]);
    st<uint64_t>(h + 16, 1);
}

void open_user(CPU& c) {
    write_handle(c.x[0]);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn7account8OpenUserEPNS0_10UserHandleERKNS0_3UidE", open_user);
NX_HLE("_ZN2nn7account19OpenPreselectedUserEPNS0_10UserHandleE", open_user);

void try_open_preselected_user(CPU& c) {
    write_handle(c.x[0]);
    c.x[0] = 1;
}
NX_HLE("_ZN2nn7account22TryOpenPreselectedUserEPNS0_10UserHandleE", try_open_preselected_user);

void close_user(CPU&) {}
NX_HLE("_ZN2nn7account9CloseUserERKNS0_10UserHandleE", close_user);

void get_user_id(CPU& c) {
    st<uint64_t>(c.x[0], ld<uint64_t>(c.x[1]));
    st<uint64_t>(c.x[0] + 8, ld<uint64_t>(c.x[1] + 8));
    c.x[0] = 0;
}
NX_HLE("_ZN2nn7account9GetUserIdEPNS0_3UidERKNS0_10UserHandleE", get_user_id);

// ---- nn::oe ---------------------------------------------------------------------------------------------------

std::atomic<int> g_handheld{-1};  // -1: not set (TOAD_HANDHELD decides)

// The application's notification messages (nn::oe::TryPopNotificationMessage; the game polls it each frame in
// al::ApplicationMessageReceiver::update): what Horizon's applet manager sends the game.
constexpr uint32_t kMessagePerformanceModeChanged = 0x1E, kMessageOperationModeChanged = 0x1F;
std::mutex g_messages_lock;
std::deque<uint32_t> g_messages;

void post_message(uint32_t m) {
    std::lock_guard lk(g_messages_lock);
    if (g_messages.size() < 64) g_messages.push_back(m);
}
}  // namespace

// The first call (before the game boots) sets the mode the game starts in. A later change is a docking or an
// undocking as Horizon makes it: the operation and performance modes change, then the game is told with
// OperationModeChanged and PerformanceModeChanged, and asks for the new modes itself.
void set_handheld(bool handheld) {
    const int now = handheld ? 1 : 0;
    const int was = g_handheld.exchange(now);
    if (was < 0 || was == now) return;
    post_message(kMessageOperationModeChanged);
    post_message(kMessagePerformanceModeChanged);
    log("nn::oe: the console %s (operation and performance mode changed: messages %#x and %#x posted)",
        handheld ? "taken out of its dock: handheld" : "put in its dock: docked", kMessageOperationModeChanged,
        kMessagePerformanceModeChanged);
}

bool handheld() {
    if (const int h = g_handheld.load(); h >= 0) return h == 1;
    // (1/0, on/off, true/false, yes/no, or handheld/docked as the settings take it)
    const char* e = std::getenv("TOAD_HANDHELD");
    if (e && std::string_view(e) == "handheld") return true;
    if (e && std::string_view(e) == "docked") return false;
    return qilin::rt::env_switch("TOAD_HANDHELD");
}

namespace {

void oe_nothing(CPU&) {}
NX_HLE("_ZN2nn2oe10InitializeEv", oe_nothing);
NX_HLE("_ZN2nn2oe17FinishStartupLogoEv", oe_nothing);
NX_HLE("_ZN2nn2oe20SetFocusHandlingModeENS0_17FocusHandlingModeE", oe_nothing);
NX_HLE("_ZN2nn2oe28SetResumeNotificationEnabledEb", oe_nothing);
NX_HLE("_ZN2nn2oe42SetOperationModeChangedNotificationEnabledEb", oe_nothing);
NX_HLE("_ZN2nn2oe44SetPerformanceModeChangedNotificationEnabledEb", oe_nothing);

void get_operation_mode(CPU& c) { c.x[0] = handheld() ? 0 : 1; }  // 0 handheld, 1 console (docked)
NX_HLE("_ZN2nn2oe16GetOperationModeEv", get_operation_mode);

void get_performance_mode(CPU& c) { c.x[0] = handheld() ? 0 : 1; }  // 0 normal, 1 boost
NX_HLE("_ZN2nn2oe18GetPerformanceModeEv", get_performance_mode);

void get_focus_state(CPU& c) { c.x[0] = 1; }  // in focus
NX_HLE("_ZN2nn2oe20GetCurrentFocusStateEv", get_focus_state);

// GetDesiredLanguage() -> LanguageCode (8 characters, in x0): the console's language (svc_settings.cpp).
void get_desired_language(CPU& c) {
    const std::string lang = language();
    uint64_t code = 0;
    std::memcpy(&code, lang.data(), std::min<size_t>(lang.size(), 8));
    c.x[0] = code;
}
NX_HLE("_ZN2nn2oe18GetDesiredLanguageEv", get_desired_language);

void get_display_version(CPU& c) {
    char v[16] = "1.3.0";
    std::memcpy(reinterpret_cast<void*>(c.x[0]), v, sizeof v);
}
NX_HLE("_ZN2nn2oe17GetDisplayVersionEPNS0_14DisplayVersionE", get_display_version);

void try_pop_false(CPU& c) { c.x[0] = 0; }
NX_HLE("_ZN2nn2oe21TryPopLaunchParameterEPmPvm", try_pop_false);

// TryPopNotificationMessage(Message* out) -> bool
void try_pop_notification_message(CPU& c) {
    uint32_t m = 0;
    {
        std::lock_guard lk(g_messages_lock);
        if (g_messages.empty()) {
            c.x[0] = 0;
            return;
        }
        m = g_messages.front();
        g_messages.pop_front();
    }
    if (c.x[0]) st<uint32_t>(c.x[0], m);
    log("nn::oe: the game took message %#x (now %s)", m, handheld() ? "handheld" : "docked");
    c.x[0] = 1;
}
NX_HLE("_ZN2nn2oe25TryPopNotificationMessageEPj", try_pop_notification_message);

std::atomic<uint32_t> g_perf_config[2] = {0x00010000, 0x00020000};

void set_performance_configuration(CPU& c) { g_perf_config[c.x[0] & 1] = uint32_t(c.x[1]); }
NX_HLE("_ZN2nn2oe27SetPerformanceConfigurationENS0_15PerformanceModeEi", set_performance_configuration);

void get_performance_configuration(CPU& c) { c.x[0] = g_perf_config[c.x[0] & 1]; }
NX_HLE("_ZN2nn2oe27GetPerformanceConfigurationENS0_15PerformanceModeE", get_performance_configuration);

// ---- nn::time -------------------------------------------------------------------------------------------------
// CalendarTime: int16 year, int8 month, day, hour, minute, second (8 bytes). CalendarAdditionalInfo: int32 day of
// week, int32 day of year, char time zone[8], int32 daylight saving, int32 offset from UTC in seconds.

struct Calendar {
    int16_t year;
    int8_t month, day, hour, minute, second, pad;
};
static_assert(sizeof(Calendar) == 8);

std::tm broken_down(int64_t t, bool local) {
    const std::time_t tt = std::time_t(t);
    std::tm tm{};
#if defined(_WIN32)
    local ? localtime_s(&tm, &tt) : gmtime_s(&tm, &tt);
#else
    local ? localtime_r(&tt, &tm) : gmtime_r(&tt, &tm);
#endif
    return tm;
}

Calendar calendar(const std::tm& tm) {
    return {int16_t(tm.tm_year + 1900), int8_t(tm.tm_mon + 1), int8_t(tm.tm_mday), int8_t(tm.tm_hour),
            int8_t(tm.tm_min),          int8_t(tm.tm_sec),     0};
}

int64_t from_utc(const Calendar& cal) {
    using namespace std::chrono;
    const sys_days d = year{cal.year} / month{unsigned(cal.month)} / day{unsigned(cal.day)};
    return d.time_since_epoch().count() * 86400 + cal.hour * 3600 + cal.minute * 60 + cal.second;
}

int64_t now_seconds() {
#if TOAD_REPLAY
    if (replay::active()) return replay::posix_seconds();
#endif
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

void time_initialize(CPU& c) { c.x[0] = 0; }
NX_HLE("_ZN2nn4time10InitializeEv", time_initialize);

void time_is_initialized(CPU& c) { c.x[0] = 1; }
NX_HLE("_ZN2nn4time13IsInitializedEv", time_is_initialized);

void get_current_time(CPU& c) {
    st<int64_t>(c.x[0], now_seconds());
    c.x[0] = 0;
}
NX_HLE("_ZN2nn4time23StandardUserSystemClock14GetCurrentTimeEPNS0_9PosixTimeE", get_current_time);

// ToCalendarTime(CalendarTime*, CalendarAdditionalInfo*, const PosixTime&): in the player's time zone.
void to_calendar_time(CPU& c) {
    const int64_t t = ld<int64_t>(c.x[2]);
#if TOAD_REPLAY
    const bool local = !replay::active();  // a replay's calendar is the same everywhere: UTC
#else
    const bool local = true;
#endif
    const std::tm tm = broken_down(t, local);
    st<Calendar>(c.x[0], calendar(tm));
    if (c.x[1]) {
        const uint64_t info = c.x[1];
        std::memset(reinterpret_cast<void*>(info), 0, 0x18);
        st<int32_t>(info, tm.tm_wday);
        st<int32_t>(info + 4, tm.tm_yday);
        std::memcpy(reinterpret_cast<void*>(info + 8), "Local", 5);
        st<int32_t>(info + 16, tm.tm_isdst > 0 ? 1 : 0);
        st<int32_t>(info + 20, int32_t(from_utc(calendar(tm)) - t));
    }
    c.x[0] = 0;
}
NX_HLE("_ZN2nn4time14ToCalendarTimeEPNS0_12CalendarTimeEPNS0_22CalendarAdditionalInfoERKNS0_9PosixTimeE",
       to_calendar_time);

void to_calendar_time_utc(CPU& c) {
    const Calendar cal = calendar(broken_down(ld<int64_t>(c.x[0]), false));
    uint64_t v = 0;
    std::memcpy(&v, &cal, 8);
    c.x[0] = v;
}
NX_HLE("_ZN2nn4time19ToCalendarTimeInUtcERKNS0_9PosixTimeE", to_calendar_time_utc);

void to_posix_time_utc(CPU& c) { c.x[0] = uint64_t(from_utc(ld<Calendar>(c.x[0]))); }
NX_HLE("_ZN2nn4time18ToPosixTimeFromUtcERKNS0_12CalendarTimeE", to_posix_time_utc);

// ToPosixTime(int* count, PosixTime* out, int max, const CalendarTime& local): in the time zone ToCalendarTime uses,
// so the two undo each other (a replay's: UTC, whatever the machine's own zone).
void to_posix_time(CPU& c) {
    const Calendar cal = ld<Calendar>(c.x[3]);
#if TOAD_REPLAY
    const bool local = !replay::active();
#else
    const bool local = true;
#endif
    bool known = true;
    int64_t t = 0;
    if (local) {
        std::tm tm{};
        tm.tm_year = cal.year - 1900, tm.tm_mon = cal.month - 1, tm.tm_mday = cal.day;
        tm.tm_hour = cal.hour, tm.tm_min = cal.minute, tm.tm_sec = cal.second, tm.tm_isdst = -1;
        const std::time_t made = std::mktime(&tm);
        known = made != std::time_t(-1);  // (a time the C library can't place: no result, not 1969-12-31 23:59:59)
        t = int64_t(made);
    } else {
        t = from_utc(cal);
    }
    const bool one = known && int32_t(c.x[2]) > 0;
    if (one) st<int64_t>(c.x[1], t);
    st<int32_t>(c.x[0], one ? 1 : 0);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn4time11ToPosixTimeEPiPNS0_9PosixTimeEiRKNS0_12CalendarTimeE", to_posix_time);

// ---- nn::aoc --------------------------------------------------------------------------------------------------

void count_aoc(CPU& c) { c.x[0] = uint32_t(installed_aoc().size()); }
NX_HLE("_ZN2nn3aoc17CountAddOnContentEv", count_aoc);

// ListAddOnContent(int* out, int offset, int count) -> how many written
void list_aoc(CPU& c) {
    const std::vector<int32_t> all = installed_aoc();
    const size_t offset = size_t(std::max<int32_t>(int32_t(c.x[1]), 0));
    int32_t n = 0;
    for (size_t k = offset; k < all.size() && n < int32_t(c.x[2]); k++, n++) st<int32_t>(c.x[0] + 4 * uint64_t(n), all[k]);
    c.x[0] = uint32_t(n);
}
NX_HLE("_ZN2nn3aoc16ListAddOnContentEPiii", list_aoc);

// ---- applets the PC has no counterpart for -----------------------------------------------------------------------

void show_error(CPU& c) {
    log("nn::err::ShowError(%#x)", uint32_t(c.x[0]));
    stub_hit("applet", hle_current_name());
}
NX_HLE("_ZN2nn3err9ShowErrorENS_6ResultE", show_error);

void show_aoc_version_error(CPU&) {
    log("nn::err::ShowUnacceptableAddOnContentVersionError");
    stub_hit("applet", hle_current_name());
}
NX_HLE("_ZN2nn3err40ShowUnacceptableAddOnContentVersionErrorEv", show_aoc_version_error);

void show_shop(CPU&) {
    log("nn::ec::ShowShopAddOnContentList: no shop on the PC");
    stub_hit("applet", hle_current_name());
}
NX_HLE("_ZN2nn2ec24ShowShopAddOnContentListENS_13ApplicationIdE", show_shop);
NX_HLE("_ZN2nn2ec24ShowShopAddOnContentListENS_13ApplicationIdERKNS_7account10UserHandleE", show_shop);

void stereo_vision_permission(CPU& c) { c.x[0] = 0; }
NX_HLE("_ZN2nn4pctl27CheckStereoVisionPermissionEb", stereo_vision_permission);

// ---- nn::diag -------------------------------------------------------------------------------------------------

const char* text(uint64_t p) { return p ? reinterpret_cast<const char*>(p) : "(null)"; }

void is_debugger_attached(CPU& c) { c.x[0] = 0; }
NX_HLE("_ZN2nn4diag18IsDebuggerAttachedEv", is_debugger_attached);

// AbortImpl(condition, function, file, line[, const Result*, format, ...])
[[noreturn]] void abort_impl(CPU& c) {
    log("abort: %s in %s (%s:%d)", text(c.x[0]), text(c.x[1]), text(c.x[2]), int32_t(c.x[3]));
    if (std::strcmp(hle_current_name(), "_ZN2nn4diag6detail9AbortImplEPKcS3_S3_i") != 0) {
        if (c.x[4]) log("  result %#x", ld<uint32_t>(c.x[4]));
        log("  %s", text(c.x[5]));
    }
    backtrace(c);
    fatal("the game aborted");
}
NX_HLE("_ZN2nn4diag6detail9AbortImplEPKcS3_S3_i", abort_impl);
NX_HLE("_ZN2nn4diag6detail9AbortImplEPKcS3_S3_iPKNS_6ResultES3_z", abort_impl);

[[noreturn]] void unexpected_default(CPU& c) {
    log("unexpected default: %s (%s:%d)", text(c.x[0]), text(c.x[1]), int32_t(c.x[2]));
    backtrace(c);
    fatal("the game reached an unexpected default");
}
NX_HLE("_ZN2nn6detail21UnexpectedDefaultImplEPKcS2_i", unexpected_default);

// PutImpl(const LogMetaData&, const char* text, size_t length)
void put_impl(CPU& c) {
    std::string s(text(c.x[1]), c.x[1] ? c.x[2] : 0);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    if (!s.empty()) log("[game] %s", s.c_str());
}
NX_HLE("_ZN2nn4diag6detail7PutImplERKNS0_11LogMetaDataEPKcm", put_impl);

void diag_zero(CPU& c) { c.x[0] = 0; }
NX_HLE("_ZN2nn4diag12GetBacktraceEPmi", diag_zero);
NX_HLE("_ZN2nn4diag13GetSymbolSizeEm", diag_zero);
NX_HLE("_ZN2nn4diag40GetRequiredBufferSizeForGetAllModuleInfoEv", diag_zero);
NX_HLE("_ZN2nn4diag16GetAllModuleInfoEPPNS0_10ModuleInfoEPvm", diag_zero);
NX_HLE("_ZN2nn4diag21RegisterAbortObserverEPNS0_19AbortObserverHolderE", diag_zero);
NX_HLE("_ZN2nn4diag29InitializeAbortObserverHolderEPNS0_19AbortObserverHolderEPFvRKNS0_9AbortInfoEE", diag_zero);

// GetSymbolName(char* out, size_t size, uintptr_t address) -> the symbol's start (0: none)
void get_symbol_name(CPU& c) {
    if (c.x[0] && c.x[1]) st<char>(c.x[0], 0);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn4diag13GetSymbolNameEPcmm", get_symbol_name);

}  // namespace

}  // namespace nx
