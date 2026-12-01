/* Coverage fuzzing of events on a loaded module: an input is a module and up to sixteen messages for it,
 *
 *   [module's length, 4 bytes] [module] { [input, 1 byte] [payload's length, 2 bytes] [payload] }
 *
 * (lengths little-endian; an input's number is taken modulo the module's inputs). The module is loaded; an app
 * starts on it without a store, a small work budget (100,000 instructions an event) and memory budget (1 MiB); each
 * message is delivered, whatever comes of the one before; then every state and view is shown as pure-run shows
 * them (its own code, its output thrown away). A message may fail; nothing may crash, read outside what it was
 * given or leak, and no typed buffer's list may end an event not held as one (the app's buffers_missed). The module
 * and each payload are copied into blocks of their exact sizes, so a read past either's end is seen, and they are
 * aligned as a host's buffers are.
 *
 * Each input runs two ways, and the two must agree (tests/two-ways.h): as the environment has the module loaded, and
 * with the emitter's code.
 *
 *   make fuzz && sh tests/fuzz.sh run MINUTES       (PURE_JIT=0 PURE_BATCH=0 for the interpreter alone as the first way) */
#define main pure_run_main
#include "../cli/pure-run.c"
#undef main
#include "two-ways.h"

int LLVMFuzzerInitialize(int *argc, char ***argv) {
    (void)argc, (void)argv;
    return freopen("/dev/null", "w", stdout) ? 0 : 1;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    two_ways(data, size, 100000, NULL);
    return 0;
}
