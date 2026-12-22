#ifndef WB_BENCHMARK_H
#define WB_BENCHMARK_H

#include "collector.h"
#include <sys/resource.h>

enum resource_field {
    RES_USER, RES_SYSTEM, RES_RSS, RES_PSS, RES_USS, RES_VSS, RES_PEAK, RES_THREADS, RES_FDS,
    RES_READ, RES_WRITE, RES_VOLUNTARY, RES_INVOLUNTARY, RES_MINOR, RES_MAJOR, RES_COUNT
};

struct process_frame {
    uint64_t cpu_timestamp;
    struct reading readings[RES_COUNT];
};

struct source_time {
    uint64_t begin_ns, end_ns;
};

struct point {
    uint64_t timestamp, scheduled, elapsed, collection, missed, usage_timestamp;
    struct rusage usage;
    bool usage_available;
    struct reading benchmark_fds;
    struct process_frame parent, workload;
};

struct result_buffer {
    struct point *points;
    struct reading *values;
    struct source_time *times;
    size_t count, bytes;
};

void process_frame_read(int dir, pid_t pid, bool heavy, struct process_frame *out);
json_object *rusage_json(const struct rusage *usage);
uint64_t timeval_ns(struct timeval t);
uint64_t effective_limit(uint64_t requested, uint64_t inherited);
uint64_t worker_budget(const struct options *, bool graphics);

struct identity {
    const char *run, *scenario;
    unsigned repetition;
};

int export_samples(const char *dir, struct identity id, const struct inventory *,
                   const struct options *, const struct result_buffer *);
int benchmark_run(const struct options *, struct inventory *);
const char *mode_name(enum mode);

#endif
