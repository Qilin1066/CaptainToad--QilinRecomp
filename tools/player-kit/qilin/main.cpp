// The kit's `qilin` for Captain Toad: Treasure Tracker: what the launcher's
// game.txt runs (tools/player-kit/launcher/ADOPTING.md).
//
//   qilin identify <folder> --json [--build <name>] [--keys <prod.keys or folder>]
//       the identify contract: one JSON object, exit 0 / 3 / 2
//   qilin extract <folder> --out <game folder> [--keys ...] [--room <MB to leave free for what comes after>]
//       the NSPs' ExeFS, RomFS and add-on content into <game folder>, or for an
//       extracted folder only <game folder>/layout.txt naming it
//   qilin lift <game folder> <gen folder> --kit <kit folder>
//       the lifter (the kit's Python, kit/lift/recomp) on main and sdk, on
//       several processes; skipped for a module lifted already by the same
//       lifter (<game folder>/lift-<module>.stamp). --reach short (or QILIN_LIFT_REACH=short) leaves out the
//       functions that nothing seems to reach; full, the default, none; full too once the game has called one that
//       was left out (<game folder>/lift-full.txt, which the game writes)
//   qilin shaders <game folder> --kit <kit folder>
//       the game's shader programs as SPIR-V, <game folder>/shaders.pack: the kit's
//       Python runs kit/gpu/build_shader_cache.py with the kit's own translator
//       (kit/bin/shader_xlate), so no .NET is needed; skipped when up to date
//   qilin list <nsp or xci> [--keys ...]
//       its contents (for the player's own questions)
//   qilin --version
//
// Keys are read from where the player keeps them (switch_keys.hpp) and never
// printed or written.
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cstdint>
#include <exception>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <system_error>
#include <vector>

#include "game.hpp"
#include "qilin/command_line.hpp"
#include "qilin/path.hpp"
#include "run.hpp"
#include "switch_fs.hpp"

#ifndef TOAD_VERSION
#define TOAD_VERSION "0.0.0"
#endif

namespace {

namespace fs = std::filesystem;

void out(const std::string& s) {
    std::fputs(s.c_str(), stdout);
    std::fflush(stdout);
}
void err(const std::string& s) {
    std::fputs(s.c_str(), stderr);
    std::fflush(stderr);
}

int usage() {
    err("usage:\n"
        "  qilin identify <folder> --json [--build <name>] [--keys <prod.keys or its folder>]\n"
        "  qilin extract <folder> --out <game folder> [--keys ...] [--room <MB to leave free>]\n"
        "  qilin lift <game folder> <gen folder> --kit <kit folder> [--reach full|short]\n"
        "  qilin shaders <game folder> --kit <kit folder>\n"
        "  qilin list <file.nsp or .xci> [--keys ...]\n"
        "  qilin --version\n");
    return 2;
}

struct Args {
    std::vector<std::string> positional;
    std::optional<std::string> build, keys, out, kit, reach, room;
    bool json = false;
    bool bad = false;
};

Args parse(int argc, char** argv) {
    Args a;
    for (int i = 2; i < argc; ++i) {
        const std::string s = argv[i];
        auto value = [&](std::optional<std::string>& slot) {
            if (i + 1 >= argc) a.bad = true;
            else slot = argv[++i];
        };
        if (s == "--json") a.json = true;
        else if (s == "--build") value(a.build);
        else if (s == "--keys") value(a.keys);
        else if (s == "--out" || s == "-o") value(a.out);
        else if (s == "--kit") value(a.kit);
        else if (s == "--reach") value(a.reach);
        else if (s == "--room") value(a.room);
        else if (s.starts_with("--")) a.bad = true;
        else a.positional.push_back(s);
    }
    return a;
}

toad::Options options_from(const Args& a) {
    toad::Options o;
    if (a.keys) o.keys = qilin::native_path(*a.keys);
    return o;
}

int cmd_identify(const Args& a) {
    if (a.positional.size() != 1) return usage();
    const toad::Identity i = toad::identify(qilin::native_path(a.positional[0]), a.build.value_or(""), options_from(a));
    if (a.json) out(toad::to_json(i));
    else out(i.message + "\n");
    return i.code;
}

int cmd_extract(const Args& a) {
    if (a.positional.size() != 1 || !a.out) return usage();
    toad::Options options = options_from(a);
    if (a.room) {
        uint64_t mb = 0;
        const char* const end = a.room->data() + a.room->size();
        const auto [at, problem] = std::from_chars(a.room->data(), end, mb);
        if (problem != std::errc() || at != end || mb > 1000000) return usage();
        options.room = mb << 20;
    }
    std::string error;
    const int code = toad::extract(qilin::native_path(a.positional[0]), qilin::native_path(*a.out), options,
                                   [](const std::string& line) { out(line + "\n"); }, error);
    if (code != 0) err(error + "\n");
    return code;
}

// The kit's Python: QILIN_PYTHON if set, else the one the kit bundles.
std::optional<fs::path> find_python(const fs::path& kit) {
    // (the wide environment on Windows: a path outside the ANSI code page)
#if defined(_WIN32)
    if (const wchar_t* env = _wgetenv(L"QILIN_PYTHON"); env && *env) return fs::path(env);
#else
    if (const char* env = std::getenv("QILIN_PYTHON"); env && *env) return fs::path(env);
#endif
    std::vector<fs::path> candidates;
#if defined(_WIN32)
    candidates.push_back(kit / "python" / "python.exe");
#else
    candidates.push_back(kit / "python" / "bin" / "python3");
#if defined(__APPLE__) && defined(__aarch64__)
    candidates.push_back(kit / "python-arm64" / "bin" / "python3");
#elif defined(__APPLE__)
    candidates.push_back(kit / "python-x86_64" / "bin" / "python3");
#endif
#endif
    for (const fs::path& p : candidates) {
        std::error_code ec;
        if (fs::is_regular_file(p, ec)) return p;
    }
    return std::nullopt;
}

int cmd_lift(const Args& a) {
    if (a.positional.size() != 2 || !a.kit) return usage();
    const fs::path game = qilin::native_path(a.positional[0]);
    const fs::path gen = qilin::native_path(a.positional[1]);
    const fs::path kit = qilin::native_path(*a.kit);
    std::string error;
    const auto layout = toad::read_layout(game, error);
    if (!layout) {
        err(error + "\n");
        return 2;
    }
    const auto python = find_python(kit);
    if (!python) {
        err("The kit's Python isn't there (kit/python): the download is incomplete. Download it again.\n");
        return 2;
    }
    const fs::path lifter = kit / "lift";
    // The lifter is a package (lift/recomp): run as `python -m recomp`, isolated
    // from the player's own Python settings, with the kit's folder on its path.
    static constexpr const char* kBoot =
        "import sys, runpy; sys.path.insert(0, sys.argv.pop(1)); runpy.run_module('recomp', run_name='__main__', alter_sys=True)";
    // main's functions the runtime takes over (runtime/game/data, kit-python.sh puts it beside the lifter): their
    // direct callers must reach them through the dispatch table, or the game's own code runs instead.
    const fs::path dispatched = lifter / "v130_dispatched.txt";
    {
        std::error_code ec;
        if (!fs::is_regular_file(dispatched, ec)) {
            err("The kit's lifter isn't all there (kit/lift/v130_dispatched.txt): the download is incomplete. "
                "Download it again.\n");
            return 2;
        }
    }
    struct Module {
        const char* name;
        const char* base;
        int code = 0;
        std::string error{};
    };
    Module modules[] = {{"main", "0x4000000000"}, {"sdk", "0x4010000000"}};
    for (const Module& m : modules) {
        std::error_code ec;
        if (!fs::is_regular_file(layout->exefs / m.name, ec)) {
            err("The game's ExeFS has no " + std::string(m.name) + " (" + qilin::utf8_path(layout->exefs) + ").\n");
            return 2;
        }
    }
    std::string reach = a.reach.value_or("");
    if (const char* env = std::getenv("QILIN_LIFT_REACH"); reach.empty() && env) reach = env;
    const std::string wanted = std::exchange(reach, toad::lift_reach(game, reach));
    if (reach.empty()) {
        err("--reach (QILIN_LIFT_REACH) is full or short, not " + wanted + ".\n");
        return 2;
    }
    if (reach != wanted && !wanted.empty()) out("An earlier build lacked code that the game needs: this one has all of it\n");
    const auto lift = [&](Module& m) {
        const bool main = std::string_view(m.name) == "main";
        // --stamp (recomp/files.py): in the game folder, not gen/ (the launcher keys every object on gen/'s other
        // files), so a rebuild with the same lifter and game skips the lift and its unchanged files.
        // --reach short: without the functions that nothing in the game or the runtime can reach (recomp/reach.py), a
        // third of what there is to compile.
        std::vector<std::string> args{"-I", "-c", kBoot, qilin::utf8_path(lifter), qilin::utf8_path(layout->exefs / m.name),
                                      qilin::utf8_path(gen / m.name), "--name", m.name, "--base", m.base,
                                      "--stamp", qilin::utf8_path(game / ("lift-" + std::string(m.name) + ".stamp")),
                                      "--reach", reach, "--with", qilin::utf8_path(layout->exefs / (main ? "sdk" : "main"))};
        if (main) {
            args.push_back("--dispatched");
            args.push_back(qilin::utf8_path(dispatched));
        }
        m.code = toad::run_program(*python, args, m.error);
    };
    // Both at once where the memory allows: a third of a lift is its analysis, which keeps one processor busy only.
    static constexpr uint64_t kBothAtOnce = 4ull << 30;
    if (std::thread::hardware_concurrency() >= 4 && toad::free_memory() >= kBothAtOnce) {
        out("Lifting main and sdk\n");
#if defined(_WIN32)
        _putenv_s("QILIN_LIFT_BESIDE", "1");  // (recomp/files.py: each counts on half the memory)
#else
        setenv("QILIN_LIFT_BESIDE", "1", 1);
#endif
        std::thread other(lift, std::ref(modules[1]));
        lift(modules[0]);
        other.join();
    } else {
        for (Module& m : modules) {
            out("Lifting " + std::string(m.name) + "\n");
            lift(m);
            if (m.code != 0) break;
        }
    }
    for (const Module& m : modules) {
        if (m.code == 0) continue;
        err(m.code < 0 ? m.error + "\n" : "The lifter stopped on " + std::string(m.name) + " (exit " + std::to_string(m.code) + ").\n");
        return 2;
    }
    return 0;
}

// The kit's shader translator for this processor (tools/gpu/publish_translator.py's, one per platform).
std::optional<fs::path> find_translator(const fs::path& kit) {
#if defined(__ANDROID__)
    if (const char* env = std::getenv("QILIN_SHADER_TRANSLATOR"); env && *env) return qilin::native_path(env);
#endif
#if defined(_WIN32)
    const fs::path p = kit / "bin" / "shader_xlate.exe";
#elif defined(__APPLE__) && defined(__aarch64__)
    const fs::path p = kit / "bin" / "shader_xlate-arm64";
#elif defined(__APPLE__)
    const fs::path p = kit / "bin" / "shader_xlate-x86_64";
#else
    const fs::path p = kit / "bin" / "shader_xlate";
#endif
    std::error_code ec;
    if (fs::is_regular_file(p, ec)) return p;
    return std::nullopt;
}

int cmd_shaders(const Args& a) {
    if (a.positional.size() != 1 || !a.kit) return usage();
    const fs::path game = qilin::native_path(a.positional[0]);
    const fs::path kit = qilin::native_path(*a.kit);
    std::string error;
    const auto layout = toad::read_layout(game, error);
    if (!layout) {
        err(error + "\n");
        return 2;
    }
    const auto python = find_python(kit);
    const auto translator = find_translator(kit);
    if (!python || !translator) {
        err(std::string("The kit's ") + (python ? "shader translator (kit/bin)" : "Python (kit/python)") +
            " isn't there: the download is incomplete. Download it again.\n");
        return 2;
    }
    // Half the processors (the translator's peak is a few hundred MB a thread), 1 to 4.
    const unsigned threads = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 4u);
    // What a translation that was ended from outside left behind (the player switched the computer or the phone off): the
    // job files and the unfinished pack, some hundred MB each time.
    std::vector<fs::path> left;
    std::error_code ec;
    for (const fs::path& folder : {qilin::deep_path(game), qilin::deep_path(game) / "shader-work"})  // (a job's files lie some 80 characters down)
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string name = qilin::utf8_path(it->path().filename());
            if (name.starts_with(".shader-pack-") || name.starts_with(".shader-jobs-")) left.push_back(it->path());
        }
    for (const fs::path& one : left) fs::remove_all(one, ec);
    out("Translating the game's shaders\n");
    std::vector<std::string> args{"-I", qilin::utf8_path(kit / "gpu" / "build_shader_cache.py"), "--translator",
                                        qilin::utf8_path(*translator), "--romfs", qilin::utf8_path(qilin::deep_path(layout->romfs)), "--exefs",
                                        qilin::utf8_path(layout->exefs), "--work", qilin::utf8_path(qilin::deep_path(game) / "shader-work"),
                                        "--out", qilin::utf8_path(qilin::deep_path(game) / "shaders.pack"), "--threads", std::to_string(threads), "--clean"};
#if defined(__ANDROID__)
    // Android may end the app at any moment: what is translated by then is kept (<pack>.begun). Elsewhere the translator's
    // start costs more than that is worth: it is compiled anew each time (.NET), on a phone it already is.
    args.push_back("--part");
    args.push_back("500");
#endif
    const int code = toad::run_program(*python, args, error);
    if (code != 0) {
        err(code < 0 ? error + "\n" : "The shader translator stopped (exit " + std::to_string(code) + ").\n");
        return 2;
    }
    return 0;
}

int cmd_list(const Args& a) {
    if (a.positional.size() != 1) return usage();
    const fs::path file = qilin::native_path(a.positional[0]);
    // (absolute: "game.nsp" has no parent folder of its own, and keys beside it would go unseen)
    std::error_code abs_ec;
    const auto keys_found = toad::nsp::find_keys(fs::absolute(file, abs_ec).parent_path(), a.keys ? std::optional<fs::path>(qilin::native_path(*a.keys)) : std::nullopt);
    if (!keys_found) {
        err("No prod.keys found: give --keys, or put it beside the NSP.\n");
        return 2;
    }
    const toad::nsp::KeySet keys = toad::nsp::load_keys(*keys_found);
    const toad::nsp::Nsp nsp(file, keys);
    try {
        for (const auto& t : nsp.titles()) {
            const auto& m = t.meta;
            out("title " + toad::nsp::title_id_text(m.title_id) + " version " + std::to_string(m.version) + " (" + toad::version_text(m.version) +
                ") type " + std::to_string(m.type) + "\n");
        }
    } catch (const toad::nsp::Error& e) {
        out(std::string("(no content meta: ") + e.what() + ")\n");
    }
    for (const auto& [name, nca] : nsp.ncas()) {
        out(name + "  " + toad::nsp::content_type_name(nca->content_type()) + "  title " + toad::nsp::title_id_text(nca->title_id()) +
            "  key generation " + std::to_string(nca->key_generation()) + "  " + std::to_string(nca->size()) + " bytes" +
            (nca->has_rights_id() ? "  (title key)" : "") + "\n");
        for (const auto& s : nca->sections()) {
            static constexpr const char* kEnc[] = {"?", "none", "XTS", "CTR", "BKTR"};
            out("    section " + std::to_string(s.index) + ": " + (s.fs_type == 0 ? "RomFS" : s.fs_type == 1 ? "PFS0" : "?") + " " +
                (s.enc_type < 5 ? kEnc[s.enc_type] : "?") + " " + std::to_string(s.size()) + " bytes\n");
        }
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        qilin::CommandLine line(argc, argv);
        argc = line.count();
        argv = line.values();
        if (argc < 2) return usage();
        const std::string command = argv[1];
        if (command == "--version") {
            out(std::string(TOAD_VERSION) + "\n");
            return 0;
        }
        const Args a = parse(argc, argv);
        if (a.bad) return usage();
        if (a.keys && !a.json) {
            // Named by hand: one that isn't there is a typo, not a reason to take keys found elsewhere.
            std::error_code ec;
            if (!fs::exists(qilin::native_path(*a.keys), ec)) {
                err("No keys at " + *a.keys + ": give --keys your prod.keys, or the folder that holds it.\n");
                return 2;
            }
        }
        if (command == "identify") return cmd_identify(a);
        if (command == "extract") return cmd_extract(a);
        if (command == "lift") return cmd_lift(a);
        if (command == "shaders") return cmd_shaders(a);
        if (command == "list") return cmd_list(a);
        return usage();
    } catch (const toad::nsp::Error& e) {
        err(std::string(e.what()) + "\n");
        return 2;
    } catch (const std::exception& e) {
        err(std::string("qilin: ") + e.what() + "\n");
        return 2;
    }
}
