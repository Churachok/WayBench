#include "trace.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/perf_event.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int tracepoint(const char *event, char format[PATH_MAX], uint64_t *id)
{
    static const char *const roots[] = {"/sys/kernel/tracing/events", "/sys/kernel/debug/tracing/events"};
    int error = ENOENT;
    for (size_t i = 0; i < ARRAY_LEN(roots); ++i) {
        char base[PATH_MAX], path[PATH_MAX], value[64];
        if (!append_path(base, roots[i], event) || !append_path(path, base, "id")) continue;
        if (read_at_text(AT_FDCWD, path, value, sizeof(value)) >= 0) {
            if (!parse_u64(value, id) || !append_path(format, base, "format")) return EINVAL;
            return 0;
        }
        if (errno != ENOENT || error == ENOENT) error = errno;
    }
    return error;
}

enum status trace_open(struct trace *t, const char *profile, pid_t pid, size_t byte_limit)
{
    *t = (struct trace){.fd = -1, .profile = profile, .availability = UNSUPPORTED};
    uint64_t id = 0;
    bool cpu = !strcmp(profile, "cpu");
    if (!cpu) {
        const char *event = !strcmp(profile, "scheduler") ? "sched/sched_switch" : "drm/drm_vblank_event";
        t->error = tracepoint(event, t->format_file, &id);
        if (t->error) goto failure;
    }
    struct perf_event_attr attr = {
        .size = sizeof(attr), .type = cpu ? PERF_TYPE_SOFTWARE : PERF_TYPE_TRACEPOINT,
        .config = cpu ? PERF_COUNT_SW_CPU_CLOCK : id,
        .sample_type = PERF_SAMPLE_TID | PERF_SAMPLE_TIME | PERF_SAMPLE_CPU |
                       (cpu ? PERF_SAMPLE_IP : PERF_SAMPLE_RAW),
        .sample_period = cpu ? 10000000 : 1, .disabled = 1, .exclude_kernel = cpu,
        .exclude_hv = cpu, .use_clockid = 1, .clockid = CLOCK_MONOTONIC
    };
    t->fd = (int)syscall(SYS_perf_event_open, &attr, pid, -1, -1, PERF_FLAG_FD_CLOEXEC);
    if (t->fd < 0) { t->error = errno; goto failure; }
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    if (!page || page > SIZE_MAX / 17) { t->error = EINVAL; goto failure; }
    t->mapping_size = 17 * page;
    t->mapping = mmap(NULL, t->mapping_size, PROT_READ | PROT_WRITE, MAP_SHARED, t->fd, 0);
    if (t->mapping == MAP_FAILED) { t->mapping = NULL; t->error = errno; goto failure; }
    struct perf_event_mmap_page *meta = t->mapping;
    t->data_offset = meta->data_offset ? (size_t)meta->data_offset : page;
    t->ring_size = meta->data_size ? (size_t)meta->data_size : 16 * page;
    if (t->data_offset >= t->mapping_size || t->ring_size > t->mapping_size - t->data_offset ||
        !t->ring_size || (t->ring_size & (t->ring_size - 1))) {
        t->error = EINVAL;
        goto failure;
    }
    if (byte_limit) {
        t->capacity = byte_limit;
        t->data = calloc(1, byte_limit);
        if (!t->data) { t->error = ENOMEM; goto failure; }
        /* Записываем в каждую страницу до запуска таймера. */
        for (size_t i = 0; i < byte_limit; i += page) ((volatile unsigned char *)t->data)[i] = 0;
    }
    t->availability = AVAILABLE;
    return AVAILABLE;

failure:
    t->availability = status_errno(t->error, false);
    if (t->error == EINVAL) t->availability = UNSUPPORTED;
    trace_close(t);
    return t->availability;
}

int trace_start(struct trace *t)
{
    if (t->fd < 0) return -1;
    return ioctl(t->fd, PERF_EVENT_IOC_ENABLE, 0);
}

static void from_ring(const struct trace *t, uint64_t position, void *target, size_t size)
{
    size_t entry = (size_t)(position & (t->ring_size - 1));
    size_t until_wrap = t->ring_size - entry;
    if (until_wrap > size) until_wrap = size;
    const unsigned char *ring = (const unsigned char *)t->mapping + t->data_offset;
    memcpy(target, ring + entry, until_wrap);
    if (until_wrap < size) memcpy((unsigned char *)target + until_wrap, ring, size - until_wrap);
}

void trace_drain(struct trace *t)
{
    if (!t->mapping) return;
    struct perf_event_mmap_page *meta = t->mapping;
    uint64_t head = __atomic_load_n(&meta->data_head, __ATOMIC_ACQUIRE);
    uint64_t tail = __atomic_load_n(&meta->data_tail, __ATOMIC_RELAXED);
    while (head - tail >= sizeof(struct perf_event_header) && head - tail <= t->ring_size) {
        struct perf_event_header header;
        from_ring(t, tail, &header, sizeof(header));
        if (header.size < sizeof(header) || header.size > head - tail) break;
        if (header.type == PERF_RECORD_LOST && header.size >= sizeof(header) + 2 * sizeof(uint64_t)) {
            uint64_t lost;
            from_ring(t, tail + sizeof(header) + sizeof(uint64_t), &lost, sizeof(lost));
            t->kernel_lost += lost;
        }
        if (header.size <= t->capacity - t->used) {
            from_ring(t, tail, t->data + t->used, header.size);
            t->used += header.size;
        } else ++t->dropped_records;
        tail += header.size;
    }
    if (tail != head) t->damaged_bytes += head - tail;
    __atomic_store_n(&meta->data_tail, head, __ATOMIC_RELEASE);
}

static int write_bytes(const char *dir, const char *name, const void *data, size_t bytes)
{
    char path[PATH_MAX];
    if (!append_path(path, dir, name)) return -1;
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    bool ok = fwrite(data, 1, bytes, f) == bytes && fflush(f) == 0 && fsync(fileno(f)) == 0;
    if (fclose(f) != 0) ok = false;
    return ok ? 0 : -1;
}

int trace_save(struct trace *t, const char *dir)
{
    if (t->fd >= 0) {
        if (ioctl(t->fd, PERF_EVENT_IOC_DISABLE, 0) < 0 && t->availability == AVAILABLE) {
            t->error = errno;
            t->availability = status_errno(errno, true);
        }
        trace_drain(t);
    }
    bool ok = true;
    if (t->data && write_bytes(dir, "trace.perf-records", t->data, t->used) < 0) ok = false;
    if (t->format_file[0] && t->data) {
        char format[16384];
        ssize_t len = read_at_text(AT_FDCWD, t->format_file, format, sizeof(format));
        if (len < 0 || write_bytes(dir, "tracepoint_format.txt", format, (size_t)len) < 0) ok = false;
    }
    json_object *meta = status_json(t->availability, t->error ? strerror(t->error) : NULL);
    json_object_object_add(meta, "profile", json_object_new_string(t->profile));
    json_object_object_add(meta, "scope", json_object_new_string("one thread"));
    json_object_object_add(meta, "capacity_bytes", json_object_new_uint64(t->capacity));
    json_object_object_add(meta, "saved_bytes", json_object_new_uint64(t->used));
    json_object_object_add(meta, "kernel_lost_reported", json_object_new_uint64(t->kernel_lost));
    json_object_object_add(meta, "buffer_dropped_records", json_object_new_uint64(t->dropped_records));
    json_object_object_add(meta, "unparsed_ring_bytes", json_object_new_uint64(t->damaged_bytes));
    if (write_json(dir, "trace.json", meta) < 0) ok = false;
    json_object_put(meta);
    return ok ? 0 : -1;
}

void trace_close(struct trace *t)
{
    if (t->mapping) munmap(t->mapping, t->mapping_size);
    if (t->fd >= 0) close(t->fd);
    free(t->data);
    t->mapping = NULL;
    t->data = NULL;
    t->fd = -1;
}
