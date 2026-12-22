#include "collector.h"

#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool number_suffix(const char *entry, const char *prefix)
{
    uint64_t n;
    return !strncmp(entry, prefix, strlen(prefix)) && parse_u64(entry + strlen(prefix), &n);
}

static const char *string_member(json_object *obj, const char *name)
{
    return json_object_get_string(json_object_object_get(obj, name));
}

bool gpu_suspended(const char *device_path)
{
    char path[PATH_MAX], status[64];
    return append_path(path, device_path, "power/runtime_status") &&
        read_at_text(AT_FDCWD, path, status, sizeof(status)) >= 0 &&
        !strcmp(status, "suspended\n");
}

static bool is_pci(const char *name)
{
    unsigned domain, bus, dev, function;
    int end = 0;
    return sscanf(name, "%x:%x:%x.%x%n", &domain, &bus, &dev, &function, &end) == 4 &&
        !name[end] && domain <= 0xffff && bus <= 0xff && dev <= 31 && function <= 7;
}

static json_object *gpu_device(struct inventory *inv, const char *base)
{
    for (size_t i = 0; i < json_object_array_length(inv->gpus); ++i) {
        json_object *item = json_object_array_get_idx(inv->gpus, i);
        if (!strcmp(base, string_member(item, "sysfs_path"))) return item;
    }
    const char *leaf = strrchr(base, '/');
    leaf = leaf ? leaf + 1 : base;
    bool pci = is_pci(leaf);
    char id[PATH_MAX + 9];
    snprintf(id, sizeof(id), "gpu:%s", pci ? leaf : base);
    json_object *device = json_object_new_object();
    json_object_object_add(device, "id", json_object_new_string(id));
    json_object_object_add(device, "sysfs_path", json_object_new_string(base));
    if (pci) json_object_object_add(device, "pci_slot", json_object_new_string(leaf));
    static const char *const keys[] = {"vendor", "device", "subsystem_vendor", "subsystem_device",
        "class", "revision"};
    char path[PATH_MAX], driver[PATH_MAX];
    for (size_t i = 0; i < ARRAY_LEN(keys); ++i)
        if (append_path(path, base, keys[i]))
            json_object_object_add(device, keys[i], read_kernel_text(path));
    const char *driver_name = NULL;
    if (append_path(path, base, "driver") && realpath(path, driver)) {
        const char *slash = strrchr(driver, '/');
        if (slash) driver_name = slash + 1;
    }
    json_object_object_add(device, "driver", driver_name ? json_object_new_string(driver_name) : NULL);
    if (driver_name) {
        char module[PATH_MAX];
        if (append_path(module, "/sys/module", driver_name) && append_path(path, module, "version"))
            json_object_object_add(device, "driver_version", read_kernel_text(path));
    }
    json_object_object_add(device, "drm_nodes", json_object_new_array());
    json_object_object_add(device, "compositor_has_open_drm_fd", NULL);
    json_object_array_add(inv->gpus, device);
    return device;
}

static void drm_devices(struct inventory *inv)
{
    const char *base = "/sys/class/drm";
    DIR *dir = opendir(base);
    if (!dir) {
        json_object_object_add(inv->interfaces, "drm", status_json(status_errno(errno, false), strerror(errno)));
        return;
    }
    size_t nodes = 0;
    for (struct dirent *entry; (entry = readdir(dir)); ) {
        char sys[PATH_MAX], path[PATH_MAX], canonical[PATH_MAX];
        if (!append_path(sys, base, entry->d_name)) continue;
        if (!number_suffix(entry->d_name, "card") && !number_suffix(entry->d_name, "renderD")) {
            if (strncmp(entry->d_name, "card", 4) || !strchr(entry->d_name, '-') ||
                !append_path(path, sys, "status")) continue;
            json_object *status = read_kernel_text(path);
            if (!status) continue;
            json_object *connector = json_object_new_object();
            json_object_object_add(connector, "connector", json_object_new_string(entry->d_name));
            json_object_object_add(connector, "status", status);
            if (append_path(path, sys, "enabled"))
                json_object_object_add(connector, "enabled", read_kernel_text(path));
            json_object_array_add(inv->display, connector);
            continue;
        }
        if (!append_path(path, sys, "device") || !realpath(path, canonical)) continue;
        json_object *gpu = gpu_device(inv, canonical);
        if (!append_path(path, "/dev/dri", entry->d_name)) continue;
        /* Открывается только render node. У primary node проверяется доступ без открытия. */
        int fd = -1;
        enum status status;
        const char *reason;
        if (number_suffix(entry->d_name, "renderD") && gpu_suspended(canonical)) {
            status = TEMPORARILY_UNAVAILABLE;
            reason = "GPU находится в runtime suspend";
        } else if (number_suffix(entry->d_name, "renderD")) {
            fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
            status = fd < 0 ? status_errno(errno, false) : AVAILABLE;
            reason = fd < 0 ? strerror(errno) : "DRM render node открыт";
        } else {
            int result = faccessat(AT_FDCWD, path, R_OK, AT_EACCESS);
            status = result < 0 ? status_errno(errno, false) : NOT_TESTED;
            reason = result < 0 ? strerror(errno) : "Проверено право чтения primary node";
        }
        json_object *node = status_json(status, reason);
        if (fd >= 0) close(fd);
        json_object_object_add(node, "path", json_object_new_string(path));
        json_object_array_add(json_object_object_get(gpu, "drm_nodes"), node);
        ++nodes;
    }
    closedir(dir);
    json_object_object_add(inv->interfaces, "drm", status_json(nodes ? AVAILABLE : UNSUPPORTED,
        nodes ? "Обнаружены DRM-узлы; доступ указан для каждого узла" : "DRM-узлы отсутствуют"));
}

static void pci_devices(struct inventory *inv)
{
    const char *root = "/sys/bus/pci/devices";
    DIR *dir = opendir(root);
    if (!dir) return;
    for (struct dirent *entry; (entry = readdir(dir)); ) {
        char base[PATH_MAX], path[PATH_MAX], resolved[PATH_MAX], text[32];
        if (!is_pci(entry->d_name) || !append_path(base, root, entry->d_name) ||
            !append_path(path, base, "class") ||
            read_at_text(AT_FDCWD, path, text, sizeof(text)) < 0) continue;
        if ((strtoul(text, NULL, 0) >> 16) == 3 && realpath(base, resolved))
            gpu_device(inv, resolved);
    }
    closedir(dir);
}

static void gpu_numeric(struct inventory *inv, json_object *gpu, const char *relative,
                        const char *name, const char *unit, enum mode mode)
{
    char path[PATH_MAX];
    if (!append_path(path, string_member(gpu, "sysfs_path"), relative)) return;
    struct collector *c = source_add(inv, NUMERIC, mode, path, string_member(gpu, "id"), relative);
    if (c) {
        c->runtime_path = strdup(string_member(gpu, "sysfs_path"));
        if (!c->runtime_path) inv->failed = true;
    }
    field_add(inv, c, "value", name, unit, 1);
}

static void xe_frequencies(struct inventory *inv, json_object *gpu,
                           const char *tile, const char *gt, const char *base)
{
    DIR *dir = opendir(base);
    if (!dir) return;
    for (struct dirent *entry; (entry = readdir(dir)); ) {
        if (!number_suffix(entry->d_name, "freq")) continue;
        char relative[PATH_MAX];
        snprintf(relative, sizeof(relative), "%s/%s/%s/cur_freq", tile, gt, entry->d_name);
        gpu_numeric(inv, gpu, relative, "current_frequency_mhz", "MHz", STANDARD);
        snprintf(relative, sizeof(relative), "%s/%s/%s/act_freq", tile, gt, entry->d_name);
        gpu_numeric(inv, gpu, relative, "actual_frequency_mhz", "MHz", STANDARD);
    }
    closedir(dir);
}

static void intel_xe(struct inventory *inv, json_object *gpu)
{
    char path[PATH_MAX], gt_path[PATH_MAX];
    const char *base = string_member(gpu, "sysfs_path");
    DIR *dir = opendir(base);
    if (!dir) return;
    for (struct dirent *tile; (tile = readdir(dir)); ) {
        if (!number_suffix(tile->d_name, "tile") || !append_path(path, base, tile->d_name)) continue;
        DIR *gt = opendir(path);
        if (!gt) continue;
        for (struct dirent *entry; (entry = readdir(gt)); )
            if (number_suffix(entry->d_name, "gt") && append_path(gt_path, path, entry->d_name))
                xe_frequencies(inv, gpu, tile->d_name, entry->d_name, gt_path);
        closedir(gt);
    }
    closedir(dir);
}

static void driver_metrics(struct inventory *inv, json_object *gpu)
{
    const char *driver = string_member(gpu, "driver");
    if (!driver) return;
    if (!strcmp(driver, "amdgpu")) {
        gpu_numeric(inv, gpu, "gpu_busy_percent", "busy_percent", "%", LIGHT);
        gpu_numeric(inv, gpu, "mem_busy_percent", "memory_busy_percent", "%", STANDARD);
        gpu_numeric(inv, gpu, "mem_info_vram_used", "vram_used_bytes", "bytes", LIGHT);
        gpu_numeric(inv, gpu, "mem_info_vram_total", "vram_total_bytes", "bytes", LIGHT);
        gpu_numeric(inv, gpu, "mem_info_gtt_used", "gtt_used_bytes", "bytes", STANDARD);
    } else if (!strcmp(driver, "i915")) {
        json_object *nodes = json_object_object_get(gpu, "drm_nodes");
        for (size_t i = 0; i < json_object_array_length(nodes); ++i) {
            const char *path = string_member(json_object_array_get_idx(nodes, i), "path");
            const char *card = strrchr(path, '/') + 1;
            if (!number_suffix(card, "card")) continue;
            char attr[PATH_MAX];
            snprintf(attr, sizeof(attr), "drm/%s/gt_act_freq_mhz", card);
            gpu_numeric(inv, gpu, attr, "actual_frequency_mhz", "MHz", STANDARD);
            snprintf(attr, sizeof(attr), "drm/%s/gt_cur_freq_mhz", card);
            gpu_numeric(inv, gpu, attr, "requested_frequency_mhz", "MHz", STANDARD);
            snprintf(attr, sizeof(attr), "drm/%s/power/rc6_residency_ms", card);
            gpu_numeric(inv, gpu, attr, "rc6_residency_ms", "ms", STANDARD);
        }
    } else if (!strcmp(driver, "xe")) {
        intel_xe(inv, gpu);
    } else if (!strcmp(driver, "nvidia") && string_member(gpu, "pci_slot")) {
        struct collector *c = source_add(inv, NVML, STANDARD, string_member(gpu, "sysfs_path"),
                                         string_member(gpu, "id"), "NVML");
        field_add(inv, c, "busy", "busy_percent", "%", 1);
        field_add(inv, c, "memory", "vram_used_bytes", "bytes", 1);
        field_add(inv, c, "total", "vram_total_bytes", "bytes", 1);
        field_add(inv, c, "temperature", "temperature_celsius", "C", 1);
        field_add(inv, c, "power", "power_mw", "mW", 1);
        field_add(inv, c, "driver_used", "vram_driver_reported_used_bytes", "bytes", 1);
        field_add(inv, c, "reserved", "vram_reserved_bytes", "bytes", 1);
        field_add(inv, c, "free", "vram_free_bytes", "bytes", 1);
    }
}

static json_object *gpu_by_rdev(struct inventory *inv, dev_t rdev)
{
    for (size_t i = 0; i < json_object_array_length(inv->gpus); ++i) {
        json_object *gpu = json_object_array_get_idx(inv->gpus, i);
        json_object *nodes = json_object_object_get(gpu, "drm_nodes");
        for (size_t j = 0; j < json_object_array_length(nodes); ++j) {
            const char *path = string_member(json_object_array_get_idx(nodes, j), "path");
            struct stat st;
            if (stat(path, &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == rdev)
                return gpu;
        }
    }
    return NULL;
}

static void fdinfo_fields(struct inventory *inv, struct collector *c, char *text)
{
    char *cursor = text;
    for (char *line; (line = strsep(&cursor, "\n")); ) {
        char *colon = strchr(line, ':');
        if (!colon || colon - line >= NAME_LEN) continue;
        *colon = 0;
        const char *unit = NULL;
        if (!strncmp(line, "drm-engine-", 11) && strncmp(line, "drm-engine-capacity-", 20))
            unit = "ns";
        else if (!strncmp(line, "drm-engine-capacity-", 20) || !strncmp(line, "drm-cycles-", 11) ||
                 !strncmp(line, "drm-total-cycles-", 17)) unit = "count";
        else if (!strncmp(line, "drm-memory-", 11) || !strncmp(line, "drm-resident-", 13) ||
            !strncmp(line, "drm-active-", 11) || !strncmp(line, "drm-shared-", 11) ||
            !strncmp(line, "drm-total-", 10) || !strncmp(line, "drm-purgeable-", 14)) unit = "bytes";
        if (unit) field_add(inv, c, line, line, unit, 1);
    }
}

static void compositor_drm(struct inventory *inv)
{
    inv->association = NOT_TESTED;
    if (inv->compositor <= 0) return;
    char base[80], path[PATH_MAX], info_dir[80];
    snprintf(base, sizeof(base), "/proc/%jd/fd", (intmax_t)inv->compositor);
    snprintf(info_dir, sizeof(info_dir), "/proc/%jd/fdinfo", (intmax_t)inv->compositor);
    DIR *dir = opendir(base);
    if (!dir) {
        inv->association = status_errno(errno, true);
        return;
    }
    bool checked = true;
    for (struct dirent *entry; (entry = readdir(dir)); ) {
        struct stat st;
        if (entry->d_name[0] == '.' || !append_path(path, base, entry->d_name)) continue;
        if (stat(path, &st) < 0) {
            if (errno == EACCES || errno == EPERM) checked = false;
            continue;
        }
        if (!S_ISCHR(st.st_mode)) continue;
        json_object *gpu = gpu_by_rdev(inv, st.st_rdev);
        if (!gpu) continue;
        json_object_object_add(gpu, "compositor_has_open_drm_fd", json_object_new_boolean(true));
        if (!append_path(path, info_dir, entry->d_name)) continue;
        char contents[16384];
        uint64_t client;
        if (read_at_text(AT_FDCWD, path, contents, sizeof(contents)) < 0 ||
            !find_counter(contents, "drm-client-id", 1, &client)) continue;
        const char *id = string_member(gpu, "id");
        bool duplicate = false;
        for (size_t i = 0; i < inv->count; ++i) {
            struct collector *c = &inv->sources[i];
            if (c->parser == DRM_FDINFO && c->aux == client && !strcmp(c->device, id))
                duplicate = true;
        }
        if (duplicate) continue;
        char label[80];
        snprintf(label, sizeof(label), "compositor_drm_client_%" PRIu64, client);
        struct collector *c = source_add(inv, DRM_FDINFO, LIGHT, path, id, label);
        if (!c) break;
        c->aux = client;
        c->pid = inv->compositor;
        fdinfo_fields(inv, c, contents);
    }
    closedir(dir);
    if (!same_process(inv->compositor, inv->compositor_start)) {
        inv->association = TEMPORARILY_UNAVAILABLE;
        for (size_t i = 0; i < json_object_array_length(inv->gpus); ++i)
            json_object_object_add(json_object_array_get_idx(inv->gpus, i),
                                   "compositor_has_open_drm_fd", NULL);
    } else if (checked) {
        inv->association = AVAILABLE;
        for (size_t i = 0; i < json_object_array_length(inv->gpus); ++i) {
            json_object *gpu = json_object_array_get_idx(inv->gpus, i);
            if (!json_object_object_get(gpu, "compositor_has_open_drm_fd"))
                json_object_object_add(gpu, "compositor_has_open_drm_fd", json_object_new_boolean(false));
        }
    } else inv->association = PERMISSION_DENIED;
}

void discover_gpu(struct inventory *inv)
{
    pci_devices(inv);
    drm_devices(inv);
    compositor_drm(inv);
    for (size_t i = 0; i < json_object_array_length(inv->gpus); ++i)
        driver_metrics(inv, json_object_array_get_idx(inv->gpus, i));
}
