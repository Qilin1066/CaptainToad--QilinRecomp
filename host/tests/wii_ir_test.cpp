#include "qilin/host/wii_ir.h"
#include <cstdio>

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* what) {
        std::printf("%s %s\n", ok ? "ok" : "FAIL", what);
        if (!ok) ++failures;
    };
    const unsigned char packet[] = {0x34, 0x56, 0x9a, 0x78, 0x9a, 0xff, 0xff, 0xff, 0xff, 0xff};
    QilinWiiIrDot dots[4];
    qilin_wii_ir_decode(packet, dots);
    check(dots[0].visible && dots[0].x == 308 && dots[0].y == 598, "first dot keeps its high X and Y bits");
    check(dots[1].visible && dots[1].x == 632 && dots[1].y == 666, "second dot uses the other packed high bits");
    check(!dots[2].visible && !dots[3].visible, "missing sensor-bar dots are invisible");
    const unsigned char edge[] = {0xff, 0xff, 0xb0, 0, 0, 0, 0, 0, 0, 0};
    qilin_wii_ir_decode(edge, dots);
    check(dots[0].visible && dots[0].x == 1023 && dots[0].y == 767, "the camera's last pixel is valid");
    check(dots[1].visible && dots[1].x == 0 && dots[1].y == 0, "the camera's first pixel is valid");
    return failures ? 1 : 0;
}
