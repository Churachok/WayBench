#ifndef WB_TRACE_H
#define WB_TRACE_H
#include "collector.h"

#define TRACE_LIMIT (2U * 1024U * 1024U)

struct trace {
    int fd;
    void *mapping;
    unsigned char *data;
    size_t mapping_size, data_offset, ring_size, used, capacity;
    uint64_t dropped_records, kernel_lost, damaged_bytes;
    const char *profile;
    char format_file[PATH_MAX];
    enum status availability;
    int error;
};

enum status trace_open(struct trace *, const char *profile, pid_t pid, size_t byte_limit);
int trace_start(struct trace *);
void trace_drain(struct trace *);
int trace_save(struct trace *, const char *dir);
void trace_close(struct trace *);

#endif
