/* The vendored bcdec (third_party/bcdec), compiled once: BC4/BC5 in their precise mode, which also
   decodes the signed variants. */
#define BCDEC_BC4BC5_PRECISE
#define BCDEC_IMPLEMENTATION
#include "bcdec.h"

/* BC1-RGB keeps the three-color palette and uses opaque black for its fourth index. */
void qilin_bcdec_bc1_rgb(const void* block, void* output, int pitch) {
    bcdec__color_block(block, output, pitch, 0, 0xFF000000);
}
