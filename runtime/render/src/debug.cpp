// TOAD_RENDER_DUMP=<id>@<present>,...: a texture's level 0, layer 0 at a present, as a PNG in TOAD_RENDER_TRACE_DIR
// (render_<id>_<present>.png), and its channels' largest values in the log. Colour textures go through a blit to
// RGBA8 (float formats clamp to 0..1); 32-bit float depth is written as grey.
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

}  // namespace

void Replayer::record_dumps(uint64_t present) {
    for (const DumpRequest& r : dumps_) {
        if (r.present != present) continue;
        Texture* t = use(r.id);
        if (!t || !t->gpu) {
            std::fprintf(stderr, "render dump: texture %llx at present %llu: no such texture (or no image)\n",
                         static_cast<unsigned long long>(r.id), static_cast<unsigned long long>(present));
            continue;
        }
        GpuImage& src = t->gpu;
        std::fprintf(stderr, "render dump: texture %llx at present %llu: nvn format %#x vk %d %ux%u levels %u layers %u "
                     "samples %u drawn %d\n",
                     static_cast<unsigned long long>(r.id), static_cast<unsigned long long>(present),
                     t->desc.nvn_format, int(src.format), src.width, src.height, src.levels, src.layers,
                     uint32_t(src.samples), int(t->drawn));
        if (src.samples != VK_SAMPLE_COUNT_1_BIT) {
            std::fprintf(stderr, "render dump: multisampled: not dumped\n");
            continue;
        }
        const uint32_t w = src.width, h = src.height;
        PendingDump d{r.id, present, w, h, false, {}};
        const VkCommandBuffer cmd = cur_->cmd;
        if (src.aspect & VK_IMAGE_ASPECT_DEPTH_BIT) {
            if (src.format != VK_FORMAT_D32_SFLOAT && src.format != VK_FORMAT_D32_SFLOAT_S8_UINT) {
                std::fprintf(stderr, "render dump: depth format %d: not dumped\n", int(src.format));
                continue;
            }
            d.depth = true;
            d.buffer = Buffer::host_visible(gpu_, VkDeviceSize{w} * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
            barrier(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
            region.imageExtent = {w, h, 1};
            vkCmdCopyImageToBuffer(cmd, src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.buffer.buffer, 1, &region);
        } else {
            const bool blit = optimal_features(gpu_, src.format) & VK_FORMAT_FEATURE_BLIT_SRC_BIT;
            const bool integer = src.format == t->format.vk && t->format.numeric != Numeric::float_;
            if (!blit || integer) {
                std::fprintf(stderr, "render dump: format %d can't be blitted to RGBA8: not dumped\n", int(src.format));
                continue;
            }
            GpuImage tmp =
                make_image(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, Dim::D2, w, h, 1, 1, 1, false);
            if (!tmp) continue;
            barrier(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            barrier(tmp, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkImageBlit b{};
            b.srcSubresource = b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            b.srcOffsets[1] = b.dstOffsets[1] = {int32_t(w), int32_t(h), 1};
            vkCmdBlitImage(cmd, src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, tmp.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
            barrier(tmp, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            d.buffer = Buffer::host_visible(gpu_, VkDeviceSize{w} * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {w, h, 1};
            vkCmdCopyImageToBuffer(cmd, tmp.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.buffer.buffer, 1, &region);
            retire(tmp);
        }
        pending_dumps_.push_back(std::move(d));
    }
}

void Replayer::write_dumps() {
    wait_all();
    const char* dir = std::getenv("TOAD_RENDER_TRACE_DIR");
    for (PendingDump& d : pending_dumps_) {
        const auto* p = static_cast<const uint8_t*>(d.buffer.mapped);
        std::vector<uint8_t> rgba(size_t(d.width) * d.height * 4);
        if (d.depth) {
            float lo = 1e30f, hi = -1e30f;
            for (size_t k = 0; k < size_t(d.width) * d.height; ++k) {
                float z;
                std::memcpy(&z, p + 4 * k, 4);
                lo = std::min(lo, z), hi = std::max(hi, z);
                const auto g = uint8_t(std::clamp(z, 0.0f, 1.0f) * 255.0f + 0.5f);
                rgba[4 * k] = rgba[4 * k + 1] = rgba[4 * k + 2] = g, rgba[4 * k + 3] = 255;
            }
            std::fprintf(stderr, "render dump: texture %llx at present %llu: depth from %g to %g\n",
                         static_cast<unsigned long long>(d.id), static_cast<unsigned long long>(d.present),
                         double(lo), double(hi));
        } else {
            std::memcpy(rgba.data(), p, rgba.size());
            uint8_t hi[4]{};
            uint64_t nonzero = 0;
            for (size_t k = 0; k < size_t(d.width) * d.height; ++k) {
                bool any = false;
                for (int c = 0; c < 4; ++c) hi[c] = std::max(hi[c], rgba[4 * k + c]), any = any || rgba[4 * k + c];
                nonzero += any;
            }
            std::fprintf(stderr, "render dump: texture %llx at present %llu: largest r %u g %u b %u a %u, %llu of %llu "
                         "texels not zero\n",
                         static_cast<unsigned long long>(d.id), static_cast<unsigned long long>(d.present), hi[0],
                         hi[1], hi[2], hi[3], static_cast<unsigned long long>(nonzero),
                         static_cast<unsigned long long>(uint64_t(d.width) * d.height));
        }
        if (dir && *dir) {
            char name[96];
            std::snprintf(name, sizeof name, "/render_%llx_%llu.png", static_cast<unsigned long long>(d.id),
                          static_cast<unsigned long long>(d.present));
            if (!write_png(std::string(dir) + name, rgba.data(), d.width, d.height))
                std::fprintf(stderr, "render dump: can't write %s%s\n", dir, name);
        }
        d.buffer.destroy(gpu_);
    }
    pending_dumps_.clear();
}

}  // namespace nx::render::detail
