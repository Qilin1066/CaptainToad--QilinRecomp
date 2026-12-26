#pragma once
// AES-128 (FIPS-197) and the three modes Switch containers use: ECB for
// keys, CTR for NCA sections, and XTS with Nintendo's big-endian sector
// tweak for NCA headers. Table-driven, written from the standard; the
// tables are computed at compile time from the field arithmetic.
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace toad::crypto {

using Key128 = std::array<uint8_t, 16>;
using Block = std::array<uint8_t, 16>;

class Aes128 {
public:
    explicit Aes128(std::span<const uint8_t, 16> key);
    void encrypt(const uint8_t* in, uint8_t* out) const;
    void decrypt(const uint8_t* in, uint8_t* out) const;
    // ECB over whole blocks (data.size() a multiple of 16), in place.
    void encrypt_ecb(std::span<uint8_t> data) const;
    void decrypt_ecb(std::span<uint8_t> data) const;
    // The eleven round keys as bytes, for the processor's own instructions.
    void round_keys(std::span<uint8_t, 176> out) const;

private:
    std::array<uint32_t, 44> enc_{};
    std::array<uint32_t, 44> dec_{};
};

// The counter for a byte offset in an NCA section: the upper 8 bytes, then
// offset / 16 big-endian (offset a multiple of 16).
Block ctr_counter(std::span<const uint8_t, 8> upper, uint64_t offset);
// AES-CTR in place from `counter` (a 128-bit big-endian number that goes up
// by one each block). data.size() need not be a multiple of 16.
void ctr_crypt(const Aes128& aes, Block counter, std::span<uint8_t> data);
// The same by tables alone: what ctr_crypt does on a processor without AES instructions (and the test's comparison).
void ctr_crypt_tables(const Aes128& aes, Block counter, std::span<uint8_t> data);

// AES-128-XTS with the sector number as a big-endian tweak, in place, over
// whole sectors from `first_sector` (key: data key, then tweak key).
void xts_decrypt(std::span<const uint8_t, 32> key, std::span<uint8_t> data, uint64_t first_sector, size_t sector_size = 0x200);
void xts_encrypt(std::span<const uint8_t, 32> key, std::span<uint8_t> data, uint64_t first_sector, size_t sector_size = 0x200);

}  // namespace toad::crypto
