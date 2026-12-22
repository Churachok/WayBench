#ifndef WB_BENCHMARK_H
#define WB_BENCHMARK_H

#include "collector.h"
#include <sys/resource.h>

struct point {
    uint64_t timestamp, scheduled, elapsed, collection, missed;
    struct rusage usage;
    bool usage_available;
    struct reading workload_rss, workload_pss, workload_uss, workload_cpu_ticks;
};

struct result_buffer {
    struct point *points;
    struct reading *values;
    size_t count, bytes;
};

struct identity {
    const char *run, *scenario;
    unsigned repetition;
};

int export_samples(const char *dir, struct identity id, const struct inventory *,
                   const struct options *, const struct result_buffer *);
int benchmark_run(const struct options *, struct inventory *);
const char *mode_name(enum mode);

#endif
