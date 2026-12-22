#ifndef WB_THERMAL_H
#define WB_THERMAL_H
#include "collector.h"

struct thermal_guard {
    struct reading highest;
    uint64_t checked_at, polls, readings, missing;
    const char *source;
};

bool thermal_check(struct thermal_guard *, const struct inventory *, uint64_t limit);
int thermal_wait(struct thermal_guard *, const struct inventory *, uint64_t limit, uint64_t deadline);

#endif
