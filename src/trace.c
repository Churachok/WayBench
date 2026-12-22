#include "trace.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/perf_event.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define MAX_TRACE_CPUS 4096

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

static size_t online_cpus(int cpus[MAX_TRACE_CPUS])
{
    char text[16384], *cursor = text;
    if (read_at_text(AT_FDCWD, "/sys/devices/system/cpu/online", text, sizeof(text)) < 0)
        return 0;
    size_t count = 0;
    while (*cursor >= '0' && *cursor <= '9') {
        char *end;
        errno = 0;
        long first = strtol(cursor, &end, 10), last = first;
        if (!errno && *end == '-') {
            cursor = end + 1;
            if (*cursor < '0' || *cursor > '9') break;
            last = strtol(cursor, &end, 10);
        }
        if (errno || first < 0 || last < first || last > INT_MAX ||
            (count && first <= cpus[count - 1]) || (uint64_t)(last - first) >= MAX_TRACE_CPUS - count)
            break;
        for (long cpu = first; ; ++cpu) {
            cpus[count++] = (int)cpu;
            if (cpu == last) break;
        }
        if (*end == '\n' || !*end) return count;
        if (*end != ',') break;
        cursor = end + 1;
    }
    errno = EOVERFLOW;
    return 0;
}

static void ring_close(struct trace_ring *r)
{
    if (r->mapping) munmap(r->mapping, r->mapping_size);
    if (r->fd >= 0) close(r->fd);
    r->fd = -1;
    r->mapping = NULL;
}

static bool ring_open(struct trace_ring *r, struct perf_event_attr attr, pid_t pid,
                      size_t page, unsigned pages)
{
    r->fd = (int)syscall(SYS_perf_event_open, &attr, pid, r->cpu, -1, PERF_FLAG_FD_CLOEXEC);
    if (r->fd >= 0) r->loss_read_format = true;
    if (r->fd < 0 && errno == EINVAL) {
        attr.read_format = 0;
        r->fd = (int)syscall(SYS_perf_event_open, &attr, pid, r->cpu, -1, PERF_FLAG_FD_CLOEXEC);
    }
    if (r->fd < 0) { r->error = errno; return false; }
    r->mapping_size = (pages + 1) * page;
    r->mapping = mmap(NULL, r->mapping_size, PROT_READ | PROT_WRITE, MAP_SHARED, r->fd, 0);
    if (r->mapping == MAP_FAILED) {
        r->mapping = NULL;
        r->error = errno;
        ring_close(r);
        return false;
    }
    struct perf_event_mmap_page *meta = r->mapping;
    r->data_offset = meta->data_offset ? (size_t)meta->data_offset : page;
    r->ring_size = meta->data_size ? (size_t)meta->data_size : pages * page;
    if (r->data_offset >= r->mapping_size || r->ring_size > r->mapping_size - r->data_offset ||
        !r->ring_size || (r->ring_size & (r->ring_size - 1))) {
        r->error = EINVAL;
        ring_close(r);
        return false;
    }
    return true;
}

enum status trace_open(struct trace *t, const char *profile, pid_t pid, bool system,
                       unsigned pages, size_t byte_limit, uint64_t total_budget)
{
    *t = (struct trace){.profile = profile, .system = system, .ring_pages = pages};
    uint64_t id = 0;
    bool cpu = !strcmp(profile, "cpu");
    if (!cpu) {
        const char *event = !strcmp(profile, "scheduler") ? "sched/sched_switch" : "drm/drm_vblank_event";
        t->error = tracepoint(event, t->format_file, &id);
        if (t->error) goto failure;
    }
    long page = sysconf(_SC_PAGESIZE);
    int cpus[MAX_TRACE_CPUS] = {-1};
    size_t count = system ? online_cpus(cpus) : 1;
    if (!count) { t->error = errno; goto failure; }
    if (page <= 0 || !pages || pages > 1024 || (pages & (pages - 1))) {
        t->error = EINVAL;
        goto failure;
    }
    uint64_t ring_budget = (uint64_t)(pages + 1) * (uint64_t)page + sizeof(*t->rings);
    if (byte_limit > total_budget || count > (total_budget - byte_limit) / ring_budget) {
        t->error = ENOMEM;
        goto failure;
    }
    t->page_size = (size_t)page;
    t->rings = calloc(count, sizeof(*t->rings));
    if (!t->rings) { t->error = ENOMEM; goto failure; }
    t->ring_count = count;
    struct perf_event_attr attr = {
        .size = sizeof(attr), .type = cpu ? PERF_TYPE_SOFTWARE : PERF_TYPE_TRACEPOINT,
        .config = cpu ? PERF_COUNT_SW_CPU_CLOCK : id,
        .sample_type = PERF_SAMPLE_TID | PERF_SAMPLE_TIME | PERF_SAMPLE_CPU |
                       (cpu ? PERF_SAMPLE_IP : PERF_SAMPLE_RAW),
        .sample_period = cpu ? 10000000 : 1, .disabled = 1, .exclude_kernel = cpu && !system,
        .exclude_hv = cpu, .use_clockid = 1, .clockid = CLOCK_MONOTONIC,
        .read_format = PERF_FORMAT_LOST
    };
    for (size_t i = 0; i < count; ++i) {
        t->rings[i].fd = -1;
        t->rings[i].cpu = cpus[i];
        if (ring_open(&t->rings[i], attr, system ? -1 : pid, t->page_size, pages)) ++t->opened;
        else if (!t->error) t->error = t->rings[i].error;
    }
    if (t->opened != count) goto failure;
    if (byte_limit) {
        t->capacity = byte_limit;
        t->data = calloc(1, byte_limit);
        if (!t->data) { t->error = ENOMEM; goto failure; }
        for (size_t i = 0; i < byte_limit; i += (size_t)page)
            ((volatile unsigned char *)t->data)[i] = 0;
    }
    t->availability = AVAILABLE;
    return AVAILABLE;
failure:
    t->availability = t->error == EINVAL ? UNSUPPORTED : status_errno(t->error, false);
    return t->availability;
}

int trace_start(struct trace *t)
{
    t->enabled_begin_ns = monotonic_ns();
    for (size_t i = 0; i < t->ring_count; ++i) {
        struct trace_ring *r = &t->rings[i];
        if (r->fd < 0 || ioctl(r->fd, PERF_EVENT_IOC_ENABLE, 0) < 0) {
            t->error = r->fd < 0 ? EBADF : errno;
            t->availability = status_errno(t->error, true);
            trace_stop(t);
            return -1;
        }
        ++t->started;
        r->started = true;
    }
    t->enabled_end_ns = monotonic_ns();
    return 0;
}

static void from_ring(const struct trace_ring *r, uint64_t position, void *target, size_t size)
{
    size_t entry = (size_t)(position & (r->ring_size - 1));
    size_t until_wrap = r->ring_size - entry;
    if (until_wrap > size) until_wrap = size;
    const unsigned char *ring = (const unsigned char *)r->mapping + r->data_offset;
    memcpy(target, ring + entry, until_wrap);
    if (until_wrap < size) memcpy((unsigned char *)target + until_wrap, ring, size - until_wrap);
}

static void add_saturating(uint64_t *total, uint64_t amount)
{
    *total = amount > UINT64_MAX - *total ? UINT64_MAX : *total + amount;
}

static void drain_ring(struct trace *t, struct trace_ring *r)
{
    if (!r->mapping || !r->started) return;
    struct perf_event_mmap_page *meta = r->mapping;
    uint64_t head = __atomic_load_n(&meta->data_head, __ATOMIC_ACQUIRE);
    uint64_t tail = __atomic_load_n(&meta->data_tail, __ATOMIC_RELAXED);
    uint64_t filled = head - tail;
    if (filled > r->max_fill && filled <= r->ring_size) r->max_fill = (size_t)filled;
    while (head - tail >= sizeof(struct perf_event_header) && head - tail <= r->ring_size) {
        struct perf_event_header header;
        from_ring(r, tail, &header, sizeof(header));
        if (header.size < sizeof(header) || header.size > head - tail) break;
        if (header.type == PERF_RECORD_LOST || header.type == PERF_RECORD_LOST_SAMPLES) {
            size_t offset = sizeof(header) + (header.type == PERF_RECORD_LOST ? sizeof(uint64_t) : 0);
            if (header.size >= offset + sizeof(uint64_t)) {
                uint64_t lost;
                from_ring(r, tail + offset, &lost, sizeof(lost));
                add_saturating(&r->reported_lost, lost);
            } else add_saturating(&t->damaged_bytes, header.size);
        }
        if (header.type == PERF_RECORD_THROTTLE) add_saturating(&t->throttle, 1);
        if (header.type == PERF_RECORD_SAMPLE) add_saturating(&t->samples, 1);
        if (!t->prefix_only && t->data && header.size <= t->capacity - t->used) {
            from_ring(r, tail, t->data + t->used, header.size);
            t->used += header.size;
        } else {
            t->prefix_only = true;
            add_saturating(&t->dropped_records, 1);
        }
        tail += header.size;
    }
    add_saturating(&t->damaged_bytes, head - tail);
    __atomic_store_n(&meta->data_tail, head, __ATOMIC_RELEASE);
}

void trace_drain(struct trace *t)
{
    for (size_t i = 0; i < t->ring_count; ++i) drain_ring(t, &t->rings[i]);
}

void trace_stop(struct trace *t)
{
    if (!t->started || t->disabled_begin_ns) return;
    t->disabled_begin_ns = monotonic_ns();
    for (size_t i = 0; i < t->ring_count; ++i) {
        struct trace_ring *r = &t->rings[i];
        if (r->started && ioctl(r->fd, PERF_EVENT_IOC_DISABLE, 0) < 0) t->stop_error = true;
    }
    t->disabled_end_ns = monotonic_ns();
    trace_drain(t);
    for (size_t i = 0; i < t->ring_count; ++i) {
        struct trace_ring *r = &t->rings[i];
        uint64_t counts[2];
        if (r->started && r->loss_read_format &&
            read(r->fd, counts, sizeof(counts)) == (ssize_t)sizeof(counts)) {
            r->read_lost = counts[1];
            r->loss_read_valid = true;
        }
        add_saturating(&t->kernel_lost, r->read_lost > r->reported_lost ? r->read_lost : r->reported_lost);
        ring_close(r);
    }
    if (t->system) {
        int cpus[MAX_TRACE_CPUS];
        size_t count = online_cpus(cpus);
        t->topology_changed = t->ring_count != count;
        for (size_t i = 0; !t->topology_changed && i < count; ++i)
            t->topology_changed = cpus[i] != t->rings[i].cpu;
    }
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
    trace_stop(t);
    bool ok = true;
    if (t->data && write_bytes(dir, "trace.perf-records", t->data, t->used) < 0) ok = false;
    if (t->format_file[0] && t->data) {
        char format[16384];
        ssize_t len = read_at_text(AT_FDCWD, t->format_file, format, sizeof(format));
        if (len < 0 || write_bytes(dir, "tracepoint_format.txt", format, (size_t)len) < 0) ok = false;
    }
    json_object *meta = status_json(t->availability, t->error ? strerror(t->error) : NULL);
    json_object *rings = json_object_new_array();
    bool loss_verified = t->started == t->ring_count && t->started;
    for (size_t i = 0; i < t->ring_count; ++i) {
        const struct trace_ring *r = &t->rings[i];
        json_object *ring = status_json(r->error ? status_errno(r->error, false) : AVAILABLE,
                                        r->error ? strerror(r->error) : NULL);
        json_object_object_add(ring, "cpu", r->cpu >= 0 ? json_object_new_int(r->cpu) : NULL);
        json_object_object_add(ring, "peak_fill_bytes", json_object_new_uint64(r->max_fill));
        json_object_object_add(ring, "lost_read", r->loss_read_valid ? json_object_new_uint64(r->read_lost) : NULL);
        json_object_object_add(ring, "lost_records_reported", json_object_new_uint64(r->reported_lost));
        json_object_array_add(rings, ring);
        if (!r->loss_read_valid) loss_verified = false;
    }
    bool incomplete = t->prefix_only || t->kernel_lost || t->damaged_bytes || t->throttle ||
        t->topology_changed || t->stop_error || t->started < t->ring_count || stopped || !ok;
    const char *quality = incomplete ? "INCOMPLETE" :
        !t->started || !loss_verified || !t->samples ? "UNVERIFIED" : "NO_DETECTED_LOSS";
    json_object_object_add(meta, "quality", json_object_new_string(quality));
    json_object_object_add(meta, "profile", json_object_new_string(t->profile));
    json_object_object_add(meta, "scope", json_object_new_string(t->system ? "system-wide online CPUs" : "one thread"));
    json_object_object_add(meta, "rings", rings);
    json_object_object_add(meta, "ring_pages_per_cpu", json_object_new_uint64(t->ring_pages));
    json_object_object_add(meta, "capacity_bytes", json_object_new_uint64(t->capacity));
    json_object_object_add(meta, "saved_bytes", json_object_new_uint64(t->used));
    json_object_object_add(meta, "observed_samples", json_object_new_uint64(t->samples));
    json_object_object_add(meta, "kernel_lost_reported", json_object_new_uint64(t->kernel_lost));
    json_object_object_add(meta, "buffer_dropped_records", json_object_new_uint64(t->dropped_records));
    json_object_object_add(meta, "unparsed_ring_bytes", json_object_new_uint64(t->damaged_bytes));
    json_object_object_add(meta, "throttle_records", json_object_new_uint64(t->throttle));
    json_object_object_add(meta, "cpu_set_changed", json_object_new_boolean(t->topology_changed));
    json_object_object_add(meta, "enabled_begin_ns", json_object_new_uint64(t->enabled_begin_ns));
    json_object_object_add(meta, "enabled_end_ns", json_object_new_uint64(t->enabled_end_ns));
    json_object_object_add(meta, "disabled_begin_ns", json_object_new_uint64(t->disabled_begin_ns));
    json_object_object_add(meta, "disabled_end_ns", json_object_new_uint64(t->disabled_end_ns));
    if (write_json(dir, "trace.json", meta) < 0) ok = false;
    json_object_put(meta);
    return ok ? 0 : -1;
}

void trace_close(struct trace *t)
{
    for (size_t i = 0; i < t->ring_count; ++i) ring_close(&t->rings[i]);
    free(t->rings);
    free(t->data);
    t->ring_count = 0;
    t->rings = NULL;
    t->data = NULL;
}
