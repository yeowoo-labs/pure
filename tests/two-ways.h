/* An input of tests/fuzz-run.c (a module and up to sixteen messages for it) run two ways that must agree: the module as
 * the environment has it loaded, and the same bytes loaded with the emitter's code (PURE_EMIT=1, core/module-emit.c:
 * every block machine code that calls the executor's steps). After each message the two apps have the same result,
 * fault and place, work counted and events taken, and, where the event passed, the same memory counted (an event that
 * fails is undone, and what it had counted by then is not held to: a batch of a loop's rounds appends its rounds' items
 * to one list before it finds another refusing one); at the end they show the same states and views, byte for byte.
 * Where they differ the process ends there. Included after cli/pure-run.c (its show), by tests/fuzz-run.c and
 * tests/two-ways.c. */

/* What pure-run shows of an app, kept (NULL: no memory). */
static char *shown(PureApp *app, size_t *size) {
    char *text = NULL;
    FILE *memory = open_memstream(&text, size), *out = stdout;
    if (!memory) return NULL;
    stdout = memory;
    show(app, NULL);
    stdout = out;
    return fclose(memory) ? (free(text), NULL) : text;
}

static void differ(const char *what, unsigned event, long long first, long long second) {
    fprintf(stderr, "fuzz-run: the two ways differ in %s at message %u: %lld as loaded, %lld emitted\n", what, event, first, second);
    abort();
}

/* The input under a work budget an event (0: PURE_WORK_DEFAULT) and 1 MiB of memory. *most (or NULL): the most work a
 * message of it counted, as loaded. */
static void two_ways(const uint8_t *data, size_t size, uint64_t budget, uint64_t *most) {
    uint32_t length;
    if (most) *most = 0;
    if (size < 4) return;
    memcpy(&length, data, 4);
    if (length > size - 4) return;
    unsigned char *bytes = malloc(length ? length : 1), *payloads[16];
    unsigned events = 0;
    if (!bytes) return;
    memcpy(bytes, data + 4, length);
    PureModule module = {0}, emitted = {0};
    char error[160];
    if (pure_module_load(bytes, length, &module, error, sizeof(error)) == PURE_OK) {
        /* The second way: the same bytes, the emitter's code (whatever the environment says of the tier). */
        char *jit = getenv("PURE_JIT") ? strdup(getenv("PURE_JIT")) : NULL;
        setenv("PURE_EMIT", "1", 1);
        unsetenv("PURE_JIT");
        bool second = pure_module_load(bytes, length, &emitted, error, sizeof(error)) == PURE_OK, two = second;
        unsetenv("PURE_EMIT");
        if (jit) setenv("PURE_JIT", jit, 1);
        free(jit);
        PureApp app, other;
        memset(&app, 0, sizeof(app));
        memset(&other, 0, sizeof(other));
        if (pure_app_start(&app, &module, (PureData){0}) == PURE_OK) {
            two = two && pure_app_start(&other, &emitted, (PureData){0}) == PURE_OK; /* (out of memory: one way alone) */
            pure_app_work(&app, budget);
            pure_app_memory(&app, 1 << 20);
            if (two) pure_app_work(&other, budget), pure_app_memory(&other, 1 << 20);
            const uint8_t *at = data + 4 + length, *end = data + size;
            while (events < 16 && end - at >= 3 && module.inputs) {
                uint32_t input = at[0] % module.inputs;
                size_t given = (size_t)at[1] | (size_t)at[2] << 8;
                at += 3;
                if (given > (size_t)(end - at)) given = (size_t)(end - at);
                if (!(payloads[events] = malloc(given ? given : 1))) break;
                memcpy(payloads[events], at, given);
                PureResult result = pure_app_message(&app, input, (PureSpan){payloads[events], given});
                if (most && app.work > *most) *most = app.work;
                if (two) {
                    PureResult again = pure_app_message(&other, input, (PureSpan){payloads[events], given});
                    if (result == PURE_ALLOCATION || again == PURE_ALLOCATION) two = false; /* (no memory: not an answer) */
                    else if (again != result) differ("a message's result", events, result, again);
                    else if (other.fault != app.fault) differ("a fault", events, app.fault, other.fault);
                    else if (other.fault_pc != app.fault_pc) differ("a fault's place", events, app.fault_pc, other.fault_pc);
                    else if (other.work != app.work) differ("the work counted", events, (long long)app.work, (long long)other.work);
                    else if (result == PURE_OK && other.grown != app.grown) differ("what the event added as stored", events, app.grown, other.grown);
                    else if (result == PURE_OK && other.spent != app.spent) differ("what the event added in all", events, app.spent, other.spent);
                    else if (other.events != app.events) differ("the events taken", events, (long long)app.events, (long long)other.events);
                    if (!two) pure_app_stop(&other);
                }
                at += given, ++events;
            }
            if (two) {
                size_t size_a = 0, size_b = 0;
                char *a = shown(&app, &size_a), *b = shown(&other, &size_b);
                if (a && b && (size_a != size_b || memcmp(a, b, size_a))) differ("the states and views shown", events, (long long)size_a, (long long)size_b);
                free(a), free(b);
                if (other.buffers_missed) abort();
                pure_app_stop(&other);
            } else
                show(&app, NULL);
            if (app.buffers_missed) abort(); /* a typed buffer's list let go holding items and not held as one */
            pure_app_stop(&app);
        }
        if (second) pure_module_release(&emitted);
        pure_module_release(&module);
    }
    while (events) free(payloads[--events]);
    free(bytes);
}
