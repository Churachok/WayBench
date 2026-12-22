#include "waybench.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

volatile sig_atomic_t stopped;

const char *status_name(enum status s)
{
    static const char *const names[] = {"AVAILABLE", "UNSUPPORTED", "PERMISSION_DENIED",
        "DEPENDENCY_MISSING", "TEMPORARILY_UNAVAILABLE", "READ_ERROR", "NOT_TESTED"};
    return names[s];
}

enum status status_errno(int error, bool discovered)
{
    switch (error) {
    case EACCES:
    case EPERM: return PERMISSION_DENIED;
    case ENOSYS:
    case EOPNOTSUPP: return UNSUPPORTED;
    case ENOENT:
    case ENODEV:
    case ESRCH: return discovered ? TEMPORARILY_UNAVAILABLE : UNSUPPORTED;
    case EINTR:
    case EBUSY:
    case EAGAIN: return TEMPORARILY_UNAVAILABLE;
    default: return READ_ERROR;
    }
}

bool join_path(char *out, size_t size, const char *base, const char *tail)
{
    int n = snprintf(out, size, "%s/%s", base, tail);
    if (n >= 0 && (size_t)n < size)
        return true;
    errno = ENAMETOOLONG;
    return false;
}

bool append_path(char out[PATH_MAX], const char *base, const char *tail)
{
    return join_path(out, PATH_MAX, base, tail);
}

ssize_t read_fd_text(int fd, char *out, size_t size)
{
    if (!size) { errno = EINVAL; return -1; }
    size_t used = 0;
    while (used < size - 1) {
        ssize_t n = pread(fd, out + used, size - used - 1, (off_t)used);
        if (n == 0) {
            out[used] = 0;
            return (ssize_t)used;
        }
        if (n < 0)
            return -1;
        used += (size_t)n;
    }
    char extra;
    ssize_t n = pread(fd, &extra, 1, (off_t)used);
    if (n != 0) {
        if (n > 0) errno = EOVERFLOW;
        return -1;
    }
    out[used] = 0;
    return (ssize_t)used;
}

ssize_t read_at_text(int dir, const char *path, char *out, size_t size)
{
    int fd = openat(dir, path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return -1;
    ssize_t len = read_fd_text(fd, out, size);
    int error = errno;
    close(fd);
    errno = error;
    return len;
}

bool parse_u64(const char *s, uint64_t *value)
{
    while (isspace((unsigned char)*s)) ++s;
    if (!isdigit((unsigned char)*s))
        return false;
    char *end;
    errno = 0;
    unsigned long long parsed = strtoull(s, &end, 10);
    if (errno) return false;
    while (isspace((unsigned char)*end)) ++end;
    if (*end) return false;
    *value = parsed;
    return true;
}

bool parse_i64(const char *s, int64_t *value)
{
    char *end;
    errno = 0;
    long long parsed = strtoll(s, &end, 10);
    if (s == end || errno) return false;
    while (isspace((unsigned char)*end)) ++end;
    if (*end) return false;
    *value = parsed;
    return true;
}

bool unit_signed(const char *unit)
{
    return !strcmp(unit, "mC") || !strcmp(unit, "uA");
}

bool parse_scaled(const char *s, uint64_t *value, uint64_t scale)
{
    while (isspace((unsigned char)*s)) ++s;
    if (!isdigit((unsigned char)*s)) return false;
    char *end;
    errno = 0;
    uint64_t n = strtoull(s, &end, 10);
    if (errno) return false;
    while (*end == ' ' || *end == '\t') ++end;
    if (!strncmp(end, "kB", 2) || !strncmp(end, "KiB", 3)) {
        scale = 1024;
        end += end[1] == 'B' ? 2 : 3;
    } else if (!strncmp(end, "MiB", 3)) {
        scale = MIB;
        end += 3;
    } else if (!strncmp(end, "GiB", 3)) {
        scale = 1024 * MIB;
        end += 3;
    } else if (!strncmp(end, "ns", 2)) {
        scale = 1;
        end += 2;
    } else if (*end == 'B') {
        scale = 1;
        ++end;
    }
    while (isspace((unsigned char)*end)) ++end;
    if (*end || scale == 0 || n > UINT64_MAX / scale) return false;
    *value = n * scale;
    return true;
}

enum status read_counter(const char *text, const char *key, uint64_t scale, uint64_t *result)
{
    size_t key_len = strlen(key);
    while (*text) {
        const char *end = strchr(text, '\n');
        size_t len = end ? (size_t)(end - text) : strlen(text);
        if (len > key_len && !memcmp(text, key, key_len) &&
            (text[key_len] == ':' || isspace((unsigned char)text[key_len]))) {
            size_t n = len - key_len - 1;
            char token[128];
            if (n >= sizeof(token)) return READ_ERROR;
            memcpy(token, text + key_len + 1, n);
            token[n] = 0;
            return parse_scaled(token, result, scale) ? AVAILABLE : READ_ERROR;
        }
        if (!end) break;
        text = end + 1;
    }
    return UNSUPPORTED;
}

bool find_counter(const char *text, const char *key, uint64_t scale, uint64_t *result)
{
    return read_counter(text, key, scale, result) == AVAILABLE;
}

bool parse_proc_stat(const char *text, uint64_t fields[50])
{
    const char *end_name = strrchr(text, ')');
    if (!end_name || end_name[1] != ' ' || !end_name[2] || end_name[3] != ' ')
        return false;
    const char *s = end_name + 4;
    for (size_t i = 0; i < 50; ++i) {
        while (*s == ' ' || *s == '\t') ++s;
        if (!*s || *s == '\n') return i >= 21;
        char *end;
        errno = 0;
        if (*s == '-') {
            long long value = strtoll(s, &end, 10);
            fields[i] = (uint64_t)value;
        } else {
            fields[i] = strtoull(s, &end, 10);
        }
        if (s == end || errno || (*end && !isspace((unsigned char)*end)))
            return false;
        s = end;
    }
    return true;
}

struct reading read_number(const char *path)
{
    char text[256];
    struct reading r = {0, READ_ERROR};
    if (read_at_text(AT_FDCWD, path, text, sizeof(text)) < 0)
        r.status = status_errno(errno, false);
    else if (parse_u64(text, &r.value))
        r.status = AVAILABLE;
    return r;
}

uint64_t monotonic_ns(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) < 0) return 0;
    return (uint64_t)t.tv_sec * NS_PER_SEC + (uint64_t)t.tv_nsec;
}

int wait_until(uint64_t deadline)
{
    struct timespec ts = {(time_t)(deadline / NS_PER_SEC), (long)(deadline % NS_PER_SEC)};
    int error;
    do {
        if (stopped) return EINTR;
        error = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
    } while (error == EINTR);
    return error;
}

static void stop_handler(int sig)
{
    stopped = sig;
}

void install_signals(void)
{
    struct sigaction action = {.sa_handler = stop_handler};
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    signal(SIGPIPE, SIG_IGN);
}

static struct reading counter_at(const char *text, const char *key, enum status fallback)
{
    uint64_t value;
    if (fallback != AVAILABLE) return (struct reading){0, fallback};
    enum status parsed = read_counter(text, key, 1, &value);
    return (struct reading){parsed == AVAILABLE ? value : 0, parsed};
}

void memory_snapshot(pid_t pid, struct process_memory *out)
{
    char path[80], text[16384];
    snprintf(path, sizeof(path), "/proc/%jd", (intmax_t)pid);
    int dir = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int open_error = errno;
    enum status s = dir < 0 ? status_errno(open_error, true) : AVAILABLE;
    if (dir >= 0 && read_at_text(dir, "status", text, sizeof(text)) < 0)
        s = status_errno(errno, true);
    out->rss = counter_at(text, "VmRSS", s);
    out->vss = counter_at(text, "VmSize", s);
    out->peak = counter_at(text, "VmHWM", s);
    out->threads = counter_at(text, "Threads", s);
    s = dir < 0 ? status_errno(open_error, true) : AVAILABLE;
    if (dir >= 0 && read_at_text(dir, "smaps_rollup", text, sizeof(text)) < 0)
        s = status_errno(errno, false);
    if (s == AVAILABLE) {
        struct reading exact_rss = counter_at(text, "Rss", s);
        if (exact_rss.status == AVAILABLE) out->rss = exact_rss;
    }
    out->pss = counter_at(text, "Pss", s);
    struct reading clean = counter_at(text, "Private_Clean", s);
    struct reading dirty = counter_at(text, "Private_Dirty", s);
    out->uss = clean.status == AVAILABLE && dirty.status == AVAILABLE &&
        clean.value <= UINT64_MAX - dirty.value
        ? (struct reading){clean.value + dirty.value, AVAILABLE}
        : (struct reading){0, clean.status != AVAILABLE ? clean.status :
                           dirty.status != AVAILABLE ? dirty.status : READ_ERROR};
    out->fds = (struct reading){0, s};
    int fd = dir < 0 ? -1 : openat(dir, "fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int fd_error = dir < 0 ? open_error : errno;
    DIR *fds = fd < 0 ? NULL : fdopendir(fd);
    if (fd >= 0 && !fds) {
        fd_error = errno;
        close(fd);
    }
    if (fds) {
        uint64_t count = 0;
        for (;;) {
            errno = 0;
            struct dirent *entry = readdir(fds);
            if (!entry) break;
            if (entry->d_name[0] != '.') ++count;
        }
        if (!errno)
            out->fds = (struct reading){pid == getpid() && count >= 2 ? count - 2 : count,
                                        AVAILABLE};
        else out->fds.status = status_errno(errno, true);
        closedir(fds);
    } else out->fds.status = status_errno(fd_error, true);
    if (dir >= 0) close(dir);
}

json_object *memory_json(const struct process_memory *m)
{
    const struct reading entries[] = {m->rss, m->pss, m->uss, m->vss, m->peak, m->threads, m->fds};
    const char *names[] = {"rss_bytes", "pss_bytes", "uss_bytes", "vss_bytes",
                           "peak_rss_bytes", "threads", "fds"};
    json_object *obj = json_object_new_object();
    for (size_t i = 0; i < ARRAY_LEN(names); ++i) {
        json_object *item = status_json(entries[i].status, NULL);
        json_object_object_add(item, "value", entries[i].status == AVAILABLE ?
                               json_object_new_uint64(entries[i].value) : NULL);
        json_object_object_add(obj, names[i], item);
    }
    return obj;
}

uint64_t available_memory(void)
{
    char text[8192];
    uint64_t available = 0;
    if (read_at_text(AT_FDCWD, "/proc/meminfo", text, sizeof(text)) >= 0)
        find_counter(text, "MemAvailable", 1, &available);

    /* Ограничение cgroup учитывается по всей видимой иерархии v2. */
    char group[PATH_MAX];
    if (read_at_text(AT_FDCWD, "/proc/self/cgroup", text, sizeof(text)) < 0 ||
        strncmp(text, "0::/", 4)) return available;
    text[strcspn(text, "\n")] = 0;
    if (strstr(text, "/../") || !append_path(group, "/sys/fs/cgroup", text + 4))
        return available;
    for (;;) {
        char limit[PATH_MAX], usage[PATH_MAX];
        if (!append_path(limit, group, "memory.max") ||
            !append_path(usage, group, "memory.current")) break;
        struct reading max = read_number(limit), current = read_number(usage);
        if (max.status == AVAILABLE && current.status == AVAILABLE) {
            uint64_t left = max.value > current.value ? max.value - current.value : 0;
            if (left < available) available = left;
        }
        char *slash = strrchr(group, '/');
        if (strlen(group) <= strlen("/sys/fs/cgroup") || !slash) break;
        *slash = 0;
    }
    return available;
}

int write_json(const char *dir, const char *name, json_object *obj)
{
    char path[PATH_MAX], temporary[PATH_MAX];
    if (!obj || !append_path(path, dir, name)) return -1;
    int n = snprintf(temporary, sizeof(temporary), "%s.tmp.XXXXXX", path);
    if (n < 0 || (size_t)n >= sizeof(temporary)) return -1;
    int fd = mkostemp(temporary, O_CLOEXEC);
    if (fd < 0) return -1;
    FILE *file = fdopen(fd, "w");
    if (!file) {
        close(fd);
        unlink(temporary);
        return -1;
    }
    const char *json = json_object_to_json_string_ext(obj, JSON_C_TO_STRING_PRETTY);
    bool ok = json && fprintf(file, "%s\n", json) >= 0 && fflush(file) == 0 && fsync(fd) == 0;
    if (fclose(file) != 0) ok = false;
    if (ok && rename(temporary, path) == 0) return sync_directory(dir);
    unlink(temporary);
    return -1;
}

int sync_directory(const char *path)
{
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -1;
    int result = fsync(fd);
    int error = errno;
    close(fd);
    errno = error;
    return result;
}

bool get_process_identity(pid_t pid, uint64_t *start, char name[NAME_LEN])
{
    char path[80], text[4096];
    uint64_t fields[50] = {0};
    snprintf(path, sizeof(path), "/proc/%jd/stat", (intmax_t)pid);
    if (read_at_text(AT_FDCWD, path, text, sizeof(text)) < 0 ||
        !parse_proc_stat(text, fields)) return false;
    const char *begin = strchr(text, '(');
    const char *end = strrchr(text, ')');
    if (!begin || end <= begin) return false;
    size_t n = (size_t)(end - begin - 1);
    if (n >= NAME_LEN) n = NAME_LEN - 1;
    memcpy(name, begin + 1, n);
    name[n] = 0;
    *start = fields[18];
    return true;
}

bool same_process(pid_t pid, uint64_t start)
{
    uint64_t current;
    char name[NAME_LEN];
    return pid > 0 && get_process_identity(pid, &current, name) && current == start;
}

json_object *read_kernel_text(const char *path)
{
    char text[4096];
    if (read_at_text(AT_FDCWD, path, text, sizeof(text)) < 0) return NULL;
    text[strcspn(text, "\n")] = 0;
    return json_object_new_string(text);
}

json_object *status_json(enum status s, const char *reason)
{
    json_object *obj = json_object_new_object();
    json_object_object_add(obj, "status", json_object_new_string(status_name(s)));
    if (reason) json_object_object_add(obj, "reason", json_object_new_string(reason));
    return obj;
}

void *grow_array(void *old, size_t *capacity, size_t element_size, size_t needed)
{
    if (needed <= *capacity) return old;
    if (!element_size || needed > SIZE_MAX / element_size) return NULL;
    size_t next = *capacity > SIZE_MAX / 2 ? needed : *capacity ? *capacity * 2 : 8;
    if (next < needed) next = needed;
    if (next > SIZE_MAX / element_size) return NULL;
    void *new = realloc(old, next * element_size);
    if (new) *capacity = next;
    return new;
}

uint64_t address_limit(void)
{
    struct rlimit limit;
    if (getrlimit(RLIMIT_AS, &limit) < 0) return 0;
    return limit.rlim_cur == RLIM_INFINITY ? UINT64_MAX : (uint64_t)limit.rlim_cur;
}

int guard_memory(uint64_t max_bytes, uint64_t inherited_limit)
{
#if defined(__SANITIZE_ADDRESS__)
    /* AddressSanitizer резервирует большое теневое адресное пространство. */
    (void)max_bytes;
    (void)inherited_limit;
    return 0;
#else
    if (max_bytes > inherited_limit) max_bytes = inherited_limit;
    struct rlimit limit;
    if (!max_bytes || getrlimit(RLIMIT_AS, &limit) < 0) return -1;
    char text[8192];
    uint64_t size;
    if (read_at_text(AT_FDCWD, "/proc/self/status", text, sizeof(text)) >= 0 &&
        find_counter(text, "VmSize", 1, &size) && size >= max_bytes) {
        errno = ENOMEM;
        return -1;
    }
    limit.rlim_cur = limit.rlim_max == RLIM_INFINITY || max_bytes <= (uint64_t)limit.rlim_max ?
                     (rlim_t)max_bytes : limit.rlim_max;
    return setrlimit(RLIMIT_AS, &limit);
#endif
}
