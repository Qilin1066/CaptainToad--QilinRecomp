#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace qilin::rt {

// Bounded formatting for a crash handler. The caller supplies static text or already initialized data.
class FaultText {
public:
    void append(std::string_view text) {
        for (char ch : text) {
            if (size_ == sizeof bytes_) break;
            bytes_[size_++] = ch;
        }
    }

    void hex(uint64_t value, unsigned digits = 1) {
        constexpr char hex_digits[] = "0123456789abcdef";
        char reversed[16];
        unsigned n = 0;
        do {
            reversed[n++] = hex_digits[value & 0xfu];
            value >>= 4;
        } while (n < sizeof reversed && (value || n < digits));
        while (n > 0 && size_ < sizeof bytes_) bytes_[size_++] = reversed[--n];
    }

    std::string_view view() const { return {bytes_, size_}; }

private:
    char bytes_[2048];
    size_t size_ = 0;
};

#if !defined(_WIN32)
// Write using POSIX system calls from a fault handler. If present, the log path must have process lifetime.
void write_fault_text(std::string_view text, const char* log_path = nullptr);
const char* fault_signal_name(int signal);
#endif

}  // namespace qilin::rt
