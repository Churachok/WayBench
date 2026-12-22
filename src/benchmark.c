#include "benchmark.h"
#include "checkpoint.h"
#include "thermal.h"
#include "trace.h"
#include "workload.h"

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <inttypes.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/file.h>
#include <sys/syscall.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct costs {
    uint64_t calls, total, maximum;
};

struct workload {
    pid_t pid;
    int report_fd, proc_fd, wait_status;
    struct rusage usage;
    bool reaped, reported;
    struct workload_report report;
};

struct sequence {
    const struct inventory *inventory;
    const char *root, *run_id;
    uint64_t remaining, completed, skipped, failed;
    bool resume, thermal_stop;
};

enum outcome { SUCCESS, FAILURE, SKIPPED, INTERRUPTED, THERMAL_STOP };

const char *mode_name(enum mode mode)
{
    static const char *const names[] = {"light", "standard", "deep"};
    return names[mode];
}

static bool readable_data(const struct options *o)
{
    return o->calibration != CAL_CONTROL && o->calibration != CAL_EMPTY;
}

static uint64_t disk_estimate(const struct inventory *inv, const struct options *o, uint64_t rows)
{
    uint64_t one_row = 1024;
    for (size_t i = 0; readable_data(o) && i < inv->count; ++i) {
        const struct collector *c = &inv->sources[i];
        if (c->minimum > o->mode) continue;
        for (size_t j = 0; j < c->count; ++j)
            one_row += 264 + 2 * (strlen(c->label) + strlen(c->device) + strlen(c->fields[j].name));
    }
    uint64_t fixed = 64 * 1024 + inv->count * 512 + (o->mode == DEEP ? o->trace_bytes : 0);
    return rows > (UINT64_MAX - fixed) / one_row ? UINT64_MAX : fixed + rows * one_row;
}

static size_t point_bytes(size_t metrics, size_t sources)
{
    if (metrics > (SIZE_MAX - sizeof(struct point)) / sizeof(struct reading)) return 0;
    size_t base = sizeof(struct point) + sizeof(struct reading) * metrics;
    if (sources > (SIZE_MAX - base) / sizeof(struct source_time)) return 0;
    return base + sizeof(struct source_time) * sources;
}

static int allocate_buffer(struct result_buffer *b, size_t points, size_t metrics, size_t sources,
                           uint64_t limit)
{
    size_t stride = point_bytes(metrics, sources);
    if (!stride || !points) return -1;
    if (points > SIZE_MAX / stride || points * stride > limit) return -1;
    b->bytes = points * stride;
    void *region = mmap(NULL, b->bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (region == MAP_FAILED) return -1;
    b->points = region;
    b->values = (struct reading *)(b->points + points);
    b->times = (struct source_time *)(b->values + points * metrics);
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    if (!page || page > b->bytes) page = b->bytes;
    /* Затрагиваем страницы до измерений, включая страницы с нулевыми данными. */
    for (size_t i = 0; i < b->bytes; i += page) ((volatile unsigned char *)region)[i] = 0;
    return 0;
}

static void release_buffer(struct result_buffer *b)
{
    if (b->points) munmap(b->points, b->bytes);
    b->points = NULL;
}

static void wait_child_ready(pid_t pid)
{
#ifdef SYS_pidfd_open
    int fd = (int)syscall(SYS_pidfd_open, pid, 0);
    if (fd < 0) return;
    sigset_t signals, previous;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    if (sigprocmask(SIG_BLOCK, &signals, &previous) == 0) {
        struct pollfd poller = {fd, POLLIN, 0};
        while (!stopped && ppoll(&poller, 1, NULL, &previous) < 0 && errno == EINTR) {}
        sigprocmask(SIG_SETMASK, &previous, NULL);
    }
    close(fd);
#else
    (void)pid;
#endif
}

static int reap(pid_t pid, int *status, bool signalled, struct rusage *usage)
{
    if (!signalled) wait_child_ready(pid);
    for (;;) {
        if (stopped && !signalled) {
            kill(pid, SIGTERM);
            signalled = true;
        }
        pid_t result = wait4(pid, status, signalled ? WNOHANG : 0, usage);
        if (result > 0) return 0;
        if (result < 0 && errno != EINTR) return -1;
        if (signalled) {
            uint64_t end = monotonic_ns() + 10 * NS_PER_SEC;
            do {
                result = wait4(pid, status, WNOHANG, usage);
                if (result > 0) return 0;
                if (result < 0 && errno != EINTR) return -1;
                struct timespec delay = {0, 100000000};
                nanosleep(&delay, NULL);
            } while (monotonic_ns() < end);
            kill(pid, SIGKILL);
            while ((result = wait4(pid, status, 0, usage)) < 0 && errno == EINTR) {}
            return result == pid ? 0 : -1;
        }
    }
}

static int start_workload(struct workload *w, const struct scenario *s, const struct options *o,
                          uint64_t memory)
{
    if (!s->wayland) return 0;
#ifndef WB_WAYLAND
    (void)w;
    (void)o;
    (void)memory;
    errno = ENOSYS;
    return -1;
#else
    int ready[2], report[2];
    if (pipe2(ready, O_CLOEXEC) < 0) return -1;
    if (pipe2(report, O_CLOEXEC) < 0) { close(ready[0]); close(ready[1]); return -1; }
    pid_t parent = getpid();
    pid_t pid = fork();
    if (pid == 0) {
        close(ready[0]);
        close(report[0]);
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != parent) _exit(1);
        if (guard_memory(o->workload_memory, o->inherited_address_limit) < 0) _exit(1);
        struct workload_report data = {0};
        int result = run_wayland_workload(s->id, memory, ready[1], &data);
        ssize_t sent = write(report[1], &data, sizeof(data));
        close(report[1]);
        _exit(result == 0 && sent == (ssize_t)sizeof(data) ? 0 : 1);
    }
    close(ready[1]);
    close(report[1]);
    if (pid < 0) { close(ready[0]); close(report[0]); return -1; }
    w->pid = pid;
    w->report_fd = report[0];
    struct pollfd poller = {ready[0], POLLIN, 0};
    int result = poll(&poller, 1, 8500);
    char mark = 0;
    if (result > 0 && read(ready[0], &mark, 1) != 1) mark = 0;
    close(ready[0]);
    if (mark != 'R' || stopped) {
        errno = stopped ? EINTR : result == 0 ? ETIMEDOUT : EIO;
        return -1;
    }
    char path[80];
    snprintf(path, sizeof(path), "/proc/%jd", (intmax_t)pid);
    w->proc_fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    return 0;
#endif
}

static bool end_workload(struct workload *w)
{
    if (w->proc_fd >= 0) close(w->proc_fd);
    if (w->pid <= 0) return true;
    kill(w->pid, SIGTERM);
    w->reaped = reap(w->pid, &w->wait_status, true, &w->usage) == 0;
    if (!w->reaped && w->report_fd >= 0) {
        close(w->report_fd);
        return false;
    }
    ssize_t n = read(w->report_fd, &w->report, sizeof(w->report));
    close(w->report_fd);
    w->reported = n == (ssize_t)sizeof(w->report);
    return w->reaped && WIFEXITED(w->wait_status) && WEXITSTATUS(w->wait_status) == 0 && w->reported;
}

static json_object *costs_json(const struct inventory *inv, const struct costs *costs)
{
    json_object *list = json_object_new_array();
    if (!costs) return list;
    for (size_t i = 0; i < inv->count; ++i) {
        if (!costs[i].calls) continue;
        const struct collector *c = &inv->sources[i];
        json_object *entry = json_object_new_object();
        json_object_object_add(entry, "collector", json_object_new_string(c->label));
        json_object_object_add(entry, "device", json_object_new_string(c->device));
        json_object_object_add(entry, "calls", json_object_new_uint64(costs[i].calls));
        json_object_object_add(entry, "total_ns", json_object_new_uint64(costs[i].total));
        json_object_object_add(entry, "maximum_ns", json_object_new_uint64(costs[i].maximum));
        json_object_array_add(list, entry);
    }
    return list;
}

static uint64_t cpu_ns(const struct rusage *usage)
{
    return timeval_ns(usage->ru_utime) + timeval_ns(usage->ru_stime);
}

static void observe(struct inventory *inv, const struct options *o, struct run_sample *sample,
                    struct costs *costs, bool compositor_alive, struct source_time *times)
{
    if (!readable_data(o)) return;
    for (size_t i = 0; i < inv->metrics; ++i)
        sample->values[i] = (struct reading){0, NOT_TESTED};
    for (size_t i = 0; i < inv->count; ++i) {
        struct collector *c = &inv->sources[i];
        if (c->minimum > o->mode || !c->count) continue;
        if (!compositor_alive && (!strcmp(c->device, "compositor") ||
            c->parser == DRM_FDINFO || (c->parser == PERF && c->pid > 0))) {
            for (size_t j = 0; j < c->count; ++j)
                sample->values[c->offset + j].status = TEMPORARILY_UNAVAILABLE;
            continue;
        }
        uint64_t before = monotonic_ns();
        sample->timestamp = before;
        c->ops->sample(c, sample);
        uint64_t after = monotonic_ns();
        if (c->last_sample == before || c->parser == PERF || c->parser == NVML)
            times[i] = (struct source_time){before, after};
        uint64_t spent = after - before;
        ++costs[i].calls;
        costs[i].total += spent;
        if (spent > costs[i].maximum) costs[i].maximum = spent;
    }
}

static enum outcome worker(const char *dir, struct identity id, const struct options *o,
                           struct inventory *inv, const struct scenario *s,
                           size_t slots, uint64_t available, pid_t parent_pid)
{
    struct result_buffer buffer = {0};
    struct trace trace = {0};
    struct workload work = {.proc_fd = -1, .report_fd = -1};
    struct thermal_guard thermal = {0};
    int parent_dir = -1;
    struct process_memory before, residual, with_buffer, compositor_before, compositor_after;
    struct rusage first_cpu = {0}, last_cpu = {0};
    bool first_cpu_ok = false, last_cpu_ok = false, have_compositor_before = false;
    bool have_compositor_after = false;
    uint64_t begun = 0, finished = 0, missed = 0, previous = 0, heavy_sample = 0, planned = 0;
    uint64_t buffer_limit = 0, anchor_start = 0, wall_ns = 0, boot_ns = 0, boot_end_ns = 0;
    uint64_t worker_limit = effective_limit(worker_budget(o, s->wayland), o->inherited_address_limit);
    const char *reason = NULL;
    enum outcome result = SUCCESS;
    char *scratch = NULL;
    struct costs *costs = NULL;
    bool has_trace = o->mode == DEEP;
    bool init_collectors = false;
    bool compositor_alive = inv->compositor <= 0 || same_process(inv->compositor, inv->compositor_start);
    memory_snapshot(getpid(), &before);
    char parent_path[80];
    snprintf(parent_path, sizeof(parent_path), "/proc/%jd", (intmax_t)parent_pid);
    if (!thermal_check(&thermal, inv, o->max_temp_mc)) {
        reason = "Температурный порог достигнут или нет доступных датчиков";
        result = THERMAL_STOP;
        goto save;
    }
    if (!compositor_alive) {
        reason = "Исходный процесс композитора завершился до запуска сценария";
        result = SKIPPED;
        goto save;
    }
    if (inv->compositor > 0) {
        memory_snapshot(inv->compositor, &compositor_before);
        have_compositor_before = same_process(inv->compositor, inv->compositor_start);
    }
    buffer_limit = available / 8;
    if (buffer_limit > o->memory / 3) buffer_limit = o->memory / 3;
#if !defined(__SANITIZE_ADDRESS__)
    if (before.vss.status == AVAILABLE) {
        uint64_t headroom = worker_limit > before.vss.value ? worker_limit - before.vss.value : 0;
        if (buffer_limit > headroom) buffer_limit = headroom;
    }
#endif
    uint64_t overhead = TEXT_LIMIT + inv->count * sizeof(*costs) + (has_trace ? o->trace_bytes : 0);
    size_t stride = point_bytes(inv->metrics, inv->count);
    if (!stride || overhead >= buffer_limit || slots > (buffer_limit - overhead) / stride) {
        reason = "Полный буфер не помещается в лимит памяти при заданной частоте";
        result = SKIPPED;
        goto save;
    }
    uint64_t gpu_limit = effective_limit(o->workload_memory, o->inherited_address_limit);
#if !defined(__SANITIZE_ADDRESS__)
    if (before.vss.status == AVAILABLE)
        gpu_limit = gpu_limit > before.vss.value ? gpu_limit - before.vss.value : 0;
#endif
    if (gpu_limit > available / 8) gpu_limit = available / 8;
    if (s->wayland && gpu_limit < UINT64_C(640) * 480 * 4) {
        reason = "Бюджет клиента Wayland не вмещает исходный буфер окна";
        result = SKIPPED;
        goto save;
    }
    if (start_workload(&work, s, o, gpu_limit) < 0) {
        reason = "Тестовый клиент Wayland не подтвердил готовность";
        result = stopped ? INTERRUPTED : FAILURE;
        goto save;
    }
    if (allocate_buffer(&buffer, slots, inv->metrics, inv->count, buffer_limit - overhead) < 0) {
        reason = "Не удалось отобразить ограниченный буфер сценария";
        result = SKIPPED;
        goto save;
    }
    scratch = malloc(TEXT_LIMIT);
    costs = calloc(inv->count, sizeof(*costs));
    if (!scratch || !costs) {
        reason = "Не удалось выделить рабочую память сборщиков";
        result = FAILURE;
        goto save;
    }
    if (readable_data(o)) {
        parent_dir = open(parent_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        init_collectors = true;
        for (size_t i = 0; i < inv->count && !stopped; ++i)
            if (inv->sources[i].minimum <= o->mode && inv->sources[i].count &&
                inv->sources[i].parser != PERF)
                inv->sources[i].ops->init(&inv->sources[i]);
    }
    if (has_trace && trace_open(&trace, o->profile, inv->compositor, o->system_profile, o->trace_pages,
        (size_t)o->trace_bytes, buffer_limit - overhead - buffer.bytes + o->trace_bytes) != AVAILABLE) {
        reason = "Профиль недоступен. Причина сохранена в trace.json";
        result = SKIPPED;
        goto save;
    }
    int timer = thermal_wait(&thermal, inv, o->max_temp_mc, monotonic_ns() + o->warmup);
    if (timer) {
        reason = timer == ECANCELED ? "Температурная остановка в период прогрева" : "Прогрев прерван";
        result = timer == ECANCELED ? THERMAL_STOP : stopped ? INTERRUPTED : FAILURE;
        goto save;
    }
    if (init_collectors)
        for (size_t i = 0; i < inv->count; ++i)
            if (inv->sources[i].minimum <= o->mode && inv->sources[i].count &&
                inv->sources[i].parser == PERF)
                inv->sources[i].ops->init(&inv->sources[i]);
    memory_snapshot(getpid(), &with_buffer);
    if (init_collectors)
        for (size_t i = 0; i < inv->count; ++i)
            if (inv->sources[i].minimum <= o->mode && inv->sources[i].count)
                inv->sources[i].ops->reset(&inv->sources[i]);
    if (has_trace && trace_start(&trace) < 0) {
        trace.error = errno;
        trace.availability = status_errno(errno, true);
        reason = "Не удалось включить профилирование";
        result = FAILURE;
        goto save;
    }
    if (!readable_data(o))
        for (size_t i = 0; i < slots * inv->metrics; ++i) buffer.values[i].status = NOT_TESTED;
    first_cpu_ok = getrusage(RUSAGE_SELF, &first_cpu) == 0;
    struct timespec real_start = {0}, boot_start = {0};
    uint64_t anchor_before = monotonic_ns();
    bool wall_valid = clock_gettime(CLOCK_REALTIME, &real_start) == 0;
    bool boot_valid = clock_gettime(CLOCK_BOOTTIME, &boot_start) == 0;
    begun = monotonic_ns();
    anchor_start = anchor_before;
    if (wall_valid) wall_ns = (uint64_t)real_start.tv_sec * NS_PER_SEC + (uint64_t)real_start.tv_nsec;
    if (boot_valid) boot_ns = (uint64_t)boot_start.tv_sec * NS_PER_SEC + (uint64_t)boot_start.tv_nsec;
    uint64_t end = begun + o->duration;
    uint64_t step = o->calibration == CAL_CONTROL ? o->duration : o->interval;
    planned = slots;
    for (uint64_t next = begun; next < end && !stopped && buffer.count < slots; ) {
        timer = thermal_wait(&thermal, inv, o->max_temp_mc, next);
        if (timer) {
            if (timer == ECANCELED) { result = THERMAL_STOP; reason = "Достигнут температурный порог или пропали датчики"; }
            else if (!stopped) { result = FAILURE; reason = "Ошибка таймера между измерениями"; }
            break;
        }
        uint64_t now = monotonic_ns();
        if (now >= end) break;
        uint64_t skipped = (now - next) / step;
        next += skipped * step;
        missed += skipped;
        struct point *p = &buffer.points[buffer.count];
        p->scheduled = next;
        p->timestamp = now;
        p->elapsed = previous ? now - previous : 0;
        p->missed = skipped;
        previous = now;
        if (readable_data(o) && inv->compositor > 0)
            compositor_alive = same_process(inv->compositor, inv->compositor_start);
        struct run_sample sample = {buffer.values + buffer.count * inv->metrics, scratch,
                                    TEXT_LIMIT, now, o->mode};
        observe(inv, o, &sample, costs, compositor_alive, buffer.times + buffer.count * inv->count);
        bool heavy = !heavy_sample || now - heavy_sample >= 10 * NS_PER_SEC;
        process_frame_read(parent_dir, readable_data(o) ? parent_pid : 0, heavy, &p->parent);
        process_frame_read(work.proc_fd, work.pid, heavy, &p->workload);
        p->benchmark_fds.status = NOT_TESTED;
        if (heavy && readable_data(o)) {
            p->benchmark_fds = with_buffer.fds;
            if (heavy_sample) {
                struct process_memory m;
                memory_snapshot(getpid(), &m);
                p->benchmark_fds = m.fds;
            }
        }
        if (heavy) heavy_sample = now;
        if (work.pid > 0) {
            siginfo_t info = {0};
            if (waitid(P_PID, (id_t)work.pid, &info, WNOHANG | WEXITED | WNOWAIT) == 0 && info.si_pid) {
                reason = "Тестовый клиент завершился до конца измерений";
                result = FAILURE;
            }
        }
        trace_drain(&trace);
        p->usage_available = readable_data(o) && getrusage(RUSAGE_SELF, &p->usage) == 0;
        p->usage_timestamp = monotonic_ns();
        if (readable_data(o) && !p->usage_available) {
            reason = "getrusage завершился ошибкой";
            result = FAILURE;
            break;
        }
        p->collection = monotonic_ns() - now;
        ++buffer.count;
        if (!compositor_alive) {
            reason = "Исходный процесс композитора завершился во время измерений";
            result = FAILURE;
            break;
        }
        if (result != SUCCESS) break;
        next += step;
    }
    if (!stopped && result == SUCCESS) {
        timer = thermal_wait(&thermal, inv, o->max_temp_mc, end);
        if (timer == ECANCELED) { reason = "Температурная остановка"; result = THERMAL_STOP; }
        else if (timer && !stopped) { reason = "Ошибка таймера"; result = FAILURE; }
    }
    finished = monotonic_ns();
    struct timespec end_boot;
    if (clock_gettime(CLOCK_BOOTTIME, &end_boot) == 0)
        boot_end_ns = (uint64_t)end_boot.tv_sec * NS_PER_SEC + (uint64_t)end_boot.tv_nsec;
    last_cpu_ok = getrusage(RUSAGE_SELF, &last_cpu) == 0;
    trace_stop(&trace);
    if (stopped) { result = INTERRUPTED; reason = "Получен сигнал завершения"; }
    else if (result == SUCCESS && planned > buffer.count && planned - buffer.count > missed)
        missed = planned - buffer.count;
save:
    if (parent_dir >= 0) close(parent_dir);
    if (trace.profile) {
        if (trace_save(&trace, dir) < 0 && result == SUCCESS) {
            result = FAILURE;
            reason = "Не удалось сохранить трассировку";
        }
        trace_close(&trace);
    }
    if (!end_workload(&work) && result == SUCCESS) {
        result = FAILURE;
        reason = "Тестовый клиент завершился с ошибкой";
    }
    if (init_collectors)
        for (size_t i = 0; i < inv->count; ++i) inv->sources[i].ops->destroy(&inv->sources[i]);
    if (buffer.points && export_samples(dir, id, inv, o, &buffer) < 0) {
        result = FAILURE;
        reason = "Ошибка сохранения CSV";
    }
    release_buffer(&buffer);
    free(scratch);
    if (inv->compositor > 0 && same_process(inv->compositor, inv->compositor_start)) {
        memory_snapshot(inv->compositor, &compositor_after);
        have_compositor_after = same_process(inv->compositor, inv->compositor_start);
    }
    memory_snapshot(getpid(), &residual);
    static const char *const states[] = {"completed", "failed", "skipped", "interrupted", "thermal_stop"};
    json_object *meta = json_object_new_object();
    json_object_object_add(meta, "result", json_object_new_string(states[result]));
    json_object_object_add(meta, "reason", reason ? json_object_new_string(reason) : NULL);
    json_object_object_add(meta, "scenario_id", json_object_new_string(s->id));
    json_object_object_add(meta, "mode", json_object_new_string(mode_name(o->mode)));
    json_object_object_add(meta, "scenario_worker_pid", json_object_new_int64(getpid()));
    json_object_object_add(meta, "compositor_pid", inv->compositor > 0 ?
                           json_object_new_int64(inv->compositor) : NULL);
    json_object_object_add(meta, "compositor_start_ticks", inv->compositor > 0 ?
                           json_object_new_uint64(inv->compositor_start) : NULL);
    json_object_object_add(meta, "compositor_memory_before", have_compositor_before ?
                           memory_json(&compositor_before) : NULL);
    json_object_object_add(meta, "compositor_memory_after", have_compositor_after ?
                           memory_json(&compositor_after) : NULL);
    json_object_object_add(meta, "samples", json_object_new_uint64(buffer.count));
    json_object_object_add(meta, "planned_samples", json_object_new_uint64(planned));
    json_object_object_add(meta, "missed_intervals", json_object_new_uint64(missed));
    json_object_object_add(meta, "buffer_bytes", json_object_new_uint64(buffer.bytes));
    json_object_object_add(meta, "buffer_limit_bytes", json_object_new_uint64(buffer_limit));
    json_object_object_add(meta, "worker_address_limit_bytes", json_object_new_uint64(worker_limit));
    if (s->wayland)
        json_object_object_add(meta, "workload_address_limit_bytes", json_object_new_uint64(effective_limit(o->workload_memory, o->inherited_address_limit)));
    json_object_object_add(meta, "memory_available_at_start_bytes", json_object_new_uint64(available));
    json_object_object_add(meta, "measurement_start_ns", begun ? json_object_new_uint64(begun) : NULL);
    json_object_object_add(meta, "measurement_end_ns", finished ? json_object_new_uint64(finished) : NULL);
    json_object_object_add(meta, "worker_cpu_during_measurement_ns",
        first_cpu_ok && last_cpu_ok ? json_object_new_uint64(cpu_ns(&last_cpu) - cpu_ns(&first_cpu)) : NULL);
    json_object_object_add(meta, "worker_rusage_start", rusage_json(first_cpu_ok ? &first_cpu : NULL));
    json_object_object_add(meta, "worker_rusage_end", rusage_json(last_cpu_ok ? &last_cpu : NULL));
    json_object_object_add(meta, "anchor_monotonic_before_ns", anchor_start ? json_object_new_uint64(anchor_start) : NULL);
    json_object_object_add(meta, "anchor_realtime_ns", wall_ns ? json_object_new_uint64(wall_ns) : NULL);
    json_object_object_add(meta, "anchor_boottime_ns", boot_ns ? json_object_new_uint64(boot_ns) : NULL);
    json_object_object_add(meta, "end_boottime_ns", boot_end_ns ? json_object_new_uint64(boot_end_ns) : NULL);
    json_object_object_add(meta, "suspend_suspected", boot_ns && boot_end_ns >= boot_ns && finished >= begun ?
                           json_object_new_boolean(boot_end_ns - boot_ns > (finished - begun) + 10 * NS_PER_MS) : NULL);
    json_object *temperature = json_object_new_object();
    json_object_object_add(temperature, "threshold_mc", o->max_temp_mc ? json_object_new_uint64(o->max_temp_mc) : NULL);
    json_object_object_add(temperature, "polls", json_object_new_uint64(thermal.polls));
    json_object_object_add(temperature, "valid_readings", json_object_new_uint64(thermal.readings));
    json_object_object_add(temperature, "missing_readings", json_object_new_uint64(thermal.missing));
    json_object_object_add(temperature, "maximum_mc", thermal.source ? json_object_new_int64((int64_t)thermal.highest.value) : NULL);
    json_object_object_add(temperature, "maximum_source", thermal.source ? json_object_new_string(thermal.source) : NULL);
    json_object_object_add(meta, "thermal_guard", temperature);
    json_object_object_add(meta, "worker_memory_before", memory_json(&before));
    json_object_object_add(meta, "worker_memory_prepared", begun ? memory_json(&with_buffer) : NULL);
    json_object_object_add(meta, "worker_memory_after_release", memory_json(&residual));
    json_object_object_add(meta, "collector_costs", costs_json(inv, costs));
    free(costs);
    if (s->wayland) {
        json_object *activity = json_object_new_object();
        json_object_object_add(activity, "pid", work.pid > 0 ? json_object_new_int64(work.pid) : NULL);
        json_object_object_add(activity, "windows_created_including_warmup", json_object_new_uint64(work.report.windows));
        json_object_object_add(activity, "frame_callbacks_including_warmup", json_object_new_uint64(work.report.frame_callbacks));
        json_object_object_add(activity, "missed_actions", json_object_new_uint64(work.report.missed_actions));
        json_object_object_add(activity, "buffer_width", json_object_new_uint64(work.report.width));
        json_object_object_add(activity, "buffer_height", json_object_new_uint64(work.report.height));
        json_object_object_add(activity, "error", work.report.error ?
                               json_object_new_string(strerror(work.report.error)) : NULL);
        json_object_object_add(activity, "report_received", json_object_new_boolean(work.reported));
        json_object_object_add(activity, "lifetime_rusage", rusage_json(work.reaped ? &work.usage : NULL));
        json_object_object_add(meta, "workload", activity);
    }
    if (write_json(dir, "scenario_metadata.json", meta) < 0) result = FAILURE;
    json_object_put(meta);
    return result;
}

static uint64_t file_bytes;

static int file_size(const char *path, const struct stat *st, int type, struct FTW *where)
{
    (void)path;
    (void)where;
    if (type == FTW_F) file_bytes += (uint64_t)st->st_size;
    return type == FTW_NS || type == FTW_DNR;
}

static uint64_t tree_size(const char *path)
{
    file_bytes = 0;
    return nftw(path, file_size, 12, FTW_PHYS) ? UINT64_MAX : file_bytes;
}

static int write_owned_json(const char *path, const char *name, json_object *obj)
{
    int result = write_json(path, name, obj);
    json_object_put(obj);
    return result;
}

static void delta(json_object *obj, const char *name, struct reading before, struct reading after)
{
    json_object_object_add(obj, name,
        before.status == AVAILABLE && after.status == AVAILABLE &&
        before.value <= INT64_MAX && after.value <= INT64_MAX ?
        json_object_new_int64((int64_t)after.value - (int64_t)before.value) : NULL);
}

static int parent_memory(const char *path, const struct process_memory *before,
                         const struct process_memory *after, const struct process_memory *settled,
                         uint64_t cooldown, pid_t pid, int status, bool reaped,
                         const struct rusage *parent_first, const struct rusage *parent_last,
                         const struct rusage *child)
{
    json_object *obj = json_object_new_object();
    json_object_object_add(obj, "parent_pid", json_object_new_int64(getpid()));
    json_object_object_add(obj, "worker_pid", pid > 0 ? json_object_new_int64(pid) : NULL);
    json_object_object_add(obj, "worker_reaped", json_object_new_boolean(reaped));
    json_object_object_add(obj, "worker_exit_code", reaped && WIFEXITED(status) ?
                           json_object_new_int(WEXITSTATUS(status)) : NULL);
    json_object_object_add(obj, "worker_signal", reaped && WIFSIGNALED(status) ?
                           json_object_new_int(WTERMSIG(status)) : NULL);
    json_object_object_add(obj, "parent_rusage_before", rusage_json(parent_first));
    json_object_object_add(obj, "parent_rusage_after", rusage_json(parent_last));
    json_object_object_add(obj, "reaped_worker_subtree_rusage", rusage_json(child));
    json_object_object_add(obj, "parent_before", memory_json(before));
    json_object_object_add(obj, "parent_after_worker_exit", memory_json(after));
    json_object_object_add(obj, "parent_after_cooldown", memory_json(settled));
    json_object_object_add(obj, "actual_cooldown_ns", json_object_new_uint64(cooldown));
    delta(obj, "residual_rss_delta_bytes", before->rss, settled->rss);
    delta(obj, "residual_pss_delta_bytes", before->pss, settled->pss);
    delta(obj, "residual_uss_delta_bytes", before->uss, settled->uss);
    delta(obj, "residual_fds_delta", before->fds, settled->fds);
    delta(obj, "residual_threads_delta", before->threads, settled->threads);
    bool available = before->uss.status == AVAILABLE && settled->uss.status == AVAILABLE;
    json_object_object_add(obj, "private_memory_increased", available ?
                           json_object_new_boolean(settled->uss.value > before->uss.value) : NULL);
    json_object_object_add(obj, "interpretation", json_object_new_string(
        "Рост USS служит сигналом для проверки повторяемости. RSS зависит от аллокатора и резидентности страниц."));
    return write_owned_json(path, "memory_lifecycle.json", obj);
}

static void one_run(struct sequence *seq, const struct options *o, const struct scenario *s,
                    const char *phase, unsigned repetition)
{
    char scenarios_dir[PATH_MAX], scenario_dir[PATH_MAX], path[PATH_MAX], number[48];
    snprintf(number, sizeof(number), "run_%03u", repetition);
    if (!append_path(scenarios_dir, seq->root, "scenarios") ||
        !append_path(scenario_dir, scenarios_dir, phase) ||
        (mkdir(scenario_dir, 0700) < 0 && errno != EEXIST) ||
        !append_path(path, scenario_dir, number)) {
        ++seq->failed;
        return;
    }
    int prepared = checkpoint_prepare(path, seq->resume);
    if (prepared != 0) {
        if (prepared == 1) ++seq->completed;
        else if (prepared == 2) ++seq->skipped;
        else ++seq->failed;
        return;
    }
    if (sync_directory(scenario_dir) < 0 || sync_directory(scenarios_dir) < 0) {
        ++seq->failed;
        return;
    }
    const char *reason;
    enum status availability = scenario_status(seq->inventory, s, &reason);
    uint64_t slots = o->calibration == CAL_CONTROL ? 1 : (o->duration - 1) / o->interval + 1;
    if (availability == AVAILABLE && o->require_tty && seq->inventory->compositor > 0) {
        availability = TEMPORARILY_UNAVAILABLE;
        reason = "Для TTY требуется запуск вне исследуемой графической сессии";
    }
    if (availability == AVAILABLE && ((o->pid > 0 && seq->inventory->compositor != o->pid) ||
        (o->compositor[0] && strcmp(o->compositor, seq->inventory->compositor_name)))) {
        availability = TEMPORARILY_UNAVAILABLE;
        reason = "Указанный процесс композитора не идентифицирован";
    }
    if (availability == AVAILABLE &&
        (slots > SIZE_MAX || disk_estimate(seq->inventory, o, slots) > seq->remaining)) {
        availability = TEMPORARILY_UNAVAILABLE;
        reason = "Запрошенная длительность и частота превышают доступный лимит экспорта";
    }
    if (availability != AVAILABLE) {
        json_object *meta = status_json(availability, reason);
        json_object_object_add(meta, "result", json_object_new_string("skipped"));
        if (write_owned_json(path, "scenario_metadata.json", meta) < 0 ||
            checkpoint_commit(path, "skipped") < 0) ++seq->failed;
        else ++seq->skipped;
        fprintf(stderr, "%s #%u: пропуск — %s\n", phase, repetition, reason);
    } else {
        struct process_memory before, after, settled;
        struct rusage parent_first, parent_last, child;
        bool parent_first_ok = getrusage(RUSAGE_SELF, &parent_first) == 0;
        uint64_t available = available_memory();
        memory_snapshot(getpid(), &before);
        pid_t parent = getpid();
        pid_t pid = fork();
        if (pid == 0) {
            if (setpgid(0, 0) < 0) _exit(FAILURE);
            if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != parent) _exit(FAILURE);
            uint64_t budget = worker_budget(o, s->wayland);
            if (guard_memory(budget, o->inherited_address_limit) < 0) _exit(FAILURE);
            struct identity id = {seq->run_id, phase, repetition};
            _exit(worker(path, id, o, (struct inventory *)seq->inventory, s, (size_t)slots, available, parent));
        }
        if (pid > 0) setpgid(pid, pid);
        int status = 0;
        bool reaped = pid > 0 && reap(pid, &status, false, &child) == 0;
        if (reaped && WIFEXITED(status) && WEXITSTATUS(status) == THERMAL_STOP)
            seq->thermal_stop = true;
        if (reaped && (!WIFEXITED(status) || WEXITSTATUS(status) == FAILURE)) {
            int orphan;
            while ((orphan = waitpid(-pid, NULL, WNOHANG)) > 0) {}
            if (orphan == 0) {
                kill(-pid, SIGKILL);
                do { orphan = waitpid(-pid, NULL, 0); } while (orphan > 0 || (orphan < 0 && errno == EINTR));
            }
        }
        memory_snapshot(getpid(), &after);
        uint64_t start = monotonic_ns();
        if (!stopped && !seq->thermal_stop && reaped && WIFEXITED(status) && WEXITSTATUS(status) != SKIPPED)
            wait_until(start + o->cooldown);
        uint64_t cooldown = monotonic_ns() - start;
        memory_snapshot(getpid(), &settled);
        bool parent_last_ok = getrusage(RUSAGE_SELF, &parent_last) == 0;
        int lifecycle = parent_memory(path, &before, &after, &settled, cooldown, pid, status, reaped,
            parent_first_ok ? &parent_first : NULL, parent_last_ok ? &parent_last : NULL,
            reaped ? &child : NULL);
        if (reaped && WIFEXITED(status) && WEXITSTATUS(status) == SUCCESS && lifecycle == 0 &&
            checkpoint_commit(path, "completed") == 0) {
            ++seq->completed;
            fprintf(stderr, "%s #%u: сохранён\n", phase, repetition);
        } else if (reaped && WIFEXITED(status) && WEXITSTATUS(status) == SKIPPED && lifecycle == 0 &&
                   checkpoint_commit(path, "skipped") == 0) {
            ++seq->skipped;
            fprintf(stderr, "%s #%u: пропуск, см. метаданные\n", phase, repetition);
        } else {
            ++seq->failed;
            fprintf(stderr, "%s #%u: %s\n", phase, repetition, stopped ? "прерван" : "ошибка");
        }
    }
    uint64_t used = tree_size(path);
    seq->remaining = used < seq->remaining ? seq->remaining - used : 0;
}

static int metadata(const char *root, const struct options *o, const struct inventory *inv,
                    json_object *storage)
{
    if (write_json(root, "hardware.json", inv->hardware) < 0 ||
        write_json(root, "software.json", inv->software) < 0 ||
        write_json(root, "display.json", inv->display) < 0 ||
        write_owned_json(root, "capabilities.json", capabilities_json(inv, o)) < 0 ||
        write_owned_json(root, "metric_schema.json", schema_json(inv)) < 0) return -1;
    json_object *config = json_object_new_object();
    json_object_object_add(config, "output_storage", json_object_get(storage));
    json_object_object_add(config, "mode", json_object_new_string(mode_name(o->mode)));
    json_object_object_add(config, "duration_ns", json_object_new_uint64(o->duration));
    json_object_object_add(config, "interval_ns", json_object_new_uint64(o->interval));
    json_object_object_add(config, "warmup_ns", json_object_new_uint64(o->warmup));
    json_object_object_add(config, "cooldown_ns", json_object_new_uint64(o->cooldown));
    json_object_object_add(config, "repeat", json_object_new_int64(o->repeat));
    json_object_object_add(config, "total_address_space_limit_bytes", json_object_new_uint64(o->memory));
    json_object_object_add(config, "parent_address_limit_bytes", json_object_new_uint64(o->memory / 4));
    json_object_object_add(config, "output_limit_bytes", json_object_new_uint64(o->output_limit));
    json_object_object_add(config, "scenario", json_object_new_string(o->calibration ? "calibration" :
                           o->all ? "all" : o->scenario));
    if (o->mode == DEEP) {
        json_object_object_add(config, "profile", json_object_new_string(o->profile));
        json_object_object_add(config, "profile_scope", json_object_new_string(o->system_profile ? "system" : "thread"));
        json_object_object_add(config, "trace_buffer_bytes", json_object_new_uint64(o->trace_bytes));
        json_object_object_add(config, "trace_ring_pages", json_object_new_uint64(o->trace_pages));
    }
    json_object_object_add(config, "workload_address_space_budget_bytes", json_object_new_uint64(o->workload_memory));
    json_object_object_add(config, "thermal_limit_mc", o->max_temp_mc ? json_object_new_uint64(o->max_temp_mc) : NULL);
    json_object_object_add(config, "inherited_address_space_limit_bytes",
        o->inherited_address_limit == UINT64_MAX ? NULL : json_object_new_uint64(o->inherited_address_limit));
#if defined(__SANITIZE_ADDRESS__)
    json_object_object_add(config, "address_space_limit_enforced", json_object_new_boolean(false));
#else
    json_object_object_add(config, "address_space_limit_enforced", json_object_new_boolean(true));
#endif
    struct stat executable;
    if (stat("/proc/self/exe", &executable) == 0)
        json_object_object_add(config, "executable_bytes", json_object_new_uint64((uint64_t)executable.st_size));
    return write_owned_json(root, "benchmark_config.json", config);
}

int benchmark_run(const struct options *o, struct inventory *inv)
{
    char root[PATH_MAX], dirs[PATH_MAX];
    bool resume = o->resume_fd >= 0;
    const char *output = resume ? o->resume : o->output;
    if (!resume && mkdir(output, 0700) < 0 && errno != EEXIST) { perror(output); return 1; }
    bool allowed;
    json_object *storage = storage_info(output, &allowed);
    if (!allowed) {
        fprintf(stderr, "%s: %s\n", output,
            json_object_get_string(json_object_object_get(storage, "reason")));
        json_object_put(storage);
        return 1;
    }
    if (prctl(PR_SET_CHILD_SUBREAPER, 1) < 0) {
        perror("PR_SET_CHILD_SUBREAPER");
        json_object_put(storage);
        return 1;
    }
    int lock = o->resume_fd;
    if (resume) strcpy(root, o->resume);
    else if (!append_path(root, output, "waybench-XXXXXX") || !mkdtemp(root) ||
             (lock = open(root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0 ||
             flock(lock, LOCK_EX | LOCK_NB) < 0) {
        perror("Каталог эксперимента");
        json_object_put(storage);
        return 1;
    }
    bool saved = append_path(dirs, root, "scenarios") &&
        (resume || (mkdir(dirs, 0700) == 0 && metadata(root, o, inv, storage) == 0)) &&
        checkpoint_plan(root, o, inv, resume) == 0;
    json_object_put(storage);
    if (!saved) {
        fprintf(stderr, "План или метаданные эксперимента не подтверждены. Каталог: %s\n", root);
        if (!resume) close(lock);
        return 1;
    }
    fprintf(stderr, "Каталог эксперимента: %s\n", root);
    if (resume) wait_until(monotonic_ns() + o->cooldown);
    const char *run_id = strrchr(root, '/') + 1;
    uint64_t initial = tree_size(root);
    struct sequence seq = {.inventory = inv, .root = root, .run_id = run_id, .resume = resume,
        .remaining = initial < o->output_limit ? o->output_limit - initial : 0};
    /* Резервируем место для манифеста, контрольных сумм и итогового JSON. */
    seq.remaining = seq.remaining > 64 * 1024 ? seq.remaining - 64 * 1024 : 0;
    if (o->calibration) {
        static const char *const names[] = {"", "cal_control", "cal_empty", "cal_light", "cal_standard"};
        for (unsigned repetition = 1; repetition <= o->repeat && !stopped && !seq.thermal_stop; ++repetition) {
            for (int step = CAL_CONTROL; step <= CAL_STANDARD && !stopped && !seq.thermal_stop; ++step) {
                struct options stage = *o;
                stage.calibration = (enum calibration)step;
                stage.mode = step == CAL_STANDARD ? STANDARD : LIGHT;
                one_run(&seq, &stage, &scenarios[0], names[step], repetition);
            }
        }
    } else {
        for (size_t i = 0; i < scenario_count && !stopped && !seq.thermal_stop; ++i) {
            if ((!o->all && strcmp(o->scenario, scenarios[i].id)) ||
                (o->all && !strcmp(scenarios[i].id, "baseline"))) continue;
            for (unsigned repetition = 1; repetition <= o->repeat && !stopped && !seq.thermal_stop; ++repetition)
                one_run(&seq, o, &scenarios[i], scenarios[i].id, repetition);
        }
    }
    json_object *summary = json_object_new_object();
    json_object_object_add(summary, "run_id", json_object_new_string(run_id));
    json_object_object_add(summary, "completed", json_object_new_uint64(seq.completed));
    json_object_object_add(summary, "skipped", json_object_new_uint64(seq.skipped));
    json_object_object_add(summary, "failed", json_object_new_uint64(seq.failed));
    json_object_object_add(summary, "interrupted", json_object_new_boolean(stopped != 0));
    json_object_object_add(summary, "thermal_stop", json_object_new_boolean(seq.thermal_stop));
    char archive_path[PATH_MAX + 32];
    snprintf(archive_path, sizeof(archive_path), "%s.tar.gz", root);
    if (resume) {
        for (unsigned attempt = 1; attempt <= 999; ++attempt) {
            snprintf(archive_path, sizeof(archive_path), "%s.resume-%03u.tar.gz", root, attempt);
            if (access(archive_path, F_OK) < 0) break;
        }
    }
    if (write_owned_json(root, "summary.json", summary) < 0 ||
        make_manifest(root, o->output_limit) < 0 ||
        make_archive_at(root, archive_path, o->output_limit) < 0) {
        fprintf(stderr, "Ошибка формирования архива. Каталог: %s\n", root);
        if (!resume) close(lock);
        return stopped ? 128 + stopped : 1;
    }
    struct stat st;
    if (stat(archive_path, &st) == 0)
        fprintf(stderr, "Размер архива: %" PRIdMAX " байт\n", (intmax_t)st.st_size);
    printf("%s\n", archive_path);
    if (!resume) close(lock);
    return stopped ? 128 + stopped : seq.failed || seq.thermal_stop || !seq.completed ? 1 : 0;
}
