#include "collector.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/perf_event.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Снимок корневых потоков ограничен до открытия событий. */
#define MAX_PERF_ROOTS 4096

struct perf_state {
    struct perf_root *roots;
    int *fds;
    size_t count, attached;
    bool unstable;
};

static int compare_tid(const void *a, const void *b)
{
    pid_t left = ((const struct perf_root *)a)->tid;
    pid_t right = ((const struct perf_root *)b)->tid;
    return (left > right) - (left < right);
}

static bool task_start(int dir, const char *name, uint64_t *start)
{
    char path[80], text[4096];
    uint64_t fields[50] = {0};
    if (!join_path(path, sizeof(path), name, "stat") ||
        read_at_text(dir, path, text, sizeof(text)) < 0) return false;
    if (!parse_proc_stat(text, fields)) { errno = EIO; return false; }
    *start = fields[18];
    return true;
}

struct perf_root *perf_tasks(pid_t pid, size_t *count)
{
    char path[80];
    snprintf(path, sizeof(path), "/proc/%jd/task", (intmax_t)pid);
    DIR *dir = opendir(path);
    if (!dir) return NULL;
    struct perf_root *roots = NULL;
    size_t capacity = 0;
    int error = 0;
    *count = 0;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) { error = errno; break; }
        uint64_t tid, start;
        if (!parse_u64(entry->d_name, &tid) || tid > INT_MAX || !tid) continue;
        if (!task_start(dirfd(dir), entry->d_name, &start)) {
            error = errno;
            break;
        }
        if (*count == MAX_PERF_ROOTS) { error = E2BIG; break; }
        void *next = grow_array(roots, &capacity, sizeof(*roots), *count + 1);
        if (!next) { error = ENOMEM; break; }
        roots = next;
        roots[(*count)++] = (struct perf_root){(pid_t)tid, start};
    }
    closedir(dir);
    if (error || !roots || !*count) {
        free(roots);
        errno = error ? error : ESRCH;
        return NULL;
    }
    qsort(roots, *count, sizeof(*roots), compare_tid);
    return roots;
}

static int open_counter(uint32_t type, uint64_t config, pid_t pid, int cpu,
                        bool disabled, bool inherit_threads)
{
    struct perf_event_attr attr = {
        .size = sizeof(attr), .type = type, .config = config, .disabled = disabled,
        .exclude_kernel = pid >= 0, .exclude_hv = 1,
        .inherit = inherit_threads, .inherit_thread = inherit_threads,
        .inherit_stat = inherit_threads,
        .read_format = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING
    };
    return (int)syscall(SYS_perf_event_open, &attr, pid, cpu, -1, PERF_FLAG_FD_CLOEXEC);
}

int perf_open(uint32_t type, uint64_t config, pid_t pid, int cpu, bool disabled)
{
    return open_counter(type, config, pid, cpu, disabled, false);
}

bool perf_scale(uint64_t raw, uint64_t enabled, uint64_t running, uint64_t *result)
{
    if (!running || running > enabled) return false;
    if (enabled == running) { *result = raw; return true; }
#if defined(__SIZEOF_INT128__)
    __uint128_t scaled = (__uint128_t)raw * enabled / running;
    if (scaled > UINT64_MAX) return false;
    *result = (uint64_t)scaled;
#else
    long double scaled = (long double)raw * enabled / running;
    if (scaled >= 0x1p64L) return false;
    *result = (uint64_t)scaled;
#endif
    return true;
}

static void perf_destroy(struct collector *c)
{
    struct perf_state *state = c->state;
    if (!state) return;
    if (state->fds)
        for (size_t i = 0; i < state->count; ++i)
            if (state->fds[i] >= 0) close(state->fds[i]);
    free(state->fds);
    free(state->roots);
    free(state);
    c->state = NULL;
}

static bool same_census(const struct perf_state *state, pid_t pid)
{
    size_t count;
    struct perf_root *now = perf_tasks(pid, &count);
    bool same = now && count == state->count;
    for (size_t i = 0; same && i < count; ++i)
        same = now[i].tid == state->roots[i].tid && now[i].start == state->roots[i].start;
    free(now);
    return same;
}

static void perf_init(struct collector *c)
{
    c->error = 0;
    struct perf_state *state = calloc(1, sizeof(*state));
    if (!state) { c->error = ENOMEM; return; }
    c->state = state;
    if (c->pid > 0) {
        if (!same_process(c->pid, c->aux)) { c->error = ESRCH; return; }
        state->roots = perf_tasks(c->pid, &state->count);
    } else {
        state->roots = calloc(1, sizeof(*state->roots));
        state->count = state->roots ? 1 : 0;
    }
    if (!state->roots) { c->error = errno; return; }
    state->fds = malloc(state->count * sizeof(*state->fds));
    if (!state->fds) { c->error = ENOMEM; return; }
    for (size_t i = 0; i < state->count; ++i) state->fds[i] = -1;
    for (size_t i = 0; i < state->count; ++i) {
        state->fds[i] = open_counter((uint32_t)c->range, c->config, state->roots[i].tid,
                                     c->cpu, true, c->pid > 0);
        if (state->fds[i] >= 0) ++state->attached;
        else if (!c->error) c->error = errno;
    }
    if (c->pid > 0)
        state->unstable = !same_process(c->pid, c->aux) || !same_census(state, c->pid);
}

static void perf_reset(struct collector *c)
{
    struct perf_state *state = c->state;
    if (!state || !state->fds || state->unstable || c->error) return;
    for (size_t i = 0; i < state->count; ++i) {
        if (ioctl(state->fds[i], PERF_EVENT_IOC_RESET, 0) < 0 ||
            ioctl(state->fds[i], PERF_EVENT_IOC_ENABLE, 0) < 0) {
            c->error = errno;
            return;
        }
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
    struct perf_state *state = c->state;
    enum status status = c->error ? perf_status(c->error) :
                         state && state->unstable ? TEMPORARILY_UNAVAILABLE : READ_ERROR;
    for (size_t i = 0; i < c->count; ++i) out[i] = (struct reading){0, status};
    if (state && state->roots) {
        out[4] = (struct reading){state->count, AVAILABLE};
        out[5] = (struct reading){state->attached, AVAILABLE};
    }
    if (!state || !state->fds || c->error || state->unstable) return;
    uint64_t totals[4] = {0};
    enum status scaled_status = AVAILABLE;
    for (size_t i = 0; i < state->count; ++i) {
        uint64_t data[3], scaled;
        if (read(state->fds[i], data, sizeof(data)) != (ssize_t)sizeof(data)) return;
        for (size_t j = 0; j < ARRAY_LEN(data); ++j) {
            if (data[j] > UINT64_MAX - totals[j]) return;
            totals[j] += data[j];
        }
        if (!data[2]) {
            if (data[1] && scaled_status == AVAILABLE) scaled_status = TEMPORARILY_UNAVAILABLE;
        } else if (!perf_scale(data[0], data[1], data[2], &scaled) || scaled > UINT64_MAX - totals[3])
            scaled_status = READ_ERROR;
        else totals[3] += scaled;
    }
    if (!totals[2]) {
        for (size_t i = 0; i < 4; ++i) out[i].status = TEMPORARILY_UNAVAILABLE;
        out[1] = (struct reading){totals[1], AVAILABLE};
        out[2] = (struct reading){0, AVAILABLE};
        return;
    }
    for (size_t i = 0; i < 3; ++i) out[i] = (struct reading){totals[i], AVAILABLE};
    out[3] = (struct reading){totals[3], scaled_status};
}

static void perf_probe(struct collector *c, struct run_sample *s)
{
    perf_init(c);
    struct perf_state *state = c->state;
    c->availability = c->error ? perf_status(c->error) :
                      state && state->unstable ? TEMPORARILY_UNAVAILABLE : AVAILABLE;
    for (size_t i = 0; i < c->count; ++i)
        s->values[c->offset + i].status = c->availability;
    if (c->error)
        snprintf(c->reason, sizeof(c->reason), "%s", strerror(c->error));
    else if (c->availability != AVAILABLE)
        snprintf(c->reason, sizeof(c->reason), "Набор потоков изменился во время подключения счётчика");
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
                                        inv->compositor > 0 ? "compositor_threads" : "benchmark_worker",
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
        field_add(inv, c, "roots", "threads_at_attach", "count", 1);
        field_add(inv, c, "attached", "threads_attached", "count", 1);
    }
}
