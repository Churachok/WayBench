#include "collector.h"

#include <archive.h>
#include <ctype.h>
#include <openssl/crypto.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>

struct definition { const char *key, *name, *unit; };

const struct scenario scenarios[] = {
    {"baseline", "Пассивное измерение системы", false, true},
    {"idle", "Пассивное измерение текущей графической сессии", false, true},
#ifdef WB_WAYLAND
    {"windows", "Одно статичное окно wl_shm", true, true},
    {"fullscreen", "Одно статичное полноэкранное окно wl_shm", true, true},
    {"memory_leak", "Последовательное создание и удаление окон wl_shm", true, true},
#else
    {"windows", "Одно статичное окно wl_shm", true, false},
    {"fullscreen", "Одно статичное полноэкранное окно wl_shm", true, false},
    {"memory_leak", "Последовательное создание и удаление окон wl_shm", true, false},
#endif
    {"long_duration", "Длительное наблюдение за текущей сессией", false, true},
    {"startup", "Запуск композитора", false, false},
    {"cursor", "Движение курсора", false, false},
    {"keyboard", "Клавиатурный ввод", false, false},
    {"resize", "Изменение размеров окон", true, false},
    {"workspaces", "Переключение рабочих пространств", true, false},
    {"rendering", "Активный рендеринг", true, false},
    {"effects", "Эффекты композитора", true, false},
    {"video", "Декодирование и воспроизведение видео", true, false},
    {"stress", "Стресс-тест", true, false},
    {"multi_monitor", "Изменение конфигурации мониторов", true, false}
};
const size_t scenario_count = ARRAY_LEN(scenarios);

static void fields(struct inventory *inv, struct collector *c,
                   const struct definition *defs, size_t count)
{
    for (size_t i = 0; i < count; ++i)
        field_add(inv, c, defs[i].key, defs[i].name, defs[i].unit, 1);
}

static const struct definition memory_fields[] = {
    {"MemTotal", "mem_total_bytes", "bytes"}, {"MemFree", "mem_free_bytes", "bytes"},
    {"MemAvailable", "mem_available_bytes", "bytes"}, {"Buffers", "buffers_bytes", "bytes"},
    {"Cached", "cached_bytes", "bytes"}, {"SwapCached", "swap_cached_bytes", "bytes"},
    {"Active", "active_bytes", "bytes"}, {"Inactive", "inactive_bytes", "bytes"},
    {"AnonPages", "anon_bytes", "bytes"}, {"Mapped", "mapped_bytes", "bytes"},
    {"Shmem", "shmem_bytes", "bytes"}, {"Slab", "slab_bytes", "bytes"},
    {"SReclaimable", "reclaimable_bytes", "bytes"}, {"SUnreclaim", "unreclaimable_bytes", "bytes"},
    {"KernelStack", "kernel_stack_bytes", "bytes"}, {"PageTables", "page_tables_bytes", "bytes"},
    {"Dirty", "dirty_bytes", "bytes"}, {"Writeback", "writeback_bytes", "bytes"},
    {"Unevictable", "unevictable_bytes", "bytes"}, {"Mlocked", "mlocked_bytes", "bytes"},
    {"SwapTotal", "swap_total_bytes", "bytes"}, {"SwapFree", "swap_free_bytes", "bytes"}
};
static const struct definition vmstat_fields[] = {
    {"pgfault", "page_faults", "count"}, {"pgmajfault", "major_page_faults", "count"},
    {"pgpgin", "page_in_kib", "KiB"}, {"pgpgout", "page_out_kib", "KiB"},
    {"pswpin", "swap_in_pages", "pages"}, {"pswpout", "swap_out_pages", "pages"},
    {"pgsteal_kswapd", "kswapd_reclaimed_pages", "pages"},
    {"pgsteal_direct", "directly_reclaimed_pages", "pages"},
    {"compact_stall", "compaction_stalls", "count"}, {"oom_kill", "oom_kills", "count"}
};
static const char *const cpu_keys[] = {"user_ticks", "nice_ticks", "system_ticks", "idle_ticks",
    "iowait_ticks", "irq_ticks", "softirq_ticks", "steal_ticks", "busy_ticks"};

static void add_cpu_group(struct inventory *inv, struct collector *c, const char *key,
                          bool aggregate)
{
    for (size_t i = 0; i < ARRAY_LEN(cpu_keys); ++i) {
        char name[NAME_LEN];
        snprintf(name, sizeof(name), "%s_%s", aggregate ? "system_cpu" : key, cpu_keys[i]);
        field_add(inv, c, key, name, "ticks", 1);
    }
}

static void add_cpu_idle(struct inventory *inv, const char *base, const char *device)
{
    char idle[PATH_MAX];
    if (!append_path(idle, base, "cpuidle")) return;
    DIR *dir = opendir(idle);
    if (!dir) return;
    for (struct dirent *entry; (entry = readdir(dir)); ) {
        uint64_t index;
        char state[PATH_MAX], path[PATH_MAX], label[NAME_LEN + 288];
        if (strncmp(entry->d_name, "state", 5) || !parse_u64(entry->d_name + 5, &index) ||
            !append_path(state, idle, entry->d_name) || !append_path(path, state, "name")) continue;
        json_object *name = read_kernel_text(path);
        snprintf(label, sizeof(label), "%s/%.*s", entry->d_name, NAME_LEN,
                 name ? json_object_get_string(name) : "");
        json_object_put(name);
        if (append_path(path, state, "time"))
            field_add(inv, source_add(inv, NUMERIC, STANDARD, path, device, label),
                      "value", "idle_residency_us", "us", 1);
        if (append_path(path, state, "usage"))
            field_add(inv, source_add(inv, NUMERIC, STANDARD, path, device, label),
                      "value", "idle_transitions", "count", 1);
    }
    closedir(dir);
}

static void discover_pmus(struct inventory *inv)
{
    json_object *pmus = json_object_new_array();
    json_object_object_add(inv->hardware, "pmus", pmus);
    const char *root = "/sys/bus/event_source/devices";
    DIR *dir = opendir(root);
    if (!dir) return;
    for (struct dirent *entry; (entry = readdir(dir)); ) {
        char base[PATH_MAX], path[PATH_MAX];
        if (entry->d_name[0] == '.' || !append_path(base, root, entry->d_name) ||
            !append_path(path, base, "type")) continue;
        json_object *type = read_kernel_text(path);
        if (!type) continue;
        json_object *pmu = json_object_new_object();
        json_object_object_add(pmu, "name", json_object_new_string(entry->d_name));
        json_object_object_add(pmu, "type", type);
        if (append_path(path, base, "cpus")) json_object_object_add(pmu, "cpus", read_kernel_text(path));
        if (append_path(path, base, "cpumask")) json_object_object_add(pmu, "cpumask", read_kernel_text(path));
        json_object *events = json_object_new_array();
        json_object_object_add(pmu, "advertised_events", events);
        if (append_path(path, base, "events")) {
            DIR *event_dir = opendir(path);
            if (event_dir) {
                for (struct dirent *event; (event = readdir(event_dir)); )
                    if (event->d_name[0] != '.' && !strchr(event->d_name, '.'))
                        json_object_array_add(events, json_object_new_string(event->d_name));
                closedir(event_dir);
            }
        }
        json_object_array_add(pmus, pmu);
    }
    closedir(dir);
}

static void discover_cpu(struct inventory *inv)
{
    struct collector *agg = source_add(inv, CPU_STAT, LIGHT, "/proc/stat", "cpu", "aggregate");
    add_cpu_group(inv, agg, "cpu", true);
    struct collector *cores = source_add(inv, CPU_STAT, STANDARD, "/proc/stat", "cpu", "per_cpu");
    char *text = malloc(TEXT_LIMIT);
    if (!text) {
        inv->failed = true;
        return;
    }
    if (read_at_text(AT_FDCWD, "/proc/stat", text, TEXT_LIMIT) >= 0) {
        char *line = strchr(text, '\n');
        while (line && !strncmp(++line, "cpu", 3)) {
            char *space = strchr(line, ' ');
            if (!space || space - line >= 24) break;
            char key[24];
            memcpy(key, line, (size_t)(space - line));
            key[space - line] = 0;
            add_cpu_group(inv, cores, key, false);
            line = strchr(space, '\n');
        }
    }
    if (read_at_text(AT_FDCWD, "/proc/cpuinfo", text, TEXT_LIMIT) >= 0) {
        const char *const keys[] = {"vendor_id", "model name", "CPU implementer", "CPU part",
            "Hardware", "microcode", "cpu family", "model", "stepping"};
        char *cursor = text;
        for (char *line; (line = strsep(&cursor, "\n")); ) {
            char *colon = strchr(line, ':');
            if (!colon) continue;
            char *end = colon;
            while (end > line && isspace((unsigned char)end[-1])) --end;
            *end = 0;
            const char *value = colon + 1;
            while (isspace((unsigned char)*value)) ++value;
            for (size_t i = 0; i < ARRAY_LEN(keys); ++i) {
                json_object *known;
                if (!strcmp(line, keys[i]) &&
                    !json_object_object_get_ex(inv->hardware, keys[i], &known))
                    json_object_object_add(inv->hardware, keys[i], json_object_new_string(value));
            }
        }
    }
    free(text);
    struct collector *scheduler = source_add(inv, KEY_VALUE, STANDARD, "/proc/stat", "system",
                                             "scheduler");
    const struct definition scheduler_fields[] = {
        {"ctxt", "context_switches", "count"}, {"processes", "forks", "count"},
        {"procs_running", "runnable_tasks", "count"}, {"procs_blocked", "blocked_tasks", "count"}
    };
    fields(inv, scheduler, scheduler_fields, ARRAY_LEN(scheduler_fields));
    json_object *topology = json_object_new_array();
    json_object_object_add(inv->hardware, "cpu_topology", topology);
    DIR *dir = opendir("/sys/devices/system/cpu");
    if (!dir) return;
    for (struct dirent *entry; (entry = readdir(dir)); ) {
        uint64_t id;
        if (strncmp(entry->d_name, "cpu", 3) || !parse_u64(entry->d_name + 3, &id)) continue;
        char base[PATH_MAX], path[PATH_MAX];
        if (!append_path(base, "/sys/devices/system/cpu", entry->d_name)) continue;
        json_object *info = json_object_new_object();
        json_object_object_add(info, "id", json_object_new_uint64(id));
        static const char *const names[] = {"topology/physical_package_id", "topology/die_id",
            "topology/core_id", "topology/thread_siblings_list", "topology/core_type",
            "online", "cpufreq/scaling_driver", "cpufreq/scaling_governor",
            "cpufreq/energy_performance_preference", "cpufreq/cpuinfo_min_freq",
            "cpufreq/cpuinfo_max_freq", "cpu_capacity"};
        for (size_t i = 0; i < ARRAY_LEN(names); ++i)
            if (append_path(path, base, names[i]))
                json_object_object_add(info, names[i], read_kernel_text(path));
        json_object_array_add(topology, info);
        char label[32];
        snprintf(label, sizeof(label), "cpu%" PRIu64, id);
        add_cpu_idle(inv, base, label);
        if (append_path(path, base, "cpufreq/scaling_cur_freq")) {
            struct collector *freq = source_add(inv, NUMERIC, STANDARD, path, label, "cpufreq");
            field_add(inv, freq, "value", "frequency_khz", "kHz", 1);
        }
    }
    closedir(dir);
}

void discover_processes(struct inventory *inv)
{
    const char *roles[] = {"benchmark", "compositor"};
    for (size_t i = 0; i < ARRAY_LEN(roles); ++i) {
        if (i && inv->compositor <= 0) continue;
        char base[80], path[PATH_MAX];
        if (i) snprintf(base, sizeof(base), "/proc/%jd", (intmax_t)inv->compositor);
        else strcpy(base, "/proc/self");
        if (!append_path(path, base, "stat")) continue;
        struct collector *stat = source_add(inv, PROCESS_STAT, LIGHT, path, roles[i], "stat");
        if (!stat) return;
        if (i) { stat->pid = inv->compositor; stat->aux = inv->compositor_start; }
        const struct definition stat_fields[] = {
            {"14", "cpu_user_ticks", "ticks"}, {"15", "cpu_system_ticks", "ticks"},
            {"10", "minor_faults", "count"}, {"12", "major_faults", "count"},
            {"22", "start_ticks", "ticks"}
        };
        fields(inv, stat, stat_fields, ARRAY_LEN(stat_fields));
        const struct definition status_fields[] = {
            {"VmRSS", "rss_bytes", "bytes"}, {"VmHWM", "peak_rss_bytes", "bytes"},
            {"VmSize", "vss_bytes", "bytes"}, {"RssAnon", "anon_rss_bytes", "bytes"},
            {"RssFile", "file_rss_bytes", "bytes"}, {"VmSwap", "swap_bytes", "bytes"},
            {"Threads", "threads", "count"}, {"voluntary_ctxt_switches", "voluntary_switches", "count"},
            {"nonvoluntary_ctxt_switches", "involuntary_switches", "count"}
        };
        if (append_path(path, base, "status"))
            fields(inv, source_add(inv, KEY_VALUE, LIGHT, path, roles[i], "status"),
                status_fields, ARRAY_LEN(status_fields));
        const struct definition smaps_fields[] = {
            {"Pss", "pss_bytes", "bytes"}, {"Private_Clean", "private_clean_bytes", "bytes"},
            {"Private_Dirty", "private_dirty_bytes", "bytes"}, {"Rss", "smaps_rss_bytes", "bytes"}
        };
        if (append_path(path, base, "smaps_rollup")) {
            struct collector *smaps = source_add(inv, KEY_VALUE, LIGHT, path, roles[i], "smaps_rollup");
            if (smaps) smaps->period = 10 * NS_PER_SEC;
            fields(inv, smaps, smaps_fields, ARRAY_LEN(smaps_fields));
        }
        const struct definition io_fields[] = {
            {"syscr", "read_calls", "count"}, {"syscw", "write_calls", "count"},
            {"read_bytes", "read_bytes", "bytes"}, {"write_bytes", "write_bytes", "bytes"},
            {"rchar", "read_chars", "bytes"}, {"wchar", "write_chars", "bytes"}
        };
        if (append_path(path, base, "io"))
            fields(inv, source_add(inv, KEY_VALUE, LIGHT, path, roles[i], "io"),
                io_fields, ARRAY_LEN(io_fields));
    }
}

static void interface_check(struct inventory *inv, const char *name, const char *path, int flags)
{
    int fd = open(path, flags | O_CLOEXEC | O_NONBLOCK);
    int error = errno;
    json_object *obj = status_json(fd >= 0 ? AVAILABLE : status_errno(error, false),
                                  fd >= 0 ? "Интерфейс открыт" : strerror(error));
    if (fd >= 0) close(fd);
    json_object_object_add(obj, "path", json_object_new_string(path));
    json_object_object_add(inv->interfaces, name, obj);
}

bool inventory_init(struct inventory *inv, const struct options *o)
{
    inv->probe_address_limit = o->memory - o->memory / 4;
    inv->inherited_address_limit = o->inherited_address_limit;
    inv->hardware = json_object_new_object();
    inv->software = json_object_new_object();
    inv->interfaces = json_object_new_object();
    inv->wayland = json_object_new_array();
    inv->gpus = json_object_new_array();
    inv->display = json_object_new_array();
    if (!inv->hardware || !inv->software || !inv->interfaces ||
        !inv->wayland || !inv->gpus || !inv->display) return false;
    struct utsname kernel;
    if (uname(&kernel) == 0) {
        json_object_object_add(inv->hardware, "architecture", json_object_new_string(kernel.machine));
        json_object_object_add(inv->software, "kernel", json_object_new_string(kernel.release));
    }
    json_object_object_add(inv->software, "waybench", json_object_new_string(WB_VERSION));
    json_object *libraries = json_object_new_object();
    json_object_object_add(libraries, "json-c", json_object_new_string(json_c_version()));
    json_object_object_add(libraries, "libarchive", json_object_new_string(archive_version_string()));
    json_object_object_add(libraries, "openssl", json_object_new_string(OpenSSL_version(OPENSSL_VERSION)));
    json_object_object_add(inv->software, "libraries", libraries);
    json_object_object_add(inv->software, "clock_ticks_per_second",
                           json_object_new_int64(sysconf(_SC_CLK_TCK)));
    json_object *paranoid = read_kernel_text("/proc/sys/kernel/perf_event_paranoid");
    int64_t policy;
    json_object_object_add(inv->software, "perf_event_paranoid",
        paranoid && parse_i64(json_object_get_string(paranoid), &policy) ? json_object_new_int64(policy) : NULL);
    json_object_put(paranoid);
    json_object_object_add(inv->software, "boot_id", read_kernel_text("/proc/sys/kernel/random/boot_id"));
    json_object_object_add(inv->software, "online_cpus", read_kernel_text("/sys/devices/system/cpu/online"));
    json_object_object_add(inv->software, "cpuidle_driver", read_kernel_text("/sys/devices/system/cpu/cpuidle/current_driver"));
    json_object_object_add(inv->software, "compiler", json_object_new_string(__VERSION__));
    json_object_object_add(inv->software, "page_bytes", json_object_new_int64(sysconf(_SC_PAGESIZE)));
    json_object_object_add(inv->software, "mem_available_for_run_bytes",
                           json_object_new_uint64(available_memory()));
    discover_wayland(inv, o);
    discover_optional_libraries(inv);
    discover_cpu(inv);
    fields(inv, source_add(inv, KEY_VALUE, LIGHT, "/proc/meminfo", "system", "memory"),
           memory_fields, ARRAY_LEN(memory_fields));
    fields(inv, source_add(inv, KEY_VALUE, STANDARD, "/proc/vmstat", "system", "vmstat"),
           vmstat_fields, ARRAY_LEN(vmstat_fields));
    static const char *const psi_paths[] = {"/proc/pressure/cpu", "/proc/pressure/memory", "/proc/pressure/io"};
    static const char *const psi_names[] = {"psi_cpu", "psi_memory", "psi_io"};
    for (size_t i = 0; i < ARRAY_LEN(psi_paths); ++i) {
        struct collector *c = source_add(inv, PSI, STANDARD, psi_paths[i], "system", psi_names[i]);
        field_add(inv, c, "some", "some_total_us", "us", 1);
        field_add(inv, c, "full", "full_total_us", "us", 1);
    }
    discover_processes(inv);
    discover_pmus(inv);
    discover_perf(inv);
    discover_gpu(inv);
    discover_sensors(inv);
    interface_check(inv, "uinput", "/dev/uinput", O_WRONLY);
    interface_check(inv, "tracefs", "/sys/kernel/tracing/available_events", O_RDONLY);
    interface_check(inv, "cgroup_v2", "/sys/fs/cgroup/cgroup.controllers", O_RDONLY);
    sources_probe(inv);
    enum status powercap = UNSUPPORTED;
    for (size_t i = 0; i < inv->count; ++i) {
        const struct collector *c = &inv->sources[i];
        if (strncmp(c->path, "/sys/class/powercap/", 19) || !c->count) continue;
        if (c->availability == AVAILABLE || powercap == UNSUPPORTED) powercap = c->availability;
    }
    json_object_object_add(inv->interfaces, "powercap", status_json(powercap,
        powercap == UNSUPPORTED ? "Домены energy_uj не обнаружены" :
        "Статус и причина чтения указаны для каждого домена в metrics"));
    return !inv->failed;
}

enum status scenario_status(const struct inventory *inv, const struct scenario *s, const char **reason)
{
    if (!s->implemented) {
#ifndef WB_WAYLAND
        if (!strcmp(s->id, "windows") || !strcmp(s->id, "fullscreen") || !strcmp(s->id, "memory_leak")) {
            *reason = "Сборка без libwayland-client и xdg-shell";
            return DEPENDENCY_MISSING;
        }
#endif
        *reason = "Сценарий отсутствует в этой версии WayBench";
        return NOT_TESTED;
    }
    if (s->wayland && inv->window_status != AVAILABLE) {
        *reason = inv->window_reason;
        return inv->window_status;
    }
    *reason = NULL;
    return AVAILABLE;
}

static json_object *metric_json(const struct collector *c, const struct field *f, bool capability)
{
    json_object *obj = json_object_new_object();
    json_object_object_add(obj, "group", json_object_new_string(category(c)));
    json_object_object_add(obj, "source", json_object_new_string(c->path));
    json_object_object_add(obj, "device", json_object_new_string(c->device));
    json_object_object_add(obj, "collector", json_object_new_string(c->label));
    json_object_object_add(obj, "metric", json_object_new_string(f->name));
    json_object_object_add(obj, "unit", json_object_new_string(f->unit));
    if (capability) {
        json_object_object_add(obj, "status", json_object_new_string(status_name(f->availability)));
        if (f->availability != AVAILABLE)
            json_object_object_add(obj, "reason", json_object_new_string(c->reason[0] ?
                c->reason : "Интерфейс не вернул это поле при проверке"));
    } else {
        json_object_object_add(obj, "value_type",
                               json_object_new_string(unit_signed(f->unit) ? "int64" : "uint64"));
        json_object_object_add(obj, "minimum_mode",
                               json_object_new_string(c->minimum == LIGHT ? "light" : "standard"));
        json_object_object_add(obj, "minimum_interval_ns", json_object_new_uint64(c->period));
        if (c->range && c->parser == NUMERIC)
            json_object_object_add(obj, "max_energy_range_uj", json_object_new_uint64(c->range));
    }
    return obj;
}

json_object *capabilities_json(const struct inventory *inv, const struct options *o)
{
    json_object *obj = json_object_new_object(), *metrics = json_object_new_array();
    json_object *items = json_object_new_array();
    json_object_object_add(obj, "metrics", metrics);
    json_object_object_add(obj, "interfaces", json_object_get(inv->interfaces));
    json_object_object_add(obj, "wayland_protocols", json_object_get(inv->wayland));
    json_object_object_add(obj, "gpus", json_object_get(inv->gpus));
    json_object_object_add(obj, "compositor_drm_association",
                           status_json(inv->association, "Открытые DRM-устройства процесса"));
    json_object_object_add(obj, "scenarios", items);
    for (size_t i = 0; i < inv->count; ++i) {
        const struct collector *c = &inv->sources[i];
        for (size_t j = 0; j < c->count; ++j)
            json_object_array_add(metrics, metric_json(c, &c->fields[j], true));
    }
    for (size_t i = 0; i < scenario_count; ++i) {
        const char *reason;
        enum status status = scenario_status(inv, &scenarios[i], &reason);
        if (o->require_tty && inv->compositor > 0) {
            status = TEMPORARILY_UNAVAILABLE;
            reason = "Запрошен TTY, но обнаружен композитор";
        }
        json_object *s = status_json(status, reason);
        json_object_object_add(s, "id", json_object_new_string(scenarios[i].id));
        json_object_object_add(s, "description", json_object_new_string(scenarios[i].description));
        json_object_array_add(items, s);
    }
    return obj;
}

json_object *schema_json(const struct inventory *inv)
{
    json_object *obj = json_object_new_object(), *metrics = json_object_new_array();
    json_object_object_add(obj, "metrics", metrics);
    json_object_object_add(obj, "format_version", json_object_new_int(WB_FORMAT_VERSION));
    json_object_object_add(obj, "missing_value", json_object_new_string("empty CSV cell"));
    json_object_object_add(obj, "clock", json_object_new_string("CLOCK_MONOTONIC / ns"));
    for (size_t i = 0; i < inv->count; ++i) {
        const struct collector *c = &inv->sources[i];
        for (size_t j = 0; j < c->count; ++j)
            json_object_array_add(metrics, metric_json(c, &c->fields[j], false));
    }
    return obj;
}
