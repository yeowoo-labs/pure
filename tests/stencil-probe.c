/* The emitter's stencils as its own C fills them (core/module-stencil.h's stencil_put), for tools/stencils.py to hold to
 * the compiler (make stencils-verify). Each line of its input is
 *
 *     STENCIL  N  N registers (a role's each)  M  M constants
 *
 * and each line of its output that stencil's words, filled, in hexadecimal. */
#include "module-stencil.h"
#include <inttypes.h>
#include <stdio.h>

int main(void) {
    unsigned stencil, count;
    while (scanf("%u %u", &stencil, &count) == 2) {
        uint8_t registers[8] = {0};
        int64_t constants[4] = {0};
        uint32_t words[64];
        if (stencil >= STENCIL_COUNT || count > 8) return 1;
        for (unsigned k = 0; k < count; ++k) {
            unsigned r;
            if (scanf("%u", &r) != 1 || r > 30) return 1;
            registers[k] = (uint8_t)r;
        }
        if (scanf("%u", &count) != 1 || count != stencils[stencil].consts || count > 4) return 1;
        for (unsigned k = 0; k < count; ++k)
            if (scanf("%" SCNd64, &constants[k]) != 1 || !stencil_takes(&stencils[stencil], k, constants[k])) return 1;
        unsigned made = stencil_put(words, stencil, registers, constants);
        for (unsigned w = 0; w < made; ++w) printf("%s%08" PRIx32, w ? " " : "", words[w]);
        putchar('\n');
    }
    return 0;
}
