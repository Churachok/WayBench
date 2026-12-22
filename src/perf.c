#include "collector.h"

#include <errno.h>
#include <linux/perf_event.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

int perf_open(uint32_t type, uint64_t config, pid_t pid, int cpu, bool disabled)
{
    struct perf_event_attr attr = {
        .size = sizeof(attr), .type = type, .config = config, .disabled = disabled,
        .exclude_kernel = pid >= 0, .exclude_hv = 1,
        .read_format = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING
    };
    return (int)syscall(SYS_perf_event_open, &attr, pid, cpu, -1, PERF_FLAG_FD_CLOEXEC);
}

static void perf_destroy(struct collector *c)
{
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
}

static void perf_init(struct collector *c)
{
    if (c->pid > 0 && !same_process(c->pid, c->aux)) {
        c->error = ESRCH;
        return;
    }
    c->fd = perf_open((uint32_t)c->range, c->config, c->pid, c->cpu, true);
    c->error = c->fd < 0 ? errno : 0;
    if (c->fd >= 0 && c->pid > 0 && !same_process(c->pid, c->aux)) {
        perf_destroy(c);
        c->error = ESRCH;
    }
}

static void perf_reset(struct collector *c)
{
    if (c->fd < 0) return;
    if (ioctl(c->fd, PERF_EVENT_IOC_DISABLE, 0) < 0 ||
        ioctl(c->fd, PERF_EVENT_IOC_RESET, 0) < 0 ||
        ioctl(c->fd, PERF_EVENT_IOC_ENABLE, 0) < 0) {
        c->error = errno;
        perf_destroy(c);
    }
}

static enum status perf_status(int error)
{
    if (error == EINVAL || error == ENOENT || error == E2BIG || error == ENXIO)
        return UNSUPPORTED;
    return status_errno(error, true);
}

static void perf_sample(struct collector *c, struct run_sample *s)
{
    struct reading *out = s->values + c->offset;
    uint64_t data[3];
    ssize_t n = c->fd < 0 ? -1 : read(c->fd, data, sizeof(data));
    if (n != (ssize_t)sizeof(data)) {
        enum status status = c->fd < 0 ? perf_status(c->error) : READ_ERROR;
        for (size_t i = 0; i < c->count; ++i) out[i] = (struct reading){0, status};
        return;
    }
    for (size_t i = 0; i < 3; ++i) out[i] = (struct reading){data[i], AVAILABLE};
    out[3] = (struct reading){0, TEMPORARILY_UNAVAILABLE};
    if (data[2]) {
        long double scaled = (long double)data[0] * data[1] / data[2];
        if (scaled < (long double)UINT64_MAX)
            out[3] = (struct reading){(uint64_t)scaled, AVAILABLE};
        else out[3].status = READ_ERROR;
    }
}

static void perf_probe(struct collector *c, struct run_sample *s)
{
    perf_init(c);
    perf_reset(c);
    perf_sample(c, s);
    c->availability = s->values[c->offset].status;
    if (c->availability == AVAILABLE)
        s->values[c->offset + 3].status = AVAILABLE;
    else if (c->error)
        snprintf(c->reason, sizeof(c->reason), "%s", strerror(c->error));
    perf_destroy(c);
}

const struct collector_ops perf_ops = {perf_probe, perf_init, perf_sample, perf_reset, perf_destroy};

void discover_perf(struct inventory *inv)
{
    static const struct { const char *name; uint64_t event; } hardware[] = {
        {"cpu_cycles", PERF_COUNT_HW_CPU_CYCLES},
        {"reference_cycles", PERF_COUNT_HW_REF_CPU_CYCLES},
        {"instructions", PERF_COUNT_HW_INSTRUCTIONS},
        {"cache_references", PERF_COUNT_HW_CACHE_REFERENCES},
        {"cache_misses", PERF_COUNT_HW_CACHE_MISSES},
        {"branch_instructions", PERF_COUNT_HW_BRANCH_INSTRUCTIONS},
        {"branch_misses", PERF_COUNT_HW_BRANCH_MISSES},
        {"stalled_frontend_cycles", PERF_COUNT_HW_STALLED_CYCLES_FRONTEND},
        {"stalled_backend_cycles", PERF_COUNT_HW_STALLED_CYCLES_BACKEND},
        {"bus_cycles", PERF_COUNT_HW_BUS_CYCLES}
    };
    for (size_t i = 0; i < ARRAY_LEN(hardware); ++i) {
        struct collector *c = source_add(inv, PERF, STANDARD, "perf_event_open",
                                        inv->compositor > 0 ? "compositor_main_thread" : "benchmark_worker",
                                        hardware[i].name);
        if (!c) return;
        c->range = PERF_TYPE_HARDWARE;
        c->config = hardware[i].event;
        c->pid = inv->compositor;
        c->aux = inv->compositor_start;
        field_add(inv, c, "raw", "raw_count", "count", 1);
        field_add(inv, c, "enabled", "time_enabled_ns", "ns", 1);
        field_add(inv, c, "running", "time_running_ns", "ns", 1);
        field_add(inv, c, "scaled", "scaled_count", "count", 1);
    }
}
