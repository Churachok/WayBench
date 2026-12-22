#include "collector.h"

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>

static void numeric(struct inventory *inv, enum mode mode, const char *path, const char *device,
                    const char *label, const char *name, const char *unit, uint64_t period)
{
    struct collector *c = source_add(inv, NUMERIC, mode, path, device, label);
    if (c) c->period = period;
    field_add(inv, c, "value", name, unit, 1);
}

static enum status discover_power(struct inventory *inv)
{
    const char *base = "/sys/class/powercap";
    DIR *dir = opendir(base);
    if (!dir) return UNSUPPORTED;
    bool found = false;
    for (struct dirent *entry; (entry = readdir(dir)); ) {
        char zone[PATH_MAX], path[PATH_MAX], resolved[PATH_MAX];
        if (entry->d_name[0] == '.' || !append_path(zone, base, entry->d_name) ||
            !append_path(path, zone, "energy_uj") || !realpath(zone, resolved)) continue;
        char max_file[PATH_MAX], name_file[PATH_MAX], device[PATH_MAX + 6];
        if (!append_path(max_file, zone, "max_energy_range_uj") ||
            !append_path(name_file, zone, "name")) continue;
        struct reading limit = read_number(max_file);
        if (!strchr(entry->d_name, ':') && limit.status == UNSUPPORTED &&
            read_number(path).status == UNSUPPORTED) continue;
        snprintf(device, sizeof(device), "power:%s", resolved);
        json_object *name = read_kernel_text(name_file);
        struct collector *c = source_add(inv, NUMERIC, LIGHT, path, device,
                                         name ? json_object_get_string(name) : entry->d_name);
        json_object_put(name);
        if (!c) break;
        found = true;
        c->range = limit.status == AVAILABLE ? limit.value : 0;
        field_add(inv, c, "value", "energy_uj", "uJ", 1);
        field_add(inv, c, "delta", "energy_delta_uj", "uJ", 1);
        field_add(inv, c, "wrap_or_reset", "energy_wrap_or_reset", "bool", 1);
    }
    closedir(dir);
    return found ? NOT_TESTED : UNSUPPORTED;
}

static const char *gpu_for_sensor(const struct inventory *inv, const char *sensor)
{
    for (size_t i = 0; i < json_object_array_length(inv->gpus); ++i) {
        json_object *entry = json_object_array_get_idx(inv->gpus, i);
        json_object *path = json_object_object_get(entry, "sysfs_path");
        const char *s = json_object_get_string(path);
        if (!s) continue;
        size_t len = strlen(s);
        if (!strncmp(sensor, s, len) && sensor[len] == '/')
            return json_object_get_string(json_object_object_get(entry, "id"));
    }
    return NULL;
}

static void discover_hwmon(struct inventory *inv)
{
    const char *base = "/sys/class/hwmon";
    DIR *dir = opendir(base);
    if (!dir) return;
    for (struct dirent *entry; (entry = readdir(dir)); ) {
        char sensor[PATH_MAX], resolved[PATH_MAX], path[PATH_MAX], device[PATH_MAX + 8];
        if (entry->d_name[0] == '.' || !append_path(sensor, base, entry->d_name) ||
            !realpath(sensor, resolved) || !append_path(path, sensor, "name")) continue;
        json_object *name = read_kernel_text(path);
        const char *gpu = gpu_for_sensor(inv, resolved);
        if (gpu) snprintf(device, sizeof(device), "%s", gpu);
        else snprintf(device, sizeof(device), "thermal:%s", resolved);
        DIR *files = opendir(sensor);
        if (files) {
            for (struct dirent *file; (file = readdir(files)); ) {
                const char *key = file->d_name;
                size_t len = strlen(key);
                const char *unit = NULL, *metric = NULL;
                if (len < 7 || !append_path(path, sensor, key)) continue;
                if (!strncmp(key, "temp", 4) && !strcmp(key + len - 6, "_input")) {
                    unit = "mC"; metric = "temperature_millicelsius";
                } else if (!strncmp(key, "fan", 3) && !strcmp(key + len - 6, "_input")) {
                    unit = "RPM"; metric = "fan_speed_rpm";
                } else if (!strncmp(key, "power", 5) && len > 8 &&
                           !strcmp(key + len - 8, "_average")) {
                    unit = "uW"; metric = "average_power_uw";
                } else if (!strncmp(key, "energy", 6) && !strcmp(key + len - 6, "_input")) {
                    unit = "uJ"; metric = "energy_uj";
                }
                if (!metric) continue;
                char label[PATH_MAX], label_file[PATH_MAX], label_name[NAME_LEN];
                size_t index_len = (size_t)(strrchr(key, '_') - key);
                if (index_len + sizeof("_label") > sizeof(label_name)) continue;
                memcpy(label_name, key, index_len);
                strcpy(label_name + index_len, "_label");
                json_object *description = append_path(label_file, sensor, label_name) ?
                    read_kernel_text(label_file) : NULL;
                snprintf(label, sizeof(label), "%s/%s/%s", entry->d_name,
                         name ? json_object_get_string(name) : "hwmon",
                         description ? json_object_get_string(description) : key);
                numeric(inv, STANDARD, path, device, label, metric, unit, 5 * NS_PER_SEC);
                json_object_put(description);
            }
            closedir(files);
        }
        json_object_put(name);
    }
    closedir(dir);
}

static void discover_battery(struct inventory *inv)
{
    const char *base = "/sys/class/power_supply";
    DIR *dir = opendir(base);
    if (!dir) return;
    static const char *const keys[] = {"energy_now", "power_now", "voltage_now",
        "current_now", "charge_now", "capacity"};
    static const char *const names[] = {"energy_uwh", "power_uw", "voltage_uv", "current_ua",
        "charge_uah", "capacity_percent"};
    static const char *const units[] = {"uWh", "uW", "uV", "uA", "uAh", "%"};
    json_object *supplies = json_object_new_array();
    json_object_object_add(inv->hardware, "power_supplies", supplies);
    for (struct dirent *entry; (entry = readdir(dir)); ) {
        char item[PATH_MAX], path[PATH_MAX], device[NAME_LEN + 160];
        if (entry->d_name[0] == '.' || !append_path(item, base, entry->d_name) ||
            !append_path(path, item, "type")) continue;
        json_object *type = read_kernel_text(path);
        if (!type) continue;
        json_object *meta = json_object_new_object();
        json_object_object_add(meta, "name", json_object_new_string(entry->d_name));
        json_object_object_add(meta, "type", type);
        json_object_array_add(supplies, meta);
        if (append_path(path, item, "online"))
            json_object_object_add(meta, "online", read_kernel_text(path));
        if (strcmp(json_object_get_string(type), "Battery")) continue;
        if (append_path(path, item, "status"))
            json_object_object_add(meta, "status", read_kernel_text(path));
        snprintf(device, sizeof(device), "power:%s", entry->d_name);
        for (size_t i = 0; i < ARRAY_LEN(keys); ++i)
            if (append_path(path, item, keys[i]))
                numeric(inv, LIGHT, path, device, "power_supply", names[i], units[i], 0);
    }
    closedir(dir);
}

static void discover_thermal(struct inventory *inv)
{
    const char *root = "/sys/class/thermal";
    DIR *dir = opendir(root);
    if (!dir) return;
    for (struct dirent *entry; (entry = readdir(dir)); ) {
        char base[PATH_MAX], path[PATH_MAX], device[PATH_MAX + 8], resolved[PATH_MAX];
        uint64_t index;
        if (strncmp(entry->d_name, "thermal_zone", 12) || !parse_u64(entry->d_name + 12, &index) ||
            !append_path(base, root, entry->d_name) || !realpath(base, resolved) ||
            !append_path(path, base, "type")) continue;
        json_object *name = read_kernel_text(path);
        snprintf(device, sizeof(device), "thermal:%s", resolved);
        if (append_path(path, base, "temp"))
            numeric(inv, STANDARD, path, device, name ? json_object_get_string(name) : entry->d_name,
                    "temperature_millicelsius", "mC", 5 * NS_PER_SEC);
        json_object_put(name);
    }
    closedir(dir);
}

void discover_sensors(struct inventory *inv)
{
    size_t before = inv->count;
    enum status powercap = discover_power(inv);
    json_object_object_add(inv->interfaces, "powercap",
        status_json(powercap, powercap == UNSUPPORTED ? "Домены energy_uj не обнаружены"
                    : "Доступность чтения указана для каждого домена в metrics"));
    if (inv->count > before)
        json_object_object_add(inv->interfaces, "powercap_domains",
                               json_object_new_uint64(inv->count - before));
    discover_hwmon(inv);
    discover_thermal(inv);
    discover_battery(inv);
}
