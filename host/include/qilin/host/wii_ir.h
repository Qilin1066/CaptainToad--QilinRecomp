// Wii Remote report 0x37, basic IR format: two dots packed into each five bytes.
// Shared with the SDL Wii driver patch and its packet tests.
#ifndef QILIN_HOST_WII_IR_H
#define QILIN_HOST_WII_IR_H

typedef struct QilinWiiIrDot {
    unsigned x, y;
    int visible;
} QilinWiiIrDot;

static inline void qilin_wii_ir_decode(const unsigned char* data, QilinWiiIrDot dots[4]) {
    unsigned pair;
    for (pair = 0; pair < 2; ++pair) {
        const unsigned char* p = data + pair * 5;
        QilinWiiIrDot* a = dots + pair * 2;
        QilinWiiIrDot* b = a + 1;
        a->x = p[0] | ((p[2] & 0x30u) << 4);
        a->y = p[1] | ((p[2] & 0xC0u) << 2);
        b->x = p[3] | ((p[2] & 0x03u) << 8);
        b->y = p[4] | ((p[2] & 0x0Cu) << 6);
        a->visible = a->y < 768;
        b->visible = b->y < 768;
    }
}
#endif
