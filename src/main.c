#include "benchmark.h"
#include "trace.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void usage(FILE *f)
{
    fputs("WayBench " WB_VERSION " — измерения Linux и Wayland\n"
          "  waybench doctor [--pid PID] [--compositor NAME]\n"
          "  waybench list-metrics | list-scenarios | list-compositors\n"
          "  waybench run [--mode light|standard|deep] [--profile cpu|scheduler|drm]\n"
          "    [--scenario ID | --all] [--pid PID] [--compositor NAME]\n"
          "    [--duration SEC] [--interval MS] [--repeat N]\n"
          "    [--warmup SEC] [--cooldown SEC] [--memory-mib MIB] [--max-output-mib MIB]\n"
          "    [--config FILE] [--output DIRECTORY]\n"
          "  waybench baseline [--tty] [параметры измерения]\n"
          "  waybench calibrate [параметры измерения]\n"
          "    [--profile-scope thread|system] [--trace-buffer-kib KIB] [--trace-ring-pages N]\n"
          "    [--workload-memory-mib MIB] [--max-temp-c C]\n"
          "  waybench resume RESULT-DIRECTORY\n"
          "  waybench validate ARCHIVE | export RESULT-DIRECTORY\n", f);
}

static bool copy_arg(char *dest, size_t size, const char *value)
{
    if (!*value || strlen(value) >= size) return false;
    strcpy(dest, value);
    return true;
}

static bool parse_mode(const char *arg, enum mode *mode)
{
    for (int i = LIGHT; i <= DEEP; ++i) {
        if (!strcmp(mode_name((enum mode)i), arg)) {
            *mode = (enum mode)i;
            return true;
        }
    }
    return false;
}

static bool set_option(struct options *o, const char *key, const char *value)
{
    if (!strcmp(key, "mode")) return parse_mode(value, &o->mode);
    if (!strcmp(key, "profile-scope")) {
        if (strcmp(value, "system") && strcmp(value, "thread")) return false;
        o->system_profile = !strcmp(value, "system");
        return true;
    }
    if (!strcmp(key, "profile")) return copy_arg(o->profile, sizeof(o->profile), value);
    if (!strcmp(key, "scenario")) {
        o->all = false;
        return copy_arg(o->scenario, sizeof(o->scenario), value);
    }
    if (!strcmp(key, "output")) return copy_arg(o->output, sizeof(o->output), value);
    if (!strcmp(key, "compositor")) return copy_arg(o->compositor, sizeof(o->compositor), value);
    uint64_t n;
    if (!parse_u64(value, &n)) return false;
    if (!strcmp(key, "pid") && n > 0 && n <= INT_MAX) o->pid = (pid_t)n;
    else if (!strcmp(key, "duration") && n >= 1 && n <= 7 * 86400) o->duration = n * NS_PER_SEC;
    else if (!strcmp(key, "interval") && n >= 1 && n <= 3600000) o->interval = n * NS_PER_MS;
    else if (!strcmp(key, "warmup") && n <= 3600) o->warmup = n * NS_PER_SEC;
    else if (!strcmp(key, "cooldown") && n <= 3600) o->cooldown = n * NS_PER_SEC;
    else if (!strcmp(key, "repeat") && n >= 1 && n <= 100) o->repeat = (unsigned)n;
    else if (!strcmp(key, "memory-mib") && n >= 16 && n <= SIZE_MAX / MIB) o->memory = n * MIB;
    else if (!strcmp(key, "workload-memory-mib") && n >= 1 && n <= SIZE_MAX / MIB)
        o->workload_memory = n * MIB;
    else if (!strcmp(key, "trace-buffer-kib") && n >= 1 && n <= 64 * 1024)
        o->trace_bytes = n * 1024;
    else if (!strcmp(key, "trace-ring-pages") && n && n <= 1024 && !(n & (n - 1)))
        o->trace_pages = (unsigned)n;
    else if (!strcmp(key, "max-temp-c") && n >= 1 && n <= 100) o->max_temp_mc = n * 1000;
    else if (!strcmp(key, "max-output-mib") && n >= 1 && n <= 65536) o->output_limit = n * MIB;
    else return false;
    return true;
}

static bool config_options(struct options *o, const char *path)
{
    struct stat st;
    if (stat(path, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > 65536)
        return false;
    json_object *config = json_object_from_file(path);
    if (!config || !json_object_is_type(config, json_type_object)) {
        json_object_put(config);
        return false;
    }
    bool ok = true;
    json_object_object_foreach(config, key, value) {
        if ((!strcmp(key, "all") || !strcmp(key, "tty")) && json_object_is_type(value, json_type_boolean)) {
            if (!strcmp(key, "all")) o->all = json_object_get_boolean(value);
            else o->require_tty = json_object_get_boolean(value);
            continue;
        }
        const char *text = json_object_get_string(value);
        if (!text || (!json_object_is_type(value, json_type_string) &&
            !json_object_is_type(value, json_type_int)) || !set_option(o, key, text)) {
            fprintf(stderr, "Недопустимый параметр файла конфигурации: %s\n", key);
            ok = false;
            break;
        }
    }
    json_object_put(config);
    return ok;
}

static bool command_options(struct options *o, int argc, char **argv)
{
    /* Файл задаёт значения по умолчанию, затем применяются аргументы команды. */
    const char *config = NULL;
    for (int i = 2; i < argc; ++i) {
        if (!strcmp(argv[i], "--config")) {
            if (config || ++i == argc) return false;
            config = argv[i];
        } else if (strcmp(argv[i], "--all") && strcmp(argv[i], "--tty")) {
            if (++i == argc) return false;
        }
    }
    if (config && !config_options(o, config)) {
        fprintf(stderr, "Ошибка чтения конфигурации: %s\n", config);
        return false;
    }
    bool all = false, scenario = false;
    for (int i = 2; i < argc; ++i) {
        const char *arg = argv[i];
        if (!strcmp(arg, "--all")) { o->all = true; all = true; }
        else if (!strcmp(arg, "--tty")) o->require_tty = true;
        else {
            const char *value = argv[++i];
            if (!strcmp(arg, "--config")) continue;
            if (!strcmp(arg, "--scenario")) scenario = true;
            if (strncmp(arg, "--", 2) || !set_option(o, arg + 2, value)) {
                fprintf(stderr, "Недопустимое значение параметра %s\n", arg);
                return false;
            }
        }
    }
    if (all && scenario) return false;
    if (o->mode != DEEP && (o->profile[0] || o->system_profile)) return false;
    if (o->mode == DEEP) {
        if (!o->profile[0]) strcpy(o->profile, "cpu");
        if (strcmp(o->profile, "cpu") && strcmp(o->profile, "scheduler") && strcmp(o->profile, "drm"))
            return false;
    }
    for (size_t i = 0; i < scenario_count; ++i)
        if (!strcmp(o->scenario, scenarios[i].id) || o->all) return true;
    fprintf(stderr, "Неизвестный сценарий: %s\n", o->scenario);
    return false;
}

static int doctor(struct inventory *inv, const struct options *o)
{
    json_object *report = capabilities_json(inv, o), *profiles = json_object_new_object();
    static const char *const names[] = {"cpu", "scheduler", "drm"};
    for (size_t i = 0; i < ARRAY_LEN(names) && !stopped; ++i) {
        struct trace trace;
        enum status status = trace_open(&trace, names[i], inv->compositor, false,
                                        TRACE_DEFAULT_PAGES, 0, 64 * MIB);
        json_object_object_add(profiles, names[i], status_json(status, trace.error ? strerror(trace.error) : NULL));
        trace_close(&trace);
    }
    json_object_object_add(report, "deep_profiles", profiles);
    json_object *system = json_object_new_object();
    for (size_t i = 0; i < ARRAY_LEN(names) && !stopped; ++i) {
        struct trace trace;
        enum status status = trace_open(&trace, names[i], 0, true, TRACE_DEFAULT_PAGES, 0, 64 * MIB);
        json_object_object_add(system, names[i], status_json(status, trace.error ? strerror(trace.error) : NULL));
        trace_close(&trace);
    }
    json_object_object_add(report, "deep_profiles_system", system);
    json_object_object_add(report, "hardware", json_object_get(inv->hardware));
    json_object_object_add(report, "software", json_object_get(inv->software));
    json_object_object_add(report, "display", json_object_get(inv->display));
    json_object *packages = json_object_new_array();
#ifndef WB_WAYLAND
    json_object_array_add(packages, json_object_new_string("sudo pacman -S --needed wayland wayland-protocols"));
#endif
    for (size_t i = 0; i < inv->count; ++i) {
        const struct collector *c = &inv->sources[i];
        if (c->parser == NVML && c->availability == DEPENDENCY_MISSING) {
            json_object_array_add(packages, json_object_new_string(
                "sudo pacman -S --needed nvidia-utils"));
            json_object_object_add(report, "nvml_package_condition", json_object_new_string(
                "Пакет подходит при совместимости с уже установленным драйвером NVIDIA из репозитория Arch"));
            break;
        }
    }
    json_object_object_add(report, "arch_optional_dependencies", packages);
    const char *text = json_object_to_json_string_ext(report, JSON_C_TO_STRING_PRETTY);
    int result = text && puts(text) >= 0 ? 0 : 1;
    json_object_put(report);
    return result;
}

int main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "--help";
    if (!strcmp(cmd, "--help")) { usage(stdout); return 0; }
    if (!strcmp(cmd, "--version")) { puts("WayBench " WB_VERSION); return 0; }
    if (!strcmp(cmd, "validate") || !strcmp(cmd, "export")) {
        if (argc != 3) { usage(stderr); return 2; }
        bool validate = !strcmp(cmd, "validate");
        char path[PATH_MAX];
        if (!copy_arg(path, sizeof(path), argv[2])) return 2;
        size_t len = strlen(path);
        while (len > 1 && path[len - 1] == '/') path[--len] = 0;
        int result = validate ? validate_archive(path) : make_archive(path, 64 * 1024 * MIB);
        if (result < 0) fprintf(stderr, "Операция завершилась ошибкой: %s\n", path);
        else if (validate) printf("Архив проверен: %s\n", path);
        else printf("%s.tar.gz\n", path);
        return result < 0 ? 1 : 0;
    }
    if (!strcmp(cmd, "list-compositors")) {
        puts("Generic Wayland (реестр протоколов и SO_PEERCRED)\n"
             "Hyprland, Sway, Niri, Weston, KWin, Mutter — через Generic Wayland");
        return 0;
    }
    struct options o = {.mode = LIGHT, .duration = 120 * NS_PER_SEC, .interval = NS_PER_SEC,
        .warmup = 60 * NS_PER_SEC, .cooldown = 30 * NS_PER_SEC, .memory = 384 * MIB,
        .output_limit = 1024 * MIB, .repeat = 5, .resume_fd = -1,
        .trace_bytes = TRACE_DEFAULT_BYTES, .trace_pages = TRACE_DEFAULT_PAGES, .scenario = "idle", .output = "./results"};
    bool resume = !strcmp(cmd, "resume");
    bool run = resume || !strcmp(cmd, "run") || !strcmp(cmd, "baseline") || !strcmp(cmd, "calibrate");
    bool diagnosing = !strcmp(cmd, "doctor");
    bool metrics = !strcmp(cmd, "list-metrics"), scenarios_cmd = !strcmp(cmd, "list-scenarios");
    if (!run && !diagnosing && !metrics && !scenarios_cmd) { usage(stderr); return 2; }
    if (!strcmp(cmd, "baseline") || !strcmp(cmd, "calibrate")) strcpy(o.scenario, "baseline");
    if (!strcmp(cmd, "calibrate")) o.calibration = CAL_CONTROL;
    if (resume) {
        if (argc != 3 || !realpath(argv[2], o.resume)) { usage(stderr); return 2; }
        o.resume_fd = open(o.resume, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (o.resume_fd < 0 || flock(o.resume_fd, LOCK_EX | LOCK_NB) < 0) {
            perror("Блокировка каталога эксперимента");
            return 1;
        }
        char plan[PATH_MAX];
        struct stat st;
        struct options resumed = o;
        if (!append_path(plan, o.resume, "resume_options.json") || lstat(plan, &st) < 0 ||
            !S_ISREG(st.st_mode)) return 2;
        char *args[] = {argv[0], argv[1], "--config", plan};
        if (!command_options(&resumed, (int)ARRAY_LEN(args), args)) return 2;
        char kind[PATH_MAX];
        if (!append_path(kind, o.resume, "resume_identity.json")) return 2;
        json_object *identity = json_object_from_file(kind);
        if (!identity || !json_object_is_type(identity, json_type_object)) {
            json_object_put(identity);
            return 2;
        }
        resumed.calibration = json_object_get_boolean(json_object_object_get(identity, "calibration"))
                              ? CAL_CONTROL : CAL_NONE;
        json_object_put(identity);
        o = resumed;
    } else if (!command_options(&o, argc, argv)) { usage(stderr); return 2; }
    if (!o.workload_memory) o.workload_memory = (o.memory / (4 * MIB)) * MIB;
    if (o.workload_memory >= o.memory - o.memory / 4) {
        fputs("Лимит клиента поглощает бюджет процесса измерений\n", stderr);
        return 2;
    }
    if ((!strcmp(cmd, "baseline") && (o.all || strcmp(o.scenario, "baseline"))) ||
        (o.calibration && (o.all || o.mode == DEEP || strcmp(o.scenario, "baseline")))) {
        usage(stderr);
        return 2;
    }
    if (o.require_tty && getenv("XDG_SESSION_TYPE") &&
        !strcmp(getenv("XDG_SESSION_TYPE"), "wayland")) {
        fprintf(stderr, "Для --tty требуется запуск из TTY без Wayland-сессии\n");
        return 2;
    }
    install_signals();
    o.inherited_address_limit = address_limit();
    if (run) {
#if !defined(__SANITIZE_ADDRESS__)
        struct process_memory memory;
        memory_snapshot(getpid(), &memory);
        uint64_t parent_budget = o.memory / 4;
        if (parent_budget > o.inherited_address_limit) parent_budget = o.inherited_address_limit;
        if (memory.vss.status == AVAILABLE && (memory.vss.value >= parent_budget ||
            parent_budget - memory.vss.value < 8 * MIB)) {
            fputs("Лимита памяти не хватает для загрузки программы и подготовки метаданных\n", stderr);
            return 2;
        }
#endif
        if (guard_memory(o.memory / 4, o.inherited_address_limit) < 0) {
            perror("RLIMIT_AS");
            return 1;
        }
    }
    struct inventory inventory = {0};
    if (!inventory_init(&inventory, &o)) {
        fputs("Не удалось подготовить карту возможностей\n", stderr);
        inventory_destroy(&inventory);
        return 1;
    }
    int result = 0;
    if (diagnosing) result = doctor(&inventory, &o);
    else if (metrics || scenarios_cmd) {
        json_object *obj = metrics ? schema_json(&inventory) : capabilities_json(&inventory, &o);
        json_object *shown = scenarios_cmd ? json_object_object_get(obj, "scenarios") : obj;
        const char *json = json_object_to_json_string_ext(shown, JSON_C_TO_STRING_PRETTY);
        result = json && puts(json) >= 0 ? 0 : 1;
        json_object_put(obj);
    } else result = benchmark_run(&o, &inventory);
    inventory_destroy(&inventory);
    if (o.resume_fd >= 0) close(o.resume_fd);
    return stopped ? 128 + stopped : result;
}
