// TOAD_START_STAGE (start_stage.h): boots straight into one course.
//
// The game's top level is ProductSequence, a nerve machine: Boot, then Title (a save exists) or Stage (a new file,
// for the prologue), then CourseSelect and Stage. The course to load is the course id at the start of the
// sequence's ProductStageStartParam, which the course select fills in and ProductStateStage::appear reads.
// Two sites take over, both reached only through vtables, so their dispatch-table entries are enough:
//
// - the Boot nerve's execute (an anonymous `ldr x0, [x1]; b ProductSequence::exeBoot`): once the boot state is done
//   it closes the screen with the course's start wipe, as the sequence does leaving the course select, and moves
//   the sequence to the Stage nerve. The title is never started, so the title scene is not loaded.
// - ProductStateStage::appear: in place of the game's own choice (the season's opening, the trick art, or the
//   course select's course), the requested course: its season made current, player 1 entered, the stage started
//   (GameDataFunction::startStage) and the state's load nerve set, as appear does.
//
// Both act once; after the first course the game runs as it would, so a clear or a retire goes to the course select.
#include "nx/game/start_stage.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <nx/cpu.h>
#include <nx/module.h>
#include <nx/runtime.h>

namespace nx::game {

StageRequest parse_stage_request(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) text.remove_prefix(1);
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.remove_suffix(1);
    StageRequest r;
    if (text.empty()) return r;
    auto lower_eq = [](std::string_view a, std::string_view b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i)
            if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
                return false;
        return true;
    };
    if (lower_eq(text, "list")) {
        r.kind = StageRequest::List;
        return r;
    }
    // A number, or two joined by '-'.
    auto number = [](std::string_view s, int& out) {
        if (s.empty() || s.size() > 6) return false;
        int v = 0;
        for (char ch : s) {
            if (ch < '0' || ch > '9') return false;
            v = v * 10 + (ch - '0');
        }
        out = v;
        return true;
    };
    if (number(text, r.course)) {
        r.kind = StageRequest::Course;
        return r;
    }
    if (const size_t dash = text.find('-'); dash != std::string_view::npos &&
        number(text.substr(0, dash), r.season) && number(text.substr(dash + 1), r.stage)) {
        r.kind = StageRequest::SeasonStage;
        return r;
    }
    r.kind = StageRequest::Name;
    r.name = text;
    return r;
}

const CourseRow* match_course(const StageRequest& req, const CourseRow* rows, int count) {
    switch (req.kind) {
    case StageRequest::Course:
        for (int i = 0; i < count; ++i)
            if (rows[i].course == req.course) return &rows[i];
        return nullptr;
    case StageRequest::SeasonStage:
        for (int i = 0; i < count; ++i)
            if (rows[i].season == req.season && rows[i].stage == req.stage) return &rows[i];
        return nullptr;
    case StageRequest::Name: {
        for (int i = 0; i < count; ++i)  // exact first, as the game's own StageListHolder::tryCalcCourseId
            if (rows[i].name && req.name == rows[i].name) return &rows[i];
        for (int i = 0; i < count; ++i) {
            if (!rows[i].name) continue;
            const std::string_view n = rows[i].name;
            if (n.size() != req.name.size()) continue;
            bool same = true;
            for (size_t k = 0; k < n.size() && same; ++k)
                same = std::tolower(static_cast<unsigned char>(n[k])) ==
                       std::tolower(static_cast<unsigned char>(req.name[k]));
            if (same) return &rows[i];
        }
        return nullptr;
    }
    case StageRequest::None:
    case StageRequest::List: break;
    }
    return nullptr;
}

namespace {

// ---- 1.3.0 layout (main-relative; install_hooks only calls in for the 1.3.0 table) -----------------------------
// The ProductSequence nerves (anonymous objects in .data; each a vtable whose first entry is the execute).
constexpr uint64_t kBootNerve = 0x10056d8, kBootNerveExecute = 0x256ab0;
constexpr uint64_t kTitleNerve = 0x10056e0, kTitleNerveExecute = 0x256ac0;
constexpr uint64_t kStageNerve = 0x10056f0, kStageNerveExecute = 0x256ae0;
// ProductStateStage's load nerve: what appear sets last (main+0x258674).
constexpr uint64_t kStageLoadNerve = 0x1005da8;
// ProductSequence: +0xb0 its IUseSequenceMsg, +0xc0 GameDataHolder*, +0xc8 the sequence-message director.
// +0x130 ProductAsyncResourceLoader*.
constexpr uint64_t kSeqMsg = 0xb0, kSeqHolder = 0xc0, kSeqMsgDirector = 0xc8, kSeqLoader = 0x130;
// ProductAsyncResourceLoader: +0x18 a load is running, +0x1b the title's load is done (tryStartTitleLoad).
constexpr uint64_t kLoaderBusy = 0x18, kLoaderTitleDone = 0x1b;
// ProductStateStage: +0x10 and +0x60 two flags appear clears, +0x18 ProductSequence*, +0x28 ProductStageStartParam*
// (course id at +0).
constexpr uint64_t kStateFlagA = 0x10, kStateFlagB = 0x60, kStateSequence = 0x18, kStateStartParam = 0x28;
// GameDataHolder +0x18 StageListHolder*; StageListHolder +0 SeasonInfoList*; SeasonInfoList +0x10 the number of
// courses, +0x18 their rows of 0x40 bytes: season +0, stage +4, course id +8, type id +0x10, name +0x28
// (StageListHolder::calcSeasonAndStageId, SeasonInfoList::getStageInfoByIndex, findStageName,
// StageDatabaseInfo::isStagePicture).
constexpr uint64_t kHolderStageList = 0x18, kListCount = 0x10, kListRows = 0x18, kRowSize = 0x40;
constexpr uint64_t kRowSeason = 0, kRowStage = 4, kRowCourse = 8, kRowType = 0x10, kRowName = 0x28;

StageRequest g_req;
std::string g_text;
bool g_pending = false;
bool g_redirected = false;
bool g_boot_done = false;
uint64_t g_base = 0;
Fn g_boot_execute = nullptr, g_stage_appear = nullptr;
uint64_t g_set_nerve = 0, g_update_nerve_state = 0, g_start_wipe_close = 0, g_picture_wipe_close = 0;
uint64_t g_set_season = 0, g_entry_player = 0, g_start_stage = 0, g_title_load = 0;

bool plausible(uint64_t p) { return p >= 0x1000 && !(p & 7); }

std::vector<CourseRow> read_courses(uint64_t holder) {
    std::vector<CourseRow> rows;
    if (!plausible(holder)) return rows;
    const uint64_t list_holder = ld<uint64_t>(holder + kHolderStageList);
    if (!plausible(list_holder)) return rows;
    const uint64_t list = ld<uint64_t>(list_holder);
    if (!plausible(list)) return rows;
    const int32_t n = ld<int32_t>(list + kListCount);
    const uint64_t base = ld<uint64_t>(list + kListRows);
    if (n <= 0 || n > 4096 || !plausible(base)) return rows;
    rows.reserve(size_t(n));
    for (int32_t i = 0; i < n; ++i) {
        const uint64_t r = base + uint64_t(i) * kRowSize;
        CourseRow row;
        row.season = ld<int32_t>(r + kRowSeason);
        row.stage = ld<int32_t>(r + kRowStage);
        row.course = ld<int32_t>(r + kRowCourse);
        row.type = ld<int32_t>(r + kRowType);
        const uint64_t name = ld<uint64_t>(r + kRowName);
        row.name = name ? reinterpret_cast<const char*>(name) : nullptr;
        rows.push_back(row);
    }
    return rows;
}

void log_courses(const std::vector<CourseRow>& rows) {
    log("start-stage: %zu courses (course id, season-stage, name):", rows.size());
    for (const CourseRow& r : rows)
        log("start-stage:   %4d  %d-%-3d %s%s", r.course, r.season, r.stage, r.name ? r.name : "?",
            r.type == kCoursePicture ? " (picture)" : "");
}

[[noreturn]] void list_and_exit(uint64_t holder) {
    const std::vector<CourseRow> rows = read_courses(holder);
    log_courses(rows);
    for (const CourseRow& r : rows)
        std::printf("%4d %d-%-3d %s%s\n", r.course, r.season, r.stage, r.name ? r.name : "?",
                    r.type == kCoursePicture ? " (picture)" : "");
    std::fflush(stdout);
    flush_log();
    std::_Exit(0);
}

void call_guest(CPU& c, uint64_t fn, uint64_t a0, uint64_t a1 = 0, uint64_t a2 = 0) {
    c.x[0] = a0;
    c.x[1] = a1;
    c.x[2] = a2;
    guest_call(c, fn);
}

// The requested course in the game's list, logged; false (and the list logged) when it is not there.
bool find_row(uint64_t holder, CourseRow& out) {
    const std::vector<CourseRow> rows = read_courses(holder);
    const CourseRow* row = match_course(g_req, rows.data(), int(rows.size()));
    if (!row) {
        log("start-stage: %s is not in the game's course list; the game's own start", g_text.c_str());
        log_courses(rows);
        return false;
    }
    if (row->type == kCoursePicture) {  // StageScene would find no stage archive and fault
        log("start-stage: %s is a picture (a page of the book), not a stage; the game's own start",
            row->name ? row->name : "?");
        return false;
    }
    out = *row;
    return true;
}

// The sequence closes the screen as it does leaving the course select (ProductSequence::exeCourseSelect): a picture
// demo with its own wipe, any other course with the course's start wipe. The stage scene opens that wipe
// (WipeOpen1st/2nd) and would leave any other closed.
void close_screen_for(CPU& c, uint64_t seq, const CourseRow& row) {
    const uint64_t director = ld<uint64_t>(seq + kSeqMsgDirector);
    const uint64_t send = row.type == kCoursePictureDemo ? g_picture_wipe_close : g_start_wipe_close;
    call_guest(c, send, seq + kSeqMsg, director ? director + 0x10 : 0, uint64_t(uint32_t(row.course)));
}

// The Boot nerve's execute(NerveKeeper* in x1; the sequence is its host, at +0), in place of ProductSequence::exeBoot:
// the boot state runs as before. When it is done the resources the title loads in the background are loaded and
// waited for (the "Stationed(2nd And CourseSelect)" and "PreloadProduct" categories: the stage HUD's layouts, common
// objects, the bosses), as every course the player reaches has them. Then the sequence goes to the Stage nerve behind
// the course's start wipe, for a new file and a saved one alike. (exeBoot would close a new file's screen with the
// prologue's white circle wipe, and the wipe keeper takes no other close after it, so the start wipe would never
// open.)
void hook_boot_execute(CPU& c) {
    if (!g_pending) return g_boot_execute(c);
    const uint64_t seq = ld<uint64_t>(c.x[1]);
    const uint64_t holder = ld<uint64_t>(seq + kSeqHolder);
    if (g_req.kind == StageRequest::List) list_and_exit(holder);  // the list is loaded with the game data holder
    CourseRow row;
    if (!find_row(holder, row)) {  // the game's own boot from here on
        g_pending = false;
        return g_boot_execute(c);
    }
    if (!g_boot_done) {
        call_guest(c, g_update_nerve_state, seq);
        if (!(c.x[0] & 1)) return;  // the boot state is still running
        g_boot_done = true;
        log("start-stage: boot done; loading what the title loads");
    }
    const uint64_t loader = ld<uint64_t>(seq + kSeqLoader);
    if (plausible(loader) && !ld<uint8_t>(loader + kLoaderTitleDone)) {
        if (!ld<uint8_t>(loader + kLoaderBusy)) call_guest(c, g_title_load, loader);  // once the boot's own load ends
        return;
    }
    g_redirected = true;
    log("start-stage: past the title and the menus for %s", g_text.c_str());
    close_screen_for(c, seq, row);
    call_guest(c, g_set_nerve, seq, g_base + kStageNerve);
}

// ProductStateStage::appear(this in x0).
void hook_stage_appear(CPU& c) {
    if (!g_pending) return g_stage_appear(c);
    const uint64_t self = c.x[0];
    const uint64_t seq = ld<uint64_t>(self + kStateSequence);
    const uint64_t holder = ld<uint64_t>(seq + kSeqHolder);
    if (g_req.kind == StageRequest::List) list_and_exit(holder);
    g_pending = false;
    CourseRow row;
    if (!find_row(holder, row)) return g_stage_appear(c);
    const uint64_t param = ld<uint64_t>(self + kStateStartParam);
    log("start-stage: course %d (%d-%d) %s", row.course, row.season, row.stage, row.name ? row.name : "?");
    if (!g_redirected) close_screen_for(c, seq, row);  // the boot hook did not run (not expected)
    st<uint8_t>(self + kStateFlagA, 0);
    st<uint8_t>(self + kStateFlagB, 0);
    if (plausible(param)) st<int32_t>(param, row.course);
    call_guest(c, g_set_season, holder, uint64_t(uint32_t(row.season)));
    call_guest(c, g_entry_player, holder, 0, 0);
    call_guest(c, g_start_stage, holder, uint64_t(uint32_t(row.season)), uint64_t(uint32_t(row.stage)));
    call_guest(c, g_set_nerve, self, g_base + kStageLoadNerve);
}

Fn* table_entry(const LoadedModule& m, uint64_t offset) {
    if (offset < m.info->text || offset >= m.info->text + m.info->text_size) return nullptr;
    return &m.table[(offset - m.info->text) / 4];
}

// The nerve object's vtable's first entry, read from the loaded (relocated) .data.
uint64_t nerve_execute(uint64_t nerve) {
    const uint64_t vtable = ld<uint64_t>(nerve);
    return plausible(vtable) ? ld<uint64_t>(vtable) : 0;
}

}  // namespace

int install_start_stage(const LoadedModule& m) {
    const char* env = std::getenv("TOAD_START_STAGE");
    if (!env || !*env) return 0;
    g_text = env;
    g_req = parse_stage_request(g_text);
    if (g_req.kind == StageRequest::None) return 0;
    g_base = m.base;

    struct Sym {
        uint64_t* out;
        const char* name;
    };
    const Sym syms[] = {
        {&g_set_nerve, "_ZN2al8setNerveEPNS_9IUseNerveEPKNS_5NerveE"},
        {&g_update_nerve_state, "_ZN2al16updateNerveStateEPNS_9IUseNerveE"},
        {&g_start_wipe_close, "_ZN2kp29sendSequenceMsgStartWipeCloseEPK15IUseSequenceMsgPS0_i"},
        {&g_picture_wipe_close, "_ZN2kp35sendSequenceMsgPictureDemoWipeCloseEPK15IUseSequenceMsgPS0_i"},
        {&g_set_season, "_ZN16GameDataFunction18setCurrentSeasonIdE20GameDataHolderWriteri"},
        {&g_entry_player, "_ZN19PlayerEntryFunction11entryPlayerE20GameDataHolderWriterii"},
        {&g_start_stage, "_ZN16GameDataFunction10startStageE20GameDataHolderWriterii"},
        {&g_title_load, "_ZN26ProductAsyncResourceLoader17tryStartTitleLoadEv"},
    };
    for (const Sym& s : syms) {
        *s.out = find_symbol(s.name);
        if (!*s.out) {
            log("start-stage: %s not found; TOAD_START_STAGE ignored", s.name);
            return 0;
        }
    }
    const uint64_t appear = find_symbol("_ZN17ProductStateStage6appearEv");
    if (nerve_execute(m.base + kBootNerve) != m.base + kBootNerveExecute ||
        nerve_execute(m.base + kTitleNerve) != m.base + kTitleNerveExecute ||
        nerve_execute(m.base + kStageNerve) != m.base + kStageNerveExecute || appear != m.base + 0x2584f0) {
        log("start-stage: the sequence's nerves are not where 1.3.0 has them; TOAD_START_STAGE ignored");
        return 0;
    }
    Fn* boot = table_entry(m, kBootNerveExecute);
    Fn* stage = table_entry(m, appear - m.base);
    if (!boot || !*boot || !stage || !*stage) {
        log("start-stage: no lifted function at the sites; TOAD_START_STAGE ignored");
        return 0;
    }
    g_boot_execute = *boot;
    g_stage_appear = *stage;
    *boot = &hook_boot_execute;
    *stage = &hook_stage_appear;
    g_pending = true;
    log("start-stage: %s requested", g_text.c_str());
    return 2;
}

}  // namespace nx::game
