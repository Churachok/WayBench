#include "collector.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <sys/wait.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void file_probe(struct collector *, struct run_sample *);
static void file_init(struct collector *);
static void file_sample(struct collector *, struct run_sample *);
static void file_reset(struct collector *);
static void file_destroy(struct collector *);

static const struct collector_ops file_ops = {
    file_probe, file_init, file_sample, file_reset, file_destroy
};

struct collector *source_add(struct inventory *inv, enum parser parser, enum mode mode,
                            const char *path, const char *device, const char *label)
{
    if (inv->failed) return NULL;
    void *next = grow_array(inv->sources, &inv->capacity, sizeof(*inv->sources), inv->count + 1);
    if (!next) {
        inv->failed = true;
        return NULL;
    }
    inv->sources = next;
    struct collector *c = &inv->sources[inv->count++];
    *c = (struct collector){.fd = -1, .parser = parser, .minimum = mode,
        .path = strdup(path), .device = strdup(device), .label = strdup(label),
        .ops = parser == PERF ? &perf_ops : parser == NVML ? &nvml_ops : &file_ops,
        .cpu = -1, .availability = NOT_TESTED};
    if (!c->path || !c->device || !c->label) inv->failed = true;
    return inv->failed ? NULL : c;
}

void field_add(struct inventory *inv, struct collector *c, const char *key,
               const char *name, const char *unit, uint64_t scale)
{
    if (!c || inv->failed) return;
    if (strlen(key) >= NAME_LEN || strlen(name) >= NAME_LEN) {
        inv->failed = true;
        return;
    }
    void *next = grow_array(c->fields, &c->capacity, sizeof(*c->fields), c->count + 1);
    if (!next) {
        inv->failed = true;
        return;
    }
    c->fields = next;
    struct field *f = &c->fields[c->count++];
    *f = (struct field){.unit = unit, .scale = scale, .availability = NOT_TESTED};
    strcpy(f->key, key);
    strcpy(f->name, name);
}

static void fill(struct reading *out, size_t count, enum status s)
{
    for (size_t i = 0; i < count; ++i) out[i] = (struct reading){0, s};
}

static void cpu_values(const char *text, struct collector *c, struct reading *out)
{
    const char *line = text;
    for (size_t i = 0; i + 8 < c->count; i += 9) {
        size_t len = strlen(c->fields[i].key);
        while (!strncmp(line, "cpu", 3)) {
            const char *next = strchr(line, '\n');
            if (!strncmp(line, c->fields[i].key, len) && line[len] == ' ') {
                const char *cursor = line + len + 1;
                for (size_t j = 0; j < 8; ++j) {
                    char *end;
                    errno = 0;
                    while (*cursor == ' ' || *cursor == '\t') ++cursor;
                    if (!isdigit((unsigned char)*cursor) || errno) break;
                    uint64_t v = strtoull(cursor, &end, 10);
                    if (errno) break;
                    out[i + j] = (struct reading){v, AVAILABLE};
                    cursor = end;
                }
                line = next ? next + 1 : "";
                break;
            }
            if (strcmp(c->fields[i].key, "cpu")) {
                char *end;
                long current = strtol(line + 3, &end, 10);
                if (end != line + 3 && current > strtol(c->fields[i].key + 3, NULL, 10))
                    break;
            }
            line = next ? next + 1 : "";
        }
        uint64_t total = 0, busy = 0;
        bool valid = true;
        for (size_t j = 0; j < 8; ++j) {
            uint64_t now = out[i + j].value;
            if (out[i + j].status != AVAILABLE || now > UINT64_MAX - total) {
                valid = false;
                break;
            }
            total += now;
            if (j != 3 && j != 4) busy += now;
        }
        if (!valid) continue;
        /* Храним абсолютные суммы; проценты вычисляет экспорт после прогона. */
        out[i + 8] = (struct reading){busy, AVAILABLE};
    }
}

static void process_values(const char *text, struct collector *c, struct reading *out)
{
    uint64_t raw[50] = {0};
    if (!parse_proc_stat(text, raw)) {
        fill(out, c->count, READ_ERROR);
        return;
    }
    if (c->aux && raw[18] != c->aux) {
        fill(out, c->count, TEMPORARILY_UNAVAILABLE);
        return;
    }
    for (size_t i = 0; i < c->count; ++i) {
        size_t index = (size_t)strtoul(c->fields[i].key, NULL, 10) - 4;
        if (index >= ARRAY_LEN(raw) || !c->fields[i].scale || raw[index] > UINT64_MAX / c->fields[i].scale)
            out[i].status = READ_ERROR;
        else out[i] = (struct reading){raw[index] * c->fields[i].scale, AVAILABLE};
    }
}

static void psi_values(const char *text, struct collector *c, struct reading *out)
{
    for (size_t i = 0; i < c->count; ++i) {
        const char *line = text;
        size_t size = strlen(c->fields[i].key);
        while (*line && (strncmp(line, c->fields[i].key, size) || line[size] != ' ')) {
            const char *end = strchr(line, '\n');
            line = end ? end + 1 : "";
        }
        if (!*line) continue;
        const char *end = strchr(line, '\n');
        const char *total = strstr(line, " total=");
        if (!total || (end && total > end)) continue;
        if (!isdigit((unsigned char)total[7])) { out[i].status = READ_ERROR; continue; }
        char *end_value;
        errno = 0;
        uint64_t v = strtoull(total + 7, &end_value, 10);
        if (!errno && end_value != total + 7 && (end_value == end || !*end_value))
            out[i] = (struct reading){v, AVAILABLE};
        else out[i].status = READ_ERROR;
    }
}

static void numeric_values(const char *text, struct collector *c, struct reading *out)
{
    uint64_t v = 0;
    int64_t signed_value;
    bool valid;
    if (unit_signed(c->fields[0].unit)) {
        valid = parse_i64(text, &signed_value);
        if (valid) v = (uint64_t)signed_value;
    } else valid = parse_scaled(text, &v, c->fields[0].scale);
    if (valid) {
        out[0] = (struct reading){v, AVAILABLE};
        if (c->count > 1) {
            out[1].status = NOT_TESTED;
            if (c->history[2] && c->history[2] < c->history[1]) {
                uint64_t previous = c->history[0];
                if (c->range && (previous > c->range || v > c->range))
                    out[1].status = READ_ERROR;
                else if (v >= previous)
                    out[1] = (struct reading){v - previous, AVAILABLE};
                else if (c->range)
                    out[1].status = TEMPORARILY_UNAVAILABLE;
                else
                    out[1].status = READ_ERROR;
                if (c->count > 2)
                    out[2] = (struct reading){v < previous && c->range && previous <= c->range &&
                                              v <= c->range, AVAILABLE};
            } else if (c->count > 2) out[2].status = NOT_TESTED;
            c->history[0] = v;
            c->history[2] = c->history[1];
        }
    } else {
        c->history[2] = 0;
        fill(out, c->count, READ_ERROR);
    }
}

static void file_init(struct collector *c)
{
    if (c->runtime_path && gpu_suspended(c->runtime_path)) {
        c->error = EAGAIN;
        return;
    }
    c->fd = open(c->path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    c->error = c->fd < 0 ? errno : 0;
}

static void file_destroy(struct collector *c)
{
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
}

static void file_reset(struct collector *c)
{
    c->last_sample = 0;
    memset(c->history, 0, sizeof(c->history));
}

static void file_sample(struct collector *c, struct run_sample *sample)
{
    struct reading *out = sample->values + c->offset;
    fill(out, c->count, NOT_TESTED);
    if (c->period && c->last_sample && sample->timestamp - c->last_sample < c->period)
        return;
    ssize_t len = c->fd < 0 ? -1 : read_fd_text(c->fd, sample->scratch, sample->scratch_size);
    if (len < 0) {
        int error = c->fd < 0 ? c->error : errno;
        fill(out, c->count, status_errno(error, c->availability == AVAILABLE || c->pid > 0));
        c->last_sample = sample->timestamp;
        c->history[2] = 0;
        return;
    }
    fill(out, c->count, UNSUPPORTED);
    const char *text = sample->scratch;
    switch (c->parser) {
    case CPU_STAT:
        cpu_values(text, c, out);
        break;
    case PROCESS_STAT:
        process_values(text, c, out);
        break;
    case NUMERIC:
        c->history[1] = sample->timestamp;
        numeric_values(text, c, out);
        break;
    case PSI:
        psi_values(text, c, out);
        break;
    case DRM_FDINFO: {
        uint64_t id;
        if (!find_counter(text, "drm-client-id", 1, &id) || id != c->aux) {
            fill(out, c->count, TEMPORARILY_UNAVAILABLE);
            break;
        }
        for (size_t i = 0; i < c->count; ++i)
            out[i].status = read_counter(text, c->fields[i].key, c->fields[i].scale, &out[i].value);
        break;
    }
    case KEY_VALUE:
        for (size_t i = 0; i < c->count; ++i)
            out[i].status = read_counter(text, c->fields[i].key, c->fields[i].scale, &out[i].value);
        break;
    case PERF:
    case NVML:
        break;
    }
    c->last_sample = sample->timestamp;
}

static void file_probe(struct collector *c, struct run_sample *sample)
{
    file_reset(c);
    file_init(c);
    file_sample(c, sample);
    int error = c->error;
    file_destroy(c);
    struct reading *readings = sample->values + c->offset;
    c->availability = c->count ? readings[0].status : UNSUPPORTED;
    for (size_t i = 0; i < c->count; ++i)
        if (readings[i].status == AVAILABLE) c->availability = AVAILABLE;
    if (c->runtime_path && error == EAGAIN)
        snprintf(c->reason, sizeof(c->reason), "GPU находится в runtime suspend");
    else if (error) snprintf(c->reason, sizeof(c->reason), "%s", strerror(error));
    else if (c->availability != AVAILABLE)
        snprintf(c->reason, sizeof(c->reason), "Интерфейс не вернул ожидаемые поля");
    if (c->parser == NUMERIC && readings[0].status == AVAILABLE)
        for (size_t i = 1; i < c->count; ++i) readings[i].status = AVAILABLE;
}

static void isolated_probe(struct collector *c, struct run_sample *sample,
                           uint64_t budget, uint64_t ambient)
{
    struct message {
        struct reading values[WB_NVML_FIELDS];
        enum status status;
        char reason[160];
    } message = {0};
    int pipefd[2];
    if (c->count != ARRAY_LEN(message.values) || pipe2(pipefd, O_CLOEXEC) < 0) goto failed;
    pid_t pid = fork();
    if (pid == 0) {
        close(pipefd[0]);
        if (guard_memory(budget, ambient) < 0) _exit(1);
        c->ops->probe(c, sample);
        memcpy(message.values, sample->values + c->offset, sizeof(message.values));
        message.status = c->availability;
        memcpy(message.reason, c->reason, sizeof(message.reason));
        ssize_t sent = write(pipefd[1], &message, sizeof(message));
        _exit(sent == (ssize_t)sizeof(message) ? 0 : 1);
    }
    close(pipefd[1]);
    struct pollfd fd = {pipefd[0], POLLIN, 0};
    bool ok = pid > 0 && poll(&fd, 1, 5000) > 0 &&
              read(pipefd[0], &message, sizeof(message)) == (ssize_t)sizeof(message);
    close(pipefd[0]);
    if (pid > 0) {
        if (!ok) kill(pid, SIGKILL);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    }
    if (ok) {
        memcpy(sample->values + c->offset, message.values, sizeof(message.values));
        c->availability = message.status;
        memcpy(c->reason, message.reason, sizeof(c->reason));
        return;
    }
failed:
    c->availability = stopped ? TEMPORARILY_UNAVAILABLE : READ_ERROR;
    fill(sample->values + c->offset, c->count, c->availability);
    snprintf(c->reason, sizeof(c->reason), "Изолированная проверка NVML не завершилась");
}

void sources_probe(struct inventory *inv)
{
    if (inv->failed) return;
    inv->metrics = 0;
    for (size_t i = 0; i < inv->count; ++i) {
        inv->sources[i].offset = inv->metrics;
        inv->metrics += inv->sources[i].count;
    }
    char *scratch = malloc(TEXT_LIMIT);
    struct reading *values = calloc(inv->metrics ? inv->metrics : 1, sizeof(*values));
    if (!scratch || !values) inv->failed = true;
    else {
        struct run_sample sample = {values, scratch, TEXT_LIMIT, monotonic_ns(), STANDARD};
        for (size_t i = 0; i < inv->count && !stopped; ++i) {
            struct collector *c = &inv->sources[i];
            fill(values + c->offset, c->count, NOT_TESTED);
            if (c->parser == NVML) isolated_probe(c, &sample, inv->probe_address_limit, inv->inherited_address_limit);
            else c->ops->probe(c, &sample);
            for (size_t j = 0; j < c->count; ++j)
                c->fields[j].availability = values[c->offset + j].status;
            c->ops->reset(c);
        }
    }
    free(values);
    free(scratch);
}

const char *category(const struct collector *c)
{
    if (c->parser == PERF) return "cpu_counters";
    if (c->parser == DRM_FDINFO || c->parser == NVML || !strncmp(c->device, "gpu:", 4)) return "gpu";
    if (!strncmp(c->device, "cpu", 3)) return "cpu";
    if (!strcmp(c->device, "benchmark") || !strcmp(c->device, "compositor")) return "processes";
    if (!strncmp(c->device, "power:", 6)) return "power";
    if (!strncmp(c->device, "thermal:", 8)) return "thermal";
    return "system";
}

void inventory_destroy(struct inventory *inv)
{
    for (size_t i = 0; i < inv->count; ++i) {
        struct collector *c = &inv->sources[i];
        c->ops->destroy(c);
        free(c->fields);
        free(c->path);
        free(c->device);
        free(c->label);
        free(c->runtime_path);
    }
    free(inv->sources);
    json_object_put(inv->hardware);
    json_object_put(inv->software);
    json_object_put(inv->interfaces);
    json_object_put(inv->wayland);
    json_object_put(inv->gpus);
    json_object_put(inv->display);
}
