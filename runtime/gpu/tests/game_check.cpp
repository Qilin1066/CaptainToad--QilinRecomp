// The library on the real game's data, for a local machine that has it (never in CI, never committed):
//   TOAD_SHADER_WORK  tools/gpu/build_shader_cache.py's work folder (a run without --clean): every program it extracted
//                     (its newest jobs-*/; TOAD_SHADER_PACK names the pack when --out put it elsewhere) is looked up
//                     the way the NVN layer will (control section + code block), and must be in shaders.pack exactly
//                     when the translator reported it translated (results.tsv), with SPIR-V for the right stage.
//   TOAD_TEXTURES     tools/gpu/game_textures.py's output: every block-linear texture's layout must match the
//                     file's mip offsets and fit its image size; the ones with data are deswizzled and, when
//                     compressed, decoded, and must decode without a bad block.
// With neither set the check is skipped (exit 77).
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "nx/gpu/format.hpp"
#include "nx/gpu/shader.hpp"
#include "nx/gpu/texture.hpp"

using namespace nx::gpu;
namespace fs = std::filesystem;

namespace {

std::vector<std::vector<std::string>> read_tsv(const fs::path& path) {
    std::vector<std::vector<std::string>> rows;
    std::ifstream f(path);
    std::string line;
    bool header = true;
    while (std::getline(f, line)) {
        if (header) {
            header = false;
            continue;
        }
        std::vector<std::string> cols;
        std::stringstream s(line);
        std::string c;
        while (std::getline(s, c, '\t')) cols.push_back(c);
        rows.push_back(std::move(cols));
    }
    return rows;
}

std::vector<uint8_t> read_file(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

// The extracted programs: build_shader_cache.py keeps them in <work>/jobs-<fingerprint>/ (the newest), or jobs/.
fs::path jobs_folder(const fs::path& work) {
    std::error_code ec;
    if (fs::is_regular_file(work / "jobs" / "jobs.tsv", ec)) return work / "jobs";
    fs::path best;
    fs::file_time_type newest{};
    for (const auto& e : fs::directory_iterator(work, ec)) {
        const std::string name = e.path().filename().string();
        if (name.rfind("jobs-", 0) != 0 || !fs::is_regular_file(e.path() / "jobs.tsv", ec)) continue;
        const auto t = fs::last_write_time(e.path() / "jobs.tsv", ec);
        if (best.empty() || t > newest) best = e.path(), newest = t;
    }
    return best;
}

int check_shaders(const fs::path& work) {
    const fs::path jobs_dir = jobs_folder(work);
    if (jobs_dir.empty()) {
        std::fprintf(stderr, "%s has no extracted programs (jobs-*/jobs.tsv): run build_shader_cache.py without --clean\n",
                     work.string().c_str());
        return 1;
    }
    // The pack: TOAD_SHADER_PACK, else the work folder's (build_shader_cache.py without --out).
    const char* pack_env = std::getenv("TOAD_SHADER_PACK");
    auto pack = ShaderPack::open(pack_env && *pack_env ? fs::path(pack_env) : work / "shaders.pack");
    if (!pack) {
        std::fprintf(stderr, "%s\n", pack.error().c_str());
        return 1;
    }
    std::map<std::string, std::string> status;  // key -> translator status
    for (const auto& r : read_tsv(work / "results.tsv"))
        if (r.size() > 4) status[r[0]] = r[4];
    const std::map<std::string, Stage> stages = {{"vertex", Stage::vertex}, {"hull", Stage::tess_control},
                                                 {"domain", Stage::tess_eval}, {"geometry", Stage::geometry},
                                                 {"pixel", Stage::fragment}, {"compute", Stage::compute}};
    size_t jobs = 0, found = 0, missing = 0, bad = 0, uses = 0, uses_found = 0, pre_raster = 0, remap = 0,
           fragment = 0, colour0 = 0, alpha_test = 0;
    const auto start = std::chrono::steady_clock::now();
    for (const auto& job : read_tsv(jobs_dir / "jobs.tsv")) {
        if (job.size() < 4) continue;
        jobs++;
        const std::string& key = job[0];
        const size_t n = std::stoul(job[3]);
        uses += n;
        const auto code = read_file(jobs_dir / ("code_" + key + ".bin"));
        const auto ctrl = read_file(jobs_dir / ("ctrl_" + key + ".bin"));
        if (ctrl.size() < kControlSectionMin || code.size() < code_block_size(ctrl.data())) {
            std::fprintf(stderr, "%s: job files unreadable\n", key.c_str());
            bad++;
            continue;
        }
        const auto r = translate_shader(*pack, ctrl.data(), code.data());
        const auto st = status.find(key);
        const bool expected = st != status.end() && (st->second == "ok" || st->second == "ok-retry");
        if (!r) {
            missing++;
            if (expected || r.error() != ShaderError::not_in_pack) {
                std::fprintf(stderr, "%s: %s\n", key.c_str(), to_string(r.error()));
                bad++;
            }
            continue;
        }
        found++;
        uses_found += n;
        const ShaderInfo& i = **r;
        // The stages before the rasterizer carry the depth remap specialization constant (kDepthRemapSpecId).
        if (i.stage == Stage::vertex || i.stage == Stage::tess_eval || i.stage == Stage::geometry) {
            pre_raster++;
            bool decorated = false;
            for (size_t w = 5; w + 3 < i.spirv.size() && (i.spirv[w] >> 16);) {
                const uint32_t op = i.spirv[w] & 0xffff, words = i.spirv[w] >> 16;
                decorated |= op == 71 && words == 4 && i.spirv[w + 2] == 1 && i.spirv[w + 3] == kDepthRemapSpecId;  // SpecId
                w += words;
            }
            if ((i.flags & kHasDepthRemap) && decorated) remap++;
            else std::fprintf(stderr, "%s: no depth remap\n", key.c_str());
        }
        // Fragment programs with a float colour target 0 carry the alpha test (kHasAlphaTest), and none of them
        // forces early fragment tests (a discard after an early depth write would keep the depth).
        if (i.stage == Stage::fragment) {
            fragment++;
            const bool float0 = (i.output_mask & 1) && i.output_type(0) == NumericType::float_;
            const bool tested = i.flags & kHasAlphaTest;
            bool early = false;
            for (size_t w = 5; w + 2 < i.spirv.size() && (i.spirv[w] >> 16);) {
                const uint32_t op = i.spirv[w] & 0xffff, words = i.spirv[w] >> 16;
                early |= op == 16 && words >= 3 && i.spirv[w + 2] == 9;  // OpExecutionMode EarlyFragmentTests
                w += words;
            }
            colour0 += float0;
            alpha_test += tested;
            if (tested != float0 || (tested && early)) {
                std::fprintf(stderr, "%s: alpha test %s\n", key.c_str(), early ? "with early fragment tests" : "missing");
                bad++;
            }
        }
        const auto want = stages.find(job[1]);
        if (!expected || to_hex(shader_key({code.data(), code_block_size(ctrl.data())})) != key ||
            want == stages.end() || i.stage != want->second || i.spirv.size() < 5 || i.spirv[0] != 0x07230203) {
            std::fprintf(stderr, "%s: wrong record\n", key.c_str());
            bad++;
        }
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::printf("shaders: %zu programs (%zu stages), %zu in the pack (%zu stages), %zu not, %zu problems; "
                "depth remap in %zu of %zu pre-rasterization programs; alpha test in %zu of %zu fragment programs (%zu with a "
                "float colour 0); %.0f ms\n",
                jobs, uses, found, uses_found, missing, bad, remap, pre_raster, alpha_test, fragment, colour0, ms);
    return jobs == 0 || bad || remap != pre_raster ? 1 : 0;
}

// nn::gfx (channel format, type) -> the decoder that applies, if any.
bool bc_of(uint32_t channel, uint32_t type, BcFormat& f) {
    const bool snorm = type == 2;
    switch (channel) {
        case 0x1A: f = BcFormat::bc1_alpha; return true;
        case 0x1B: f = BcFormat::bc2; return true;
        case 0x1C: f = BcFormat::bc3; return true;
        case 0x1D: f = snorm ? BcFormat::bc4_signed : BcFormat::bc4; return true;
        case 0x1E: f = snorm ? BcFormat::bc5_signed : BcFormat::bc5; return true;
        case 0x1F: f = type == 5 ? BcFormat::bc6h_signed : BcFormat::bc6h_unsigned; return true;
        case 0x20: f = BcFormat::bc7; return true;
        default: return false;
    }
}

int check_textures(const fs::path& dir) {
    std::ifstream blob(dir / "textures.bin", std::ios::binary);
    size_t total = 0, block_linear = 0, layout_ok = 0, with_data = 0, deswizzled = 0, decoded = 0, bad_blocks = 0,
           skipped_3d = 0, problems = 0;
    std::map<std::string, size_t> formats;
    const auto start = std::chrono::steady_clock::now();
    for (const auto& c : read_tsv(dir / "textures.tsv")) {
        if (c.size() < 19) continue;
        total++;
        auto num = [&](size_t i) { return uint32_t(std::stoul(c[i])); };
        const int64_t at = std::stoll(c[1]);
        const uint32_t channel = num(3), type = num(4), dim = num(14), tile = num(15), image_size = num(16);
        if (tile != 0) continue;  // pitch-linear: nothing to deswizzle
        block_linear++;
        formats[std::to_string(channel) + "/" + std::to_string(type)]++;
        TextureDesc t;
        t.block_width = num(5), t.block_height = num(6), t.bytes_per_element = num(7);
        t.width = num(8), t.height = num(9), t.levels = num(12), t.block_height_log2 = num(13);
        if (dim == 2 && num(10) > 1) {  // 3D: the block depth is not in the file
            skipped_3d++;
            continue;
        }
        t.layers = num(11) * num(10);
        const TextureLayout l = describe_texture(t);
        std::vector<uint64_t> mips;
        std::stringstream s(c[17]);
        for (std::string m; std::getline(s, m, ',');) mips.push_back(std::stoull(m));
        bool ok = l.levels.size() == mips.size() && l.tiled_size <= image_size;
        for (size_t k = 0; ok && k < mips.size(); k++) ok = l.levels[k].tiled_offset == mips[k];
        if (ok && t.layers > 1) ok = l.tiled_layer_stride * t.layers == image_size;
        if (!ok) {
            if (problems++ < 20)
                std::fprintf(stderr, "layout differs: %s (%ux%u x%u, %u levels, size %u, ours %llu)\n", c[18].c_str(),
                             t.width, t.height, t.layers, t.levels, image_size, (unsigned long long)l.tiled_size);
            continue;
        }
        layout_ok++;
        if (at < 0) continue;
        with_data++;
        std::vector<uint8_t> tiled(image_size), linear(l.linear_size);
        blob.seekg(at);
        blob.read(reinterpret_cast<char*>(tiled.data()), std::streamsize(tiled.size()));
        if (!blob || !deswizzle_texture(l, tiled, linear)) {
            problems++;
            continue;
        }
        deswizzled++;
        // Level 0 of layer 0 through the CPU decoders.
        const LevelLayout& l0 = l.levels[0];
        const auto level0 = std::span<const uint8_t>(linear).subspan(l0.linear_offset, l0.linear_layer_size);
        BcFormat bc;
        if (channel >= 0x2D && channel <= 0x3A) {
            std::vector<uint8_t> rgba(size_t(l0.width) * l0.height * 4);
            const uint64_t bad = decode_astc(level0, l0.width, l0.height, 1, t.block_width, t.block_height, type == 6, rgba);
            bad_blocks += bad;
            decoded++;
            if (bad && problems++ < 20) std::fprintf(stderr, "%llu bad ASTC blocks: %s\n", (unsigned long long)bad, c[18].c_str());
        } else if (bc_of(channel, type, bc)) {
            std::vector<uint8_t> out(size_t(l0.width) * l0.height * bc_decoded_bytes(bc));
            if (!decode_bc(bc, level0, l0.width, l0.height, 1, out)) problems++;
            decoded++;
        }
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::printf("textures: %zu (%zu block linear, %zu 3D not checked), layout matches the file: %zu; with data %zu, "
                "deswizzled %zu, decoded %zu (%zu bad ASTC blocks); %zu problems; %.0f ms\n",
                total, block_linear, skipped_3d, layout_ok, with_data, deswizzled, decoded, bad_blocks, problems, ms);
    std::printf("  formats (nn::gfx channel/type: count):");
    for (const auto& [f, n] : formats) std::printf(" %s:%zu", f.c_str(), n);
    std::printf("\n");
    return total == 0 || problems ? 1 : 0;
}

}  // namespace

int main() {
    const char* work = std::getenv("TOAD_SHADER_WORK");
    const char* textures = std::getenv("TOAD_TEXTURES");
    if (!work && !textures) {
        std::printf("TOAD_SHADER_WORK / TOAD_TEXTURES not set: skipped\n");
        return 77;
    }
    int rc = 0;
    if (work) rc |= check_shaders(work);
    if (textures) rc |= check_textures(textures);
    return rc;
}
