// The mark of a start under way (start_mark.hpp).
#include "qilin/host/start_mark.hpp"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <system_error>

#include "qilin/host/paths.hpp"
#include "qilin/host/vulkan.hpp"
#include "qilin/program_name.hpp"

namespace qilin::host {

namespace {
std::filesystem::path g_mark;
std::atomic<bool> g_marked{false};
}  // namespace

std::string begin_start(const std::filesystem::path& folder) {
    const std::filesystem::path mark = folder / (std::string(g_program_name) + ".starting");
    std::error_code ec;
    std::string why;
    const char* const asked = std::getenv("QILIN_VULKAN_LAYERS");
    if (asked && std::strcmp(asked, "off") == 0) why = "QILIN_VULKAN_LAYERS=off";
    else if (!(asked && std::strcmp(asked, "on") == 0) && std::filesystem::exists(mark, ec)) why = "the last start didn't get as far as its first picture";
    if (!why.empty()) Gpu::leave_out_overlays();
    if (std::ofstream file(mark, std::ios::trunc); file) {
        file << app_title() << " started and hasn't shown its first picture yet (or it never did: then the next start leaves other "
                "programs' Vulkan overlays out of the game). The game deletes this file at its first picture.\n";
        file.close();
        g_mark = mark;
        g_marked.store(true, std::memory_order_release);
    }
    return why;
}

void start_done() {
    if (!g_marked.load(std::memory_order_relaxed) || !g_marked.exchange(false, std::memory_order_acq_rel)) return;
    std::error_code ec;
    std::filesystem::remove(g_mark, ec);
}

}  // namespace qilin::host
