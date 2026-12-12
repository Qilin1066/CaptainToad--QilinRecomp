// Texture dumps: a texture's level and layer (0 and 0 unless asked) as a PNG in TOAD_RENDER_TRACE_DIR, and its channels' ranges in the log.
// TOAD_RENDER_DUMP=<id>@<present>,...: at that present (render_<id>_<present>.png).
// TOAD_RENDER_DUMP_INPUTS=<target id or "window">@<present>,...: during that present, after each draw into the target,
// the textures it sampled (once a present each) and the target (render_<present>_d<draw>_...png). Each of those
// draws is traced too (as TOAD_RENDER_TRACE does), in full: every word of its uniform buffers, 16 vertices, 48 indices.
// Colour textures go through a blit to RGBA16F where the device can (the log then gives the real range, NaNs and
// infinities; the PNG clamps to 0..1), else to RGBA8; 32-bit float depth is written as grey.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "replayer.hpp"

namespace nx::render::detail {

using qilin::host::Buffer;

namespace {

uint32_t crc32(const uint8_t* p, size_t n, uint32_t crc = 0) {
    static const auto table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t k = 0; k < 256; ++k) {
            uint32_t c = k;
            for (int b = 0; b < 8; ++b) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[k] = c;
        }
        return t;
    }();
    crc = ~crc;
    for (size_t k = 0; k < n; ++k) crc = table[(crc ^ p[k]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

void put32(std::vector<uint8_t>& v, uint32_t x) {
    for (int s = 24; s >= 0; s -= 8) v.push_back(uint8_t(x >> s));
}

void chunk(std::vector<uint8_t>& png, const char* type, const std::vector<uint8_t>& data) {
    put32(png, uint32_t(data.size()));
    const size_t at = png.size();
    png.insert(png.end(), type, type + 4);
    png.insert(png.end(), data.begin(), data.end());
    put32(png, crc32(png.data() + at, png.size() - at));
}

// RGBA8 rows as a PNG, the image data in stored (uncompressed) deflate blocks.
bool write_png(const std::string& path, const uint8_t* rgba, uint32_t width, uint32_t height) {
    std::vector<uint8_t> raw;
    raw.reserve(size_t(height) * (size_t(width) * 4 + 1));
    for (uint32_t y = 0; y < height; ++y) {
        raw.push_back(0);  // filter: none
        raw.insert(raw.end(), rgba + size_t(y) * width * 4, rgba + size_t(y + 1) * width * 4);
    }
    std::vector<uint8_t> z{0x78, 0x01};
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw) a = (a + c) % 65521, b = (b + a) % 65521;
    for (size_t at = 0; at < raw.size() || at == 0;) {
        const size_t n = std::min<size_t>(raw.size() - at, 65535);
        z.push_back(at + n == raw.size() ? 1 : 0);
        z.push_back(uint8_t(n)), z.push_back(uint8_t(n >> 8));
        z.push_back(uint8_t(~n)), z.push_back(uint8_t(~n >> 8));
        z.insert(z.end(), raw.begin() + ptrdiff_t(at), raw.begin() + ptrdiff_t(at + n));
        at += n;
        if (n == 0) break;
    }
    put32(z, (b << 16) | a);
    std::vector<uint8_t> png{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    std::vector<uint8_t> ihdr;
    put32(ihdr, width), put32(ihdr, height);
    ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0});  // 8 bits, RGBA
    chunk(png, "IHDR", ihdr);
    chunk(png, "IDAT", z);
    chunk(png, "IEND", {});
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(png.data(), 1, png.size(), f) == png.size();
    std::fclose(f);
    return ok;
}

float half_to_float(uint16_t h) {
    const uint32_t sign = uint32_t(h >> 15) << 31, e = h >> 10 & 0x1F, m = h & 0x3FF;
    uint32_t bits;
    if (e == 0) {
        if (m == 0) {
            bits = sign;
        } else {  // subnormal
            float f = float(m) / 1024.0f / 16384.0f;
            std::memcpy(&bits, &f, 4);
            bits |= sign;
        }
    } else if (e == 31) {
        bits = sign | 0x7F800000u | (m << 13);
    } else {
        bits = sign | ((e + 112) << 23) | (m << 13);
    }
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
}

std::string hex(uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "%llx", static_cast<unsigned long long>(v));
    return b;
}

}  // namespace

void Replayer::report_camera_motion(Frame& frame) {
    const auto* bytes = static_cast<const uint8_t*>(frame.camera_motion_probe.mapped);
    uint16_t xy[2]{};
    float depth = 0;
    std::memcpy(xy, bytes, sizeof xy);
    std::memcpy(&depth, bytes + sizeof xy, sizeof depth);
    double expected_x = 0, expected_y = 0;
    if (frame.camera_motion_has_history) {
        const auto& matrix = frame.camera_motion_transform;
        const double x = frame.camera_motion_x, y = frame.camera_motion_y;
        const auto row = [&](int i) {
            return matrix[i] * x + matrix[i + 1] * y + matrix[i + 2] * double(depth) + matrix[i + 3];
        };
        const double w = row(12);
        if (w > 1e-6) {
            expected_x = std::clamp(row(0) / w - x, -65504.0, 65504.0);
            expected_y = std::clamp(row(4) / w - y, -65504.0, 65504.0);
        }
    }
    std::fprintf(stderr,
                 "fsr3: frame %llu motion at scene centre, depth %g: GPU %g, %g; CPU camera %g, %g render pixels\n",
                 static_cast<unsigned long long>(frame.camera_motion_frame), depth, half_to_float(xy[0]),
                 half_to_float(xy[1]), expected_x, expected_y);
    memory_->destroy(frame.camera_motion_probe);
}

bool Replayer::record_dump(TextureId id, const std::string& name, uint32_t level, uint32_t layer) {
    if (pending_dumps_.size() >= 48) {  // host memory: a present's dumps wait for its end
        std::fprintf(stderr, "render dump: %s: over 48 in one present: not dumped\n", name.c_str());
        return false;
    }
    Texture* t = use(id);
    if (!t || !t->gpu) {
        std::fprintf(stderr, "render dump: %s: texture %llx: no such texture (or no image)\n", name.c_str(),
                     static_cast<unsigned long long>(id));
        return false;
    }
    GpuImage& src = t->gpu;
    std::fprintf(stderr, "render dump: %s: texture %llx nvn format %#x vk %d %ux%u levels %u layers %u samples %u "
                 "drawn %d\n",
                 name.c_str(), static_cast<unsigned long long>(id), t->desc.nvn_format, int(src.format), src.width,
                 src.height, src.levels, src.layers, uint32_t(src.samples), int(t->drawn));
    if (src.samples != VK_SAMPLE_COUNT_1_BIT) {
        std::fprintf(stderr, "render dump: %s: multisampled: not dumped\n", name.c_str());
        return false;
    }
    if (level >= src.levels || layer >= src.layers) {
        std::fprintf(stderr, "render dump: %s: no level %u layer %u\n", name.c_str(), level, layer);
        return false;
    }
    const uint32_t w = std::max(src.width >> level, 1u), h = std::max(src.height >> level, 1u);
    PendingDump d{name, id, w, h, PendingDump::rgba8, {}};
    const VkCommandBuffer cmd = cur_->cmd;
    VkBufferImageCopy region{};
    region.imageExtent = {w, h, 1};
    if (src.aspect & VK_IMAGE_ASPECT_DEPTH_BIT) {
        if (src.format != VK_FORMAT_D32_SFLOAT && src.format != VK_FORMAT_D32_SFLOAT_S8_UINT) {
            std::fprintf(stderr, "render dump: %s: depth format %d: not dumped\n", name.c_str(), int(src.format));
            return false;
        }
        d.kind = PendingDump::depth;
        d.buffer = Buffer::host_readable(gpu_, VkDeviceSize{w} * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        barrier(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        region.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, level, layer, 1};
        vkCmdCopyImageToBuffer(cmd, src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.buffer.buffer, 1, &region);
    } else {
        const bool blit = optimal_features(gpu_, src.format) & VK_FORMAT_FEATURE_BLIT_SRC_BIT;
        const bool integer = src.format == t->format.vk && t->format.numeric != Numeric::float_;
        if (!blit || integer) {
            std::fprintf(stderr, "render dump: %s: format %d can't be blitted: not dumped\n", name.c_str(),
                         int(src.format));
            return false;
        }
        const bool half = optimal_features(gpu_, VK_FORMAT_R16G16B16A16_SFLOAT) & VK_FORMAT_FEATURE_BLIT_DST_BIT;
        d.kind = half ? PendingDump::half : PendingDump::rgba8;
        const VkFormat to = half ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
        GpuImage tmp = make_image(to, VK_IMAGE_ASPECT_COLOR_BIT, Dim::D2, w, h, 1, 1, 1, false);
        if (!tmp) return false;
        barrier(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        barrier(tmp, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit b{};
        b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1};
        b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        b.srcOffsets[1] = b.dstOffsets[1] = {int32_t(w), int32_t(h), 1};
        vkCmdBlitImage(cmd, src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, tmp.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
        barrier(tmp, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        d.buffer = Buffer::host_readable(gpu_, VkDeviceSize{w} * h * (half ? 8 : 4), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        vkCmdCopyImageToBuffer(cmd, tmp.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.buffer.buffer, 1, &region);
        retire(tmp);
    }
    pending_dumps_.push_back(std::move(d));
    return true;
}

void Replayer::record_dumps(uint64_t present) {
    for (const DumpRequest& r : dumps_) {
        if (r.present != present) continue;
        const std::string name = "render_" + hex(r.id) + "_" + std::to_string(present);
        if (!r.layers) {
            record_dump(r.id, name);
            continue;
        }
        const Texture* t = use(r.id);
        const uint32_t layers = t && t->gpu ? t->gpu.layers : 1;
        for (uint32_t layer = 0; layer < layers; ++layer)
            if (!record_dump(r.id, name + "_level" + std::to_string(r.level) + "_layer" + std::to_string(layer),
                             r.level, layer))
                break;
    }
}

bool Replayer::dump_inputs(const char* outcome) {
    const uint64_t present = presents_seen_ + 1;  // the present this draw goes to
    const DumpRequest* wanted = nullptr;
    TextureId target = 0;
    for (const DumpRequest& r : input_dumps_) {
        if (r.present != present) continue;
        for (TextureId c : targets_.colors) {
            if (!c) continue;
            const auto t = textures().find(c);
            if (r.id ? c == r.id : t != textures().end() && t->second.desc.window) wanted = &r, target = c;
        }
    }
    if (!wanted || input_draws_ >= 1024) return false;
    const uint32_t n = input_draws_++;
    const bool dump = n >= wanted->from && n <= wanted->to;
    Program* p = program(draw_.program);
    if (!p) return false;
    std::vector<TexUse> uses;
    resolve_textures(*p, uses);
    std::string line = "render dump inputs @" + std::to_string(present) + " draw " + std::to_string(n) + " (" +
                       outcome + "): program " + hex(draw_.program) + ";" + describe_targets() + "; sampled";
    for (const TexUse& u : uses) {
        if (!u.id) continue;
        const auto t = textures().find(u.id);
        char buf[224];
        std::snprintf(buf, sizeof buf, " %s%llx (set %u binding %u type %x, vk %d %ux%u layers %u levels %u)",
                      u.storage ? "image " : "", static_cast<unsigned long long>(u.id), u.set, u.binding,
                      u.sampler_type, t == textures().end() ? -1 : int(t->second.gpu.format),
                      t == textures().end() ? 0 : t->second.desc.width, t == textures().end() ? 0 : t->second.desc.height,
                      t == textures().end() ? 0 : t->second.gpu.layers, t == textures().end() ? 0 : t->second.gpu.levels);
        line += buf;
    }
    std::fprintf(stderr, "%s\n", line.c_str());
    if (!dump) return false;
    end_pass();
    const std::string prefix = "render_" + std::to_string(present) + "_d" + (n < 10 ? "0" : "") + std::to_string(n);
    for (const TexUse& u : uses) {
        if (!u.id || u.buffer || std::find(inputs_dumped_.begin(), inputs_dumped_.end(), u.id) != inputs_dumped_.end())
            continue;
        inputs_dumped_.push_back(u.id);
        record_dump(u.id, prefix + "_in_" + hex(u.id));
    }
    record_dump(target, prefix + "_out_" + hex(target));  // (the other targets of a multiple-target pass: not)
    return true;
}

void Replayer::write_dumps() {
    wait_all();
    const char* dir = std::getenv("TOAD_RENDER_TRACE_DIR");
    for (PendingDump& d : pending_dumps_) {
        const auto* p = static_cast<const uint8_t*>(d.buffer.mapped);
        const size_t texels = size_t(d.width) * d.height;
        std::vector<uint8_t> rgba(texels * 4);
        if (d.kind == PendingDump::depth) {
            float lo = 1e30f, hi = -1e30f;
            for (size_t k = 0; k < texels; ++k) {
                float z;
                std::memcpy(&z, p + 4 * k, 4);
                lo = std::min(lo, z), hi = std::max(hi, z);
                const auto g = uint8_t(std::clamp(z, 0.0f, 1.0f) * 255.0f + 0.5f);
                rgba[4 * k] = rgba[4 * k + 1] = rgba[4 * k + 2] = g, rgba[4 * k + 3] = 255;
            }
            std::fprintf(stderr, "render dump: %s: depth from %g to %g\n", d.name.c_str(), double(lo), double(hi));
        } else if (d.kind == PendingDump::half) {
            float lo[4], hi[4];
            std::fill(lo, lo + 4, 1e30f), std::fill(hi, hi + 4, -1e30f);
            uint64_t nonzero = 0, nans = 0, infs = 0;
            for (size_t k = 0; k < texels; ++k) {
                bool any = false;
                for (int c = 0; c < 4; ++c) {
                    uint16_t hv;
                    std::memcpy(&hv, p + 8 * k + 2 * c, 2);
                    const float f = half_to_float(hv);
                    if (f != f) {
                        ++nans;
                        rgba[4 * k + c] = 255;
                        any = true;
                        continue;
                    }
                    if (f > 65504.0f || f < -65504.0f) ++infs;
                    lo[c] = std::min(lo[c], f), hi[c] = std::max(hi[c], f);
                    any = any || f != 0;
                    rgba[4 * k + c] = uint8_t(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f);
                }
                nonzero += any;
            }
            std::fprintf(stderr, "render dump: %s: r %g..%g g %g..%g b %g..%g a %g..%g, %llu of %llu texels not zero, "
                         "%llu NaN and %llu infinite values\n",
                         d.name.c_str(), double(lo[0]), double(hi[0]), double(lo[1]), double(hi[1]), double(lo[2]),
                         double(hi[2]), double(lo[3]), double(hi[3]), static_cast<unsigned long long>(nonzero),
                         static_cast<unsigned long long>(texels), static_cast<unsigned long long>(nans),
                         static_cast<unsigned long long>(infs));
        } else {
            std::memcpy(rgba.data(), p, rgba.size());
            uint8_t hi[4]{};
            uint64_t nonzero = 0;
            for (size_t k = 0; k < texels; ++k) {
                bool any = false;
                for (int c = 0; c < 4; ++c) hi[c] = std::max(hi[c], rgba[4 * k + c]), any = any || rgba[4 * k + c];
                nonzero += any;
            }
            std::fprintf(stderr, "render dump: %s: largest r %u g %u b %u a %u, %llu of %llu texels not zero\n",
                         d.name.c_str(), hi[0], hi[1], hi[2], hi[3], static_cast<unsigned long long>(nonzero),
                         static_cast<unsigned long long>(texels));
        }
        if (dir && *dir) {
            const std::string path = std::string(dir) + "/" + d.name + ".png";
            if (!write_png(path, rgba.data(), d.width, d.height))
                std::fprintf(stderr, "render dump: can't write %s\n", path.c_str());
        }
        d.buffer.destroy(gpu_);
    }
    pending_dumps_.clear();
}

}  // namespace nx::render::detail
