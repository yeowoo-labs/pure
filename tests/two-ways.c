/* Inputs of tests/fuzz-run.c (a module and messages for it: build/fuzz-corpus/run has them) run two ways under every
 * work budget (tests/two-ways.h): as the environment has the module loaded and with the emitter's code. An input runs
 * once under the fuzzer's budget (100,000 instructions an event); then under each budget from 1 to one past the most
 * work a message of it counted (every budget up to 512; past that 512 of them, evenly), so each event is stopped at
 * each place it counts work, and both ways must stop there alike.
 *
 *   make build/two-ways && build/two-ways $(ls build/fuzz-corpus/run/[0-9]*.pmod)
 *                                             (the 83 seeds; PURE_JIT=0 PURE_BATCH=0: against the interpreter alone)
 * Prints how many inputs and runs it made; the process ends where the two ways differ. */
#define main pure_run_main
#include "../cli/pure-run.c"
#undef main
#include "two-ways.h"

int main(int argc, char **argv) {
    unsigned long long inputs = 0, runs = 0;
    if (!freopen("/dev/null", "w", stdout)) return 1;
    for (int i = 1; i < argc; ++i) {
        FILE *file = fopen(argv[i], "rb");
        if (!file) { fprintf(stderr, "two-ways: cannot read %s\n", argv[i]); return 1; }
        size_t room = 1 << 16, size = 0, got;
        unsigned char *data = malloc(room);
        while (data && (got = fread(data + size, 1, room - size, file)) > 0)
            if ((size += got) == room) {
                unsigned char *grown = realloc(data, room *= 2);
                if (!grown) free(data);
                data = grown;
            }
        fclose(file);
        if (!data) return 1;
        uint64_t most = 0;
        two_ways(data, size, 100000, &most);
        ++inputs, ++runs;
        uint64_t step = most + 1 > 512 ? (most + 1 + 511) / 512 : 1;
        for (uint64_t budget = 1; budget <= most + 1; budget += budget < 512 ? 1 : step, ++runs) two_ways(data, size, budget, NULL);
        free(data);
    }
    fprintf(stderr, "two-ways: %llu inputs, %llu runs, the two ways alike\n", inputs, runs);
    return 0;
}
