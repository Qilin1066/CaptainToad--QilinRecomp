// AES-128 and its modes (aes.hpp).
#include "aes.hpp"

#include <cstring>

// The processor's own AES instructions for the CTR mode, which gigabytes go through: on x86 found when the program runs
// (the kit is for any x86-64), on ARM64 where the build may use them (every Apple one).
#if defined(__x86_64__) || defined(_M_X64)
#define TOAD_AES_X86 1
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#define TOAD_AES_TARGET
#else
#include <cpuid.h>
#include <immintrin.h>
#define TOAD_AES_TARGET __attribute__((target("aes,sse4.1")))
#endif
#elif defined(__aarch64__) && defined(__ARM_FEATURE_AES)
#define TOAD_AES_ARM 1
#include <arm_neon.h>
#endif

namespace toad::crypto {

namespace {

constexpr uint8_t xtime(uint8_t a) { return static_cast<uint8_t>((a << 1) ^ ((a & 0x80) ? 0x1B : 0)); }

constexpr uint8_t gmul(uint8_t a, uint8_t b) {
    uint8_t p = 0;
    while (b) {
        if (b & 1) p ^= a;
        a = xtime(a);
        b >>= 1;
    }
    return p;
}

struct Tables {
    std::array<uint8_t, 256> sbox{};
    std::array<uint8_t, 256> inv{};
    std::array<std::array<uint32_t, 256>, 4> te{};
    std::array<std::array<uint32_t, 256>, 4> td{};
};

constexpr uint32_t rotr8(uint32_t v) { return (v >> 8) | (v << 24); }

constexpr Tables make_tables() {
    Tables t;
    // Powers of the generator 3 and their logarithms: x^-1 = 3^(255 - log x).
    std::array<uint8_t, 255> power{};
    std::array<uint8_t, 256> log{};
    uint8_t p = 1;
    for (int i = 0; i < 255; ++i) {
        power[static_cast<size_t>(i)] = p;
        log[p] = static_cast<uint8_t>(i);
        p = static_cast<uint8_t>(p ^ xtime(p));
    }
    for (int x = 0; x < 256; ++x) {
        // The multiplicative inverse in GF(2^8) (0 for 0), then the affine map.
        const uint8_t inverse = x == 0 ? 0 : power[(255 - log[static_cast<size_t>(x)]) % 255];
        uint8_t s = inverse;
        uint8_t r = inverse;
        for (int i = 0; i < 4; ++i) {
            r = static_cast<uint8_t>((r << 1) | (r >> 7));
            s ^= r;
        }
        s ^= 0x63;
        t.sbox[static_cast<size_t>(x)] = s;
        t.inv[s] = static_cast<uint8_t>(x);
    }
    for (int x = 0; x < 256; ++x) {
        const uint8_t s = t.sbox[static_cast<size_t>(x)];
        const uint32_t e = (uint32_t(gmul(s, 2)) << 24) | (uint32_t(s) << 16) | (uint32_t(s) << 8) | gmul(s, 3);
        const uint8_t i = t.inv[static_cast<size_t>(x)];
        const uint32_t d = (uint32_t(gmul(i, 14)) << 24) | (uint32_t(gmul(i, 9)) << 16) | (uint32_t(gmul(i, 13)) << 8) | gmul(i, 11);
        t.te[0][static_cast<size_t>(x)] = e;
        t.te[1][static_cast<size_t>(x)] = rotr8(e);
        t.te[2][static_cast<size_t>(x)] = rotr8(rotr8(e));
        t.te[3][static_cast<size_t>(x)] = rotr8(rotr8(rotr8(e)));
        t.td[0][static_cast<size_t>(x)] = d;
        t.td[1][static_cast<size_t>(x)] = rotr8(d);
        t.td[2][static_cast<size_t>(x)] = rotr8(rotr8(d));
        t.td[3][static_cast<size_t>(x)] = rotr8(rotr8(rotr8(d)));
    }
    return t;
}

constexpr Tables kT = make_tables();
static_assert(kT.sbox[0x00] == 0x63 && kT.sbox[0x53] == 0xED && kT.inv[0x63] == 0x00);

inline uint32_t load_be(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
inline void store_be(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v >> 24);
    p[1] = static_cast<uint8_t>(v >> 16);
    p[2] = static_cast<uint8_t>(v >> 8);
    p[3] = static_cast<uint8_t>(v);
}
inline uint32_t sub_word(uint32_t w) {
    return (uint32_t(kT.sbox[w >> 24]) << 24) | (uint32_t(kT.sbox[(w >> 16) & 0xFF]) << 16) |
           (uint32_t(kT.sbox[(w >> 8) & 0xFF]) << 8) | kT.sbox[w & 0xFF];
}
inline uint32_t inv_mix_column(uint32_t w) {
    return kT.td[0][kT.sbox[w >> 24]] ^ kT.td[1][kT.sbox[(w >> 16) & 0xFF]] ^ kT.td[2][kT.sbox[(w >> 8) & 0xFF]] ^
           kT.td[3][kT.sbox[w & 0xFF]];
}

}  // namespace

Aes128::Aes128(std::span<const uint8_t, 16> key) {
    for (size_t i = 0; i < 4; ++i) enc_[i] = load_be(key.data() + 4 * i);
    uint8_t rcon = 1;
    for (size_t i = 4; i < 44; ++i) {
        uint32_t w = enc_[i - 1];
        if (i % 4 == 0) {
            w = sub_word((w << 8) | (w >> 24)) ^ (uint32_t(rcon) << 24);
            rcon = xtime(rcon);
        }
        enc_[i] = enc_[i - 4] ^ w;
    }
    // The equivalent inverse cipher's schedule: rounds reversed, the inner
    // ones through InvMixColumns.
    for (size_t r = 0; r <= 10; ++r) {
        for (size_t c = 0; c < 4; ++c) {
            const uint32_t w = enc_[4 * (10 - r) + c];
            dec_[4 * r + c] = (r == 0 || r == 10) ? w : inv_mix_column(w);
        }
    }
}

void Aes128::encrypt(const uint8_t* in, uint8_t* out) const {
    const auto& te = kT.te;
    const uint32_t* rk = enc_.data();
    uint32_t s0 = load_be(in) ^ rk[0], s1 = load_be(in + 4) ^ rk[1], s2 = load_be(in + 8) ^ rk[2], s3 = load_be(in + 12) ^ rk[3];
    for (int round = 1; round < 10; ++round) {
        rk += 4;
        const uint32_t t0 = te[0][s0 >> 24] ^ te[1][(s1 >> 16) & 0xFF] ^ te[2][(s2 >> 8) & 0xFF] ^ te[3][s3 & 0xFF] ^ rk[0];
        const uint32_t t1 = te[0][s1 >> 24] ^ te[1][(s2 >> 16) & 0xFF] ^ te[2][(s3 >> 8) & 0xFF] ^ te[3][s0 & 0xFF] ^ rk[1];
        const uint32_t t2 = te[0][s2 >> 24] ^ te[1][(s3 >> 16) & 0xFF] ^ te[2][(s0 >> 8) & 0xFF] ^ te[3][s1 & 0xFF] ^ rk[2];
        const uint32_t t3 = te[0][s3 >> 24] ^ te[1][(s0 >> 16) & 0xFF] ^ te[2][(s1 >> 8) & 0xFF] ^ te[3][s2 & 0xFF] ^ rk[3];
        s0 = t0;
        s1 = t1;
        s2 = t2;
        s3 = t3;
    }
    rk += 4;
    const auto& sb = kT.sbox;
    auto last = [&](uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t k) {
        return ((uint32_t(sb[a >> 24]) << 24) | (uint32_t(sb[(b >> 16) & 0xFF]) << 16) | (uint32_t(sb[(c >> 8) & 0xFF]) << 8) |
                sb[d & 0xFF]) ^ k;
    };
    store_be(out, last(s0, s1, s2, s3, rk[0]));
    store_be(out + 4, last(s1, s2, s3, s0, rk[1]));
    store_be(out + 8, last(s2, s3, s0, s1, rk[2]));
    store_be(out + 12, last(s3, s0, s1, s2, rk[3]));
}

void Aes128::decrypt(const uint8_t* in, uint8_t* out) const {
    const auto& td = kT.td;
    const uint32_t* rk = dec_.data();
    uint32_t s0 = load_be(in) ^ rk[0], s1 = load_be(in + 4) ^ rk[1], s2 = load_be(in + 8) ^ rk[2], s3 = load_be(in + 12) ^ rk[3];
    for (int round = 1; round < 10; ++round) {
        rk += 4;
        const uint32_t t0 = td[0][s0 >> 24] ^ td[1][(s3 >> 16) & 0xFF] ^ td[2][(s2 >> 8) & 0xFF] ^ td[3][s1 & 0xFF] ^ rk[0];
        const uint32_t t1 = td[0][s1 >> 24] ^ td[1][(s0 >> 16) & 0xFF] ^ td[2][(s3 >> 8) & 0xFF] ^ td[3][s2 & 0xFF] ^ rk[1];
        const uint32_t t2 = td[0][s2 >> 24] ^ td[1][(s1 >> 16) & 0xFF] ^ td[2][(s0 >> 8) & 0xFF] ^ td[3][s3 & 0xFF] ^ rk[2];
        const uint32_t t3 = td[0][s3 >> 24] ^ td[1][(s2 >> 16) & 0xFF] ^ td[2][(s1 >> 8) & 0xFF] ^ td[3][s0 & 0xFF] ^ rk[3];
        s0 = t0;
        s1 = t1;
        s2 = t2;
        s3 = t3;
    }
    rk += 4;
    const auto& iv = kT.inv;
    auto last = [&](uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t k) {
        return ((uint32_t(iv[a >> 24]) << 24) | (uint32_t(iv[(b >> 16) & 0xFF]) << 16) | (uint32_t(iv[(c >> 8) & 0xFF]) << 8) |
                iv[d & 0xFF]) ^ k;
    };
    store_be(out, last(s0, s3, s2, s1, rk[0]));
    store_be(out + 4, last(s1, s0, s3, s2, rk[1]));
    store_be(out + 8, last(s2, s1, s0, s3, rk[2]));
    store_be(out + 12, last(s3, s2, s1, s0, rk[3]));
}

void Aes128::encrypt_ecb(std::span<uint8_t> data) const {
    for (size_t i = 0; i + 16 <= data.size(); i += 16) encrypt(data.data() + i, data.data() + i);
}
void Aes128::decrypt_ecb(std::span<uint8_t> data) const {
    for (size_t i = 0; i + 16 <= data.size(); i += 16) decrypt(data.data() + i, data.data() + i);
}

Block ctr_counter(std::span<const uint8_t, 8> upper, uint64_t offset) {
    Block counter{};
    std::memcpy(counter.data(), upper.data(), 8);
    const uint64_t index = offset >> 4;
    for (int i = 0; i < 8; ++i) counter[static_cast<size_t>(15 - i)] = static_cast<uint8_t>(index >> (8 * i));
    return counter;
}

namespace {

#if defined(TOAD_AES_X86)
bool has_aes() {
#if defined(_MSC_VER) && !defined(__clang__)
    int r[4] = {};
    __cpuid(r, 1);
    const auto c = static_cast<unsigned>(r[2]);
#else
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (!__get_cpuid(1, &a, &b, &c, &d)) return false;
#endif
    return (c >> 25 & 1) != 0 && (c >> 19 & 1) != 0;  // AES, SSE4.1
}

// The whole blocks at the front of `data`, eight at a time (each round's instruction takes a few cycles and a new one
// can start each cycle).
TOAD_AES_TARGET size_t ctr_blocks(const uint8_t* keys, Block& counter, std::span<uint8_t> data) {
    __m128i k[11];
    for (int i = 0; i < 11; ++i) k[i] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(keys + 16 * i));
    uint64_t hi = uint64_t(load_be(counter.data())) << 32 | load_be(counter.data() + 4);
    uint64_t lo = uint64_t(load_be(counter.data() + 8)) << 32 | load_be(counter.data() + 12);
    const __m128i swap = _mm_set_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
    size_t at = 0;
    while (data.size() - at >= 16) {
        const int n = data.size() - at >= 128 ? 8 : 1;
        __m128i b[8];
        for (int i = 0; i < n; ++i) {
            b[i] = _mm_xor_si128(_mm_shuffle_epi8(_mm_set_epi64x(static_cast<long long>(hi), static_cast<long long>(lo)), swap), k[0]);
            if (++lo == 0) ++hi;
        }
        for (int r = 1; r < 10; ++r)
            for (int i = 0; i < n; ++i) b[i] = _mm_aesenc_si128(b[i], k[r]);
        for (int i = 0; i < n; ++i) {
            auto* p = reinterpret_cast<__m128i*>(data.data() + at + 16 * static_cast<size_t>(i));
            _mm_storeu_si128(p, _mm_xor_si128(_mm_loadu_si128(p), _mm_aesenclast_si128(b[i], k[10])));
        }
        at += 16 * static_cast<size_t>(n);
    }
    store_be(counter.data(), static_cast<uint32_t>(hi >> 32));
    store_be(counter.data() + 4, static_cast<uint32_t>(hi));
    store_be(counter.data() + 8, static_cast<uint32_t>(lo >> 32));
    store_be(counter.data() + 12, static_cast<uint32_t>(lo));
    return at;
}
#elif defined(TOAD_AES_ARM)
constexpr bool has_aes() { return true; }

size_t ctr_blocks(const uint8_t* keys, Block& counter, std::span<uint8_t> data) {
    uint8x16_t k[11];
    for (int i = 0; i < 11; ++i) k[i] = vld1q_u8(keys + 16 * i);
    size_t at = 0;
    while (data.size() - at >= 16) {
        const int n = data.size() - at >= 64 ? 4 : 1;
        uint8x16_t b[4];
        for (int i = 0; i < n; ++i) {
            b[i] = vld1q_u8(counter.data());
            for (int j = 15; j >= 0; --j)
                if (++counter[static_cast<size_t>(j)] != 0) break;
        }
        for (int r = 0; r < 9; ++r)
            for (int i = 0; i < n; ++i) b[i] = vaesmcq_u8(vaeseq_u8(b[i], k[r]));
        for (int i = 0; i < n; ++i) {
            uint8_t* p = data.data() + at + 16 * static_cast<size_t>(i);
            vst1q_u8(p, veorq_u8(vld1q_u8(p), veorq_u8(vaeseq_u8(b[i], k[9]), k[10])));
        }
        at += 16 * static_cast<size_t>(n);
    }
    return at;
}
#endif

}  // namespace

void Aes128::round_keys(std::span<uint8_t, 176> out) const {
    for (size_t i = 0; i < enc_.size(); ++i) store_be(out.data() + 4 * i, enc_[i]);
}

void ctr_crypt(const Aes128& aes, Block counter, std::span<uint8_t> data) {
#if defined(TOAD_AES_X86) || defined(TOAD_AES_ARM)
    static const bool own = has_aes();
    if (own) {
        std::array<uint8_t, 176> keys;
        aes.round_keys(keys);
        data = data.subspan(ctr_blocks(keys.data(), counter, data));
    }
#endif
    ctr_crypt_tables(aes, counter, data);
}

void ctr_crypt_tables(const Aes128& aes, Block counter, std::span<uint8_t> data) {
    Block pad{};
    for (size_t at = 0; at < data.size(); at += 16) {
        aes.encrypt(counter.data(), pad.data());
        const size_t n = data.size() - at < 16 ? data.size() - at : 16;
        for (size_t i = 0; i < n; ++i) data[at + i] ^= pad[i];
        for (int i = 15; i >= 0; --i)
            if (++counter[static_cast<size_t>(i)] != 0) break;
    }
}

namespace {

// Multiplies the tweak by x in GF(2^128), byte 0 the lowest.
void mul_x(Block& t) {
    uint8_t carry = 0;
    for (auto& b : t) {
        const uint8_t next = static_cast<uint8_t>(b >> 7);
        b = static_cast<uint8_t>((b << 1) | carry);
        carry = next;
    }
    if (carry) t[0] ^= 0x87;
}

template <bool kDecrypt>
void xts(std::span<const uint8_t, 32> key, std::span<uint8_t> data, uint64_t first_sector, size_t sector_size) {
    const Aes128 data_key(key.first<16>());
    const Aes128 tweak_key(key.last<16>());
    const size_t sectors = data.size() / sector_size;
    for (size_t s = 0; s < sectors; ++s) {
        Block tweak{};
        const uint64_t number = first_sector + s;
        for (int i = 0; i < 8; ++i) tweak[static_cast<size_t>(15 - i)] = static_cast<uint8_t>(number >> (8 * i));
        tweak_key.encrypt(tweak.data(), tweak.data());
        uint8_t* sector = data.data() + s * sector_size;
        for (size_t at = 0; at + 16 <= sector_size; at += 16) {
            uint8_t* b = sector + at;
            for (size_t i = 0; i < 16; ++i) b[i] ^= tweak[i];
            if constexpr (kDecrypt)
                data_key.decrypt(b, b);
            else
                data_key.encrypt(b, b);
            for (size_t i = 0; i < 16; ++i) b[i] ^= tweak[i];
            mul_x(tweak);
        }
    }
}

}  // namespace

void xts_decrypt(std::span<const uint8_t, 32> key, std::span<uint8_t> data, uint64_t first_sector, size_t sector_size) {
    xts<true>(key, data, first_sector, sector_size);
}
void xts_encrypt(std::span<const uint8_t, 32> key, std::span<uint8_t> data, uint64_t first_sector, size_t sector_size) {
    xts<false>(key, data, first_sector, sector_size);
}

}  // namespace toad::crypto
