// The system around the game, answered on the host: one user account, the application's own environment
// (nn::oe), the clock (nn::time), add-on content (nn::aoc), error and shop applets, parental controls, and the
// SDK's diagnostics (nn::diag).
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nx/runtime.h>
#include <qilin/rt/options.hpp>

#if TOAD_REPLAY
#include <nx/replay/replay.hpp>
#endif

#include "kernel.h"
#include "language.hpp"
#include <nx/guest_buffer.hpp>
#include "player_notices.hpp"
#include "process.hpp"

namespace nx {

std::vector<int32_t> installed_aoc();  // hle_fs.cpp

namespace {

constexpr uint32_t kInvalidUserBuffer = 1 | (115 << 9);
// nn::time (module 116): InvalidPointer 2116-0901, OutOfRange 2116-0902.
constexpr uint32_t kTimeInvalidPointer = 116 | (901 << 9), kTimeOutOfRange = 116 | (902 << 9);

// ---- nn::account: one user, always the one picked --------------------------------------------------------------

constexpr uint64_t kUid[2] = {0x0000000000000001ull, 0x544f4144'51494c4eull};

void account_initialize(CPU&) {}
NX_HLE("_ZN2nn7account10InitializeEv", account_initialize);

// ListAllUsers(int* count, Uid* out, int max)
void list_all_users(CPU& c) {
    const int max = int32_t(c.x[2]);
    if (!guest_buffer_fits(c.x[0], sizeof(int32_t)) ||
        (max > 0 && c.x[1] && !guest_buffer_fits(c.x[1], sizeof(kUid)))) {
        c.x[0] = kInvalidUserBuffer;
        return;
    }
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
    if (!guest_buffer_fits(c.x[0], 3 * sizeof(uint64_t))) {
        c.x[0] = kInvalidUserBuffer;
        return;
    }
    write_handle(c.x[0]);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn7account8OpenUserEPNS0_10UserHandleERKNS0_3UidE", open_user);
NX_HLE("_ZN2nn7account19OpenPreselectedUserEPNS0_10UserHandleE", open_user);

void try_open_preselected_user(CPU& c) {
    if (!guest_buffer_fits(c.x[0], 3 * sizeof(uint64_t))) {
        c.x[0] = 0;
        return;
    }
    write_handle(c.x[0]);
    c.x[0] = 1;
}
NX_HLE("_ZN2nn7account22TryOpenPreselectedUserEPNS0_10UserHandleE", try_open_preselected_user);

void close_user(CPU&) {}
NX_HLE("_ZN2nn7account9CloseUserERKNS0_10UserHandleE", close_user);

void get_user_id(CPU& c) {
    if (!guest_buffer_fits(c.x[0], sizeof(kUid)) || !guest_buffer_fits(c.x[1], sizeof(kUid))) {
        c.x[0] = kInvalidUserBuffer;
        return;
    }
    const auto first = ld<uint64_t>(c.x[1]);
    const auto second = ld<uint64_t>(c.x[1] + 8);
    st<uint64_t>(c.x[0], first);
    st<uint64_t>(c.x[0] + 8, second);
    c.x[0] = 0;
}
NX_HLE("_ZN2nn7account9GetUserIdEPNS0_3UidERKNS0_10UserHandleE", get_user_id);

// ---- nn::oe ---------------------------------------------------------------------------------------------------

std::atomic<int> g_handheld{-1};  // -1: not set (TOAD_HANDHELD decides)

// The application's notification messages (nn::oe::TryPopNotificationMessage; the game polls it each frame in
// al::ApplicationMessageReceiver::update): what Horizon's applet manager sends the game.
// (AppletMessage: OperationModeChanged 30, PerformanceModeChanged 31.)
constexpr uint32_t kMessageOperationModeChanged = 0x1E, kMessagePerformanceModeChanged = 0x1F;
std::mutex g_messages_lock;
std::deque<uint32_t> g_messages;
bool g_notify_operation_mode = true, g_notify_performance_mode = true;

}  // namespace

// The first call (before the game boots) sets the mode the game starts in. A later change is a docking or an
// undocking as Horizon makes it: the operation and performance modes change, then the game is told with
// OperationModeChanged and PerformanceModeChanged, and asks for the new modes itself.
void set_handheld(bool handheld) {
    const int now = handheld ? 1 : 0;
    {
        std::lock_guard lk(g_messages_lock);
        const int was = g_handheld.exchange(now);
        if (was < 0 || was == now) return;
        const size_t notifications = unsigned(g_notify_operation_mode) + unsigned(g_notify_performance_mode);
        // The guest queries the current mode when it reads a notification. Keep the latest transition
        // if rapid changes fill the queue while the guest is busy or paused.
        if (notifications && g_messages.size() + notifications > 64) g_messages.clear();
        if (g_notify_operation_mode) g_messages.push_back(kMessageOperationModeChanged);
        if (g_notify_performance_mode) g_messages.push_back(kMessagePerformanceModeChanged);
    }
    log("nn::oe: the console %s", handheld ? "was taken out of its dock (handheld)" : "was put in its dock (docked)");
}

bool handheld() {
    if (const int h = g_handheld.load(); h >= 0) return h == 1;
    // (1/0, on/off, true/false, yes/no, or handheld/docked as the settings take it.) Read once: the game asks for
    // the mode every frame, and a value not understood was warned about on every call.
    static const bool from_env = [] {
        const char* e = std::getenv("TOAD_HANDHELD");
        if (e && std::string_view(e) == "handheld") return true;
        if (e && std::string_view(e) == "docked") return false;
        return qilin::rt::env_switch("TOAD_HANDHELD");
    }();
    return from_env;
}

namespace {

void oe_nothing(CPU&) {}
NX_HLE("_ZN2nn2oe10InitializeEv", oe_nothing);
NX_HLE("_ZN2nn2oe17FinishStartupLogoEv", oe_nothing);
NX_HLE("_ZN2nn2oe20SetFocusHandlingModeENS0_17FocusHandlingModeE", oe_nothing);
NX_HLE("_ZN2nn2oe28SetResumeNotificationEnabledEb", oe_nothing);

void set_operation_mode_notifications(CPU& c) {
    const std::lock_guard lk(g_messages_lock);
    g_notify_operation_mode = uint8_t(c.x[0]) != 0;
}
NX_HLE("_ZN2nn2oe42SetOperationModeChangedNotificationEnabledEb", set_operation_mode_notifications);

void set_performance_mode_notifications(CPU& c) {
    const std::lock_guard lk(g_messages_lock);
    g_notify_performance_mode = uint8_t(c.x[0]) != 0;
}
NX_HLE("_ZN2nn2oe44SetPerformanceModeChangedNotificationEnabledEb", set_performance_mode_notifications);

void get_operation_mode(CPU& c) { c.x[0] = handheld() ? 0 : 1; }  // 0 handheld, 1 console (docked)
NX_HLE("_ZN2nn2oe16GetOperationModeEv", get_operation_mode);

void get_performance_mode(CPU& c) { c.x[0] = handheld() ? 0 : 1; }  // 0 normal, 1 boost
NX_HLE("_ZN2nn2oe18GetPerformanceModeEv", get_performance_mode);

void get_focus_state(CPU& c) { c.x[0] = 1; }  // in focus
NX_HLE("_ZN2nn2oe20GetCurrentFocusStateEv", get_focus_state);

// GetDesiredLanguage() -> LanguageCode (8 characters, in x0): the console's language (svc_settings.cpp) if the game
// has text for it, else the nearest it has (lang::desired_language), as Horizon chooses from the game's own list.
void get_desired_language(CPU& c) {
    const std::string lang = lang::desired_language(language());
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
    if (!c.x[0]) return;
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
    st<uint32_t>(c.x[0], m);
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
    bool operator==(const Calendar&) const = default;
};
static_assert(sizeof(Calendar) == 8);

std::optional<std::tm> local_calendar(int64_t t) {
    if (!std::in_range<std::time_t>(t)) return std::nullopt;
    const std::time_t tt = std::time_t(t);
    std::tm tm{};
#if defined(_WIN32)
    if (localtime_s(&tm, &tt) != 0) return std::nullopt;
#else
    if (!localtime_r(&tt, &tm)) return std::nullopt;
#endif
    const int64_t year = int64_t(tm.tm_year) + 1900;
    if (year < int(std::chrono::year::min()) || year > int(std::chrono::year::max())) return std::nullopt;
    return tm;
}

Calendar calendar(const std::tm& tm) {
    return {int16_t(tm.tm_year + 1900), int8_t(tm.tm_mon + 1), int8_t(tm.tm_mday), int8_t(tm.tm_hour),
            int8_t(tm.tm_min),          int8_t(tm.tm_sec),     0};
}

std::optional<int64_t> from_utc(const Calendar& cal) {
    using namespace std::chrono;
    const year_month_day date = year{cal.year} / month{unsigned(cal.month)} / day{unsigned(cal.day)};
    if (!date.ok() || cal.hour < 0 || cal.hour > 23 || cal.minute < 0 || cal.minute > 59 ||
        cal.second < 0 || cal.second > 59)
        return std::nullopt;
    return sys_days(date).time_since_epoch().count() * 86400 + cal.hour * 3600 + cal.minute * 60 + cal.second;
}

std::optional<Calendar> utc_calendar(int64_t t) {
    using namespace std::chrono;
    const sys_seconds moment{seconds{t}};
    const sys_days day_floor = floor<days>(moment);
    if (day_floor < sys_days{year::min() / January / 1} || day_floor > sys_days{year::max() / December / 31})
        return std::nullopt;
    const year_month_day date{day_floor};
    const hh_mm_ss time{moment - day_floor};
    return Calendar{int16_t(int(date.year())), int8_t(unsigned(date.month())), int8_t(unsigned(date.day())),
                    int8_t(time.hours().count()), int8_t(time.minutes().count()), int8_t(time.seconds().count()), 0};
}

bool local_time_mode() {
#if TOAD_REPLAY
    return !replay::active();
#else
    return true;
#endif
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
    if (!guest_buffer_fits(c.x[0], sizeof(int64_t))) {
        c.x[0] = kInvalidUserBuffer;
        return;
    }
    st<int64_t>(c.x[0], now_seconds());
    c.x[0] = 0;
}
NX_HLE("_ZN2nn4time23StandardUserSystemClock14GetCurrentTimeEPNS0_9PosixTimeE", get_current_time);

// ToCalendarTime(CalendarTime*, CalendarAdditionalInfo*, const PosixTime&): in the player's time zone. As the time
// service does: no calendar or time to convert is InvalidPointer, and an instant the zone can't express (out of the
// calendar's years) is OutOfRange with the outputs left as they were, not success with a zeroed date.
void to_calendar_time(CPU& c) {
    if (!c.x[0] || !c.x[2]) {
        c.x[0] = kTimeInvalidPointer;
        return;
    }
    if (!guest_buffer_fits(c.x[0], sizeof(Calendar)) || (c.x[1] && !guest_buffer_fits(c.x[1], 0x18)) ||
        !guest_buffer_fits(c.x[2], sizeof(int64_t))) {
        c.x[0] = kInvalidUserBuffer;
        return;
    }
    const int64_t t = ld<int64_t>(c.x[2]);
    const bool local = local_time_mode();
    const auto tm = local ? local_calendar(t) : std::nullopt;
    std::optional<Calendar> date;
    if (tm) date = calendar(*tm);
    else if (!local) date = utc_calendar(t);
    if (!date) {
        c.x[0] = kTimeOutOfRange;
        return;
    }
    st<Calendar>(c.x[0], *date);
    if (c.x[1]) {
        const uint64_t info = c.x[1];
        std::memset(reinterpret_cast<void*>(info), 0, 0x18);
        if (tm) {
            st<int32_t>(info, tm->tm_wday);
            st<int32_t>(info + 4, tm->tm_yday);
            std::memcpy(reinterpret_cast<void*>(info + 8), "Local", 5);
            st<int32_t>(info + 16, tm->tm_isdst > 0 ? 1 : 0);
            st<int32_t>(info + 20, int32_t(from_utc(*date).value_or(t) - t));
        } else {
            using namespace std::chrono;
            const sys_days day_floor = floor<days>(sys_seconds{seconds{t}});
            st<int32_t>(info, weekday{day_floor}.c_encoding());
            st<int32_t>(info + 4, int32_t((day_floor - sys_days{year{date->year} / January / 1}).count()));
            std::memcpy(reinterpret_cast<void*>(info + 8), "UTC", 3);
        }
    }
    c.x[0] = 0;
}
NX_HLE("_ZN2nn4time14ToCalendarTimeEPNS0_12CalendarTimeEPNS0_22CalendarAdditionalInfoERKNS0_9PosixTimeE",
       to_calendar_time);

void to_calendar_time_utc(CPU& c) {
    const Calendar cal = guest_buffer_fits(c.x[0], sizeof(int64_t))
                             ? utc_calendar(ld<int64_t>(c.x[0])).value_or(Calendar{}) : Calendar{};
    uint64_t v = 0;
    std::memcpy(&v, &cal, 8);
    c.x[0] = v;
}
NX_HLE("_ZN2nn4time19ToCalendarTimeInUtcERKNS0_9PosixTimeE", to_calendar_time_utc);

void to_posix_time_utc(CPU& c) {
    c.x[0] = guest_buffer_fits(c.x[0], sizeof(Calendar)) ? uint64_t(from_utc(ld<Calendar>(c.x[0])).value_or(0)) : 0;
}
NX_HLE("_ZN2nn4time18ToPosixTimeFromUtcERKNS0_12CalendarTimeE", to_posix_time_utc);

// ToPosixTime(int* count, PosixTime* out, int max, const CalendarTime& local): in the time zone ToCalendarTime uses,
// so the two undo each other (a replay's: UTC, whatever the machine's own zone).
void to_posix_time(CPU& c) {
    const uint64_t count_out = c.x[0];
    c.x[0] = 0;
    if (!count_out) return;
    const int32_t max = int32_t(c.x[2]);
    if (!guest_buffer_fits(count_out, sizeof(int32_t)) ||
        (max > 0 && c.x[1] && !guest_buffer_fits(c.x[1], uint64_t(std::min(max, 2)) * sizeof(int64_t))) ||
        (c.x[3] && !guest_buffer_fits(c.x[3], sizeof(Calendar)))) {
        c.x[0] = kInvalidUserBuffer;
        return;
    }
    st<int32_t>(count_out, 0);
    if (!c.x[1] || max <= 0 || !c.x[3]) return;
    Calendar cal = ld<Calendar>(c.x[3]);
    cal.pad = 0;
    const auto utc = from_utc(cal);
    if (!utc) return;
    if (!local_time_mode()) {
        st<int64_t>(c.x[1], *utc);
        st<int32_t>(count_out, 1);
        return;
    }

    std::array<int64_t, 2> candidates{};
    int count = 0;
    // A fall-back hour may map to two instants. Spring-forward times fail both round trips.
    for (int daylight : {0, 1}) {
        std::tm tm{};
        tm.tm_year = cal.year - 1900, tm.tm_mon = cal.month - 1, tm.tm_mday = cal.day;
        tm.tm_hour = cal.hour, tm.tm_min = cal.minute, tm.tm_sec = cal.second, tm.tm_isdst = daylight;
        const int64_t posix = int64_t(std::mktime(&tm));
        const auto back = local_calendar(posix);
        if (!back || calendar(*back) != cal || (count && candidates[0] == posix)) continue;
        candidates[count++] = posix;
    }
    if (count == 2 && candidates[1] < candidates[0]) std::swap(candidates[0], candidates[1]);
    count = std::min(count, max);
    for (int k = 0; k < count; ++k) st<int64_t>(c.x[1] + sizeof(int64_t) * k, candidates[k]);
    st<int32_t>(count_out, count);
}
NX_HLE("_ZN2nn4time11ToPosixTimeEPiPNS0_9PosixTimeEiRKNS0_12CalendarTimeE", to_posix_time);

// ---- nn::aoc --------------------------------------------------------------------------------------------------

void count_aoc(CPU& c) { c.x[0] = uint32_t(installed_aoc().size()); }
NX_HLE("_ZN2nn3aoc17CountAddOnContentEv", count_aoc);

// ListAddOnContent(int* out, int offset, int count) -> how many written
void list_aoc(CPU& c) {
    const uint64_t out = c.x[0];
    const int32_t limit = int32_t(c.x[2]);
    c.x[0] = 0;
    if (!out || limit <= 0) return;
    const std::vector<int32_t> all = installed_aoc();
    const size_t offset = size_t(std::max<int32_t>(int32_t(c.x[1]), 0));
    if (offset >= all.size()) return;
    const size_t count = std::min(all.size() - offset, size_t(limit));
    const size_t bytes = count * sizeof(int32_t);
    if (!guest_buffer_fits(out, bytes)) return;
    std::memcpy(reinterpret_cast<void*>(out), all.data() + offset, bytes);
    c.x[0] = uint32_t(count);
}
NX_HLE("_ZN2nn3aoc16ListAddOnContentEPiii", list_aoc);

// ---- applets the PC has no counterpart for -----------------------------------------------------------------------

void show_error(CPU& c) {
    const uint32_t result = uint32_t(c.x[0]);
    char code[16];  // as the console's dialog writes it
    std::snprintf(code, sizeof code, "%04u-%04u", 2000 + (result & 0x1FF), (result >> 9) & 0x1FFF);
    log("nn::err::ShowError(%#x): %s", result, code);
    tell_player("The game reports an error: {0}", code);
    stub_hit("applet", hle_current_name());
}
NX_HLE("_ZN2nn3err9ShowErrorENS_6ResultE", show_error);

void show_aoc_version_error(CPU&) {
    log("nn::err::ShowUnacceptableAddOnContentVersionError");
    tell_player("The game can't use this version of its add-on content.");
    stub_hit("applet", hle_current_name());
}
NX_HLE("_ZN2nn3err40ShowUnacceptableAddOnContentVersionErrorEv", show_aoc_version_error);

void show_shop(CPU&) {
    log("nn::ec::ShowShopAddOnContentList: no shop on the PC");
    tell_player("There is no shop here. Add-on content plays once your own copy of it is among the game's files.");
    stub_hit("applet", hle_current_name());
}
NX_HLE("_ZN2nn2ec24ShowShopAddOnContentListENS_13ApplicationIdE", show_shop);
NX_HLE("_ZN2nn2ec24ShowShopAddOnContentListENS_13ApplicationIdERKNS_7account10UserHandleE", show_shop);

// The VR mode (Toy-Con goggles). Not allowed unless the player's settings do (set_vr_allowed), as a parent can forbid it on the
// console: the game then says so and stays in its menu. Allowed, the game draws a picture for each eye by itself.
std::atomic<bool> g_vr_allowed{false}, g_vr{false};
constexpr uint32_t kStereoVisionDenied = 0xD08E;  // what the SDK's BeginVrMode answers when it isn't permitted

void stereo_vision_permission(CPU& c) { c.x[0] = g_vr_allowed ? 1 : 0; }
NX_HLE("_ZN2nn4pctl27CheckStereoVisionPermissionEb", stereo_vision_permission);
void begin_vr_mode(CPU& c) {
    if (!g_vr_allowed) {
        log("nn::pl::BeginVrMode: the VR mode is off in the settings");
        c.x[0] = kStereoVisionDenied;
        return;
    }
    if (!g_vr.exchange(true)) log("nn::pl: the VR mode begins");
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2pl11BeginVrModeEv", begin_vr_mode);
void end_vr_mode(CPU& c) {
    if (g_vr.exchange(false)) log("nn::pl: the VR mode ends");
    c.x[0] = 0;
}
NX_HLE("_ZN2nn2pl9EndVrModeEv", end_vr_mode);

}  // namespace
void set_vr_allowed(bool allowed) { g_vr_allowed = allowed; }
bool vr_mode() { return g_vr; }
namespace {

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
