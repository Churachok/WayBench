#include "thermal.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>

bool thermal_check(struct thermal_guard *state, const struct inventory *inv, uint64_t limit)
{
    if (!limit) return true;
    uint64_t now = monotonic_ns();
    if (state->checked_at && now - state->checked_at < NS_PER_SEC) return true;
    state->checked_at = now;
    ++state->polls;
    bool present = false, acceptable = true;
    for (size_t i = 0; i < inv->count; ++i) {
        const struct collector *c = &inv->sources[i];
        if (c->parser != NUMERIC || !c->count || strcmp(c->fields[0].unit, "mC")) continue;
        char text[256];
        int64_t value;
        if (read_at_text(AT_FDCWD, c->path, text, sizeof(text)) < 0 || !parse_i64(text, &value) ||
            value < -100000 || value > 250000) {
            ++state->missing;
            continue;
        }
        ++state->readings;
        present = true;
        if (!state->source || value > (int64_t)state->highest.value) {
            state->highest = (struct reading){(uint64_t)value, AVAILABLE};
            state->source = c->path;
        }
        if (value >= (int64_t)limit) acceptable = false;
    }
    return present && acceptable;
}

int thermal_wait(struct thermal_guard *state, const struct inventory *inv, uint64_t limit,
                 uint64_t deadline)
{
    if (!limit) return wait_until(deadline);
    while (!stopped) {
        if (!thermal_check(state, inv, limit)) return ECANCELED;
        uint64_t now = monotonic_ns();
        if (now >= deadline) return 0;
        uint64_t wake = state->checked_at + NS_PER_SEC;
        int result = wait_until(wake < deadline ? wake : deadline);
        if (result) return result;
    }
    return EINTR;
}
