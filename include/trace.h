#ifndef WB_TRACE_H
#define WB_TRACE_H
#include "collector.h"

#define TRACE_DEFAULT_BYTES (2U * 1024U * 1024U)
#define TRACE_DEFAULT_PAGES 16U

struct trace_ring {
    int fd, cpu, error;
    void *mapping;
    size_t mapping_size, data_offset, ring_size, max_fill;
    uint64_t reported_lost, read_lost;
    bool started, loss_read_format, loss_read_valid;
};

struct trace {
    struct trace_ring *rings;
    size_t ring_count, opened, started, page_size;
    unsigned ring_pages;
    unsigned char *data;
    size_t used, capacity;
    uint64_t dropped_records, kernel_lost, damaged_bytes, throttle, samples;
    uint64_t enabled_begin_ns, enabled_end_ns, disabled_begin_ns, disabled_end_ns;
    const char *profile;
    char format_file[PATH_MAX];
    bool system, prefix_only, topology_changed, stop_error;
    enum status availability;
    int error;
};

enum status trace_open(struct trace *, const char *profile, pid_t pid, bool system,
                       unsigned pages, size_t byte_limit, uint64_t total_budget);
int trace_start(struct trace *);
void trace_drain(struct trace *);
void trace_stop(struct trace *);
int trace_save(struct trace *, const char *dir);
void trace_close(struct trace *);

#endif
