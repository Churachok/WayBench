#ifndef WB_COLLECTOR_H
#define WB_COLLECTOR_H

#include "waybench.h"

struct field {
    char key[NAME_LEN], name[NAME_LEN];
    const char *unit;
    uint64_t scale;
    enum status availability;
};

enum parser { KEY_VALUE, CPU_STAT, PROCESS_STAT, PSI, NUMERIC, PERF, DRM_FDINFO, NVML };
struct run_sample {
    struct reading *values;
    char *scratch;
    size_t scratch_size;
    uint64_t timestamp;
    enum mode mode;
};

struct collector;
struct collector_ops {
    void (*probe)(struct collector *, struct run_sample *);
    void (*init)(struct collector *);
    void (*sample)(struct collector *, struct run_sample *);
    void (*reset)(struct collector *);
    void (*destroy)(struct collector *);
};

struct collector {
    const struct collector_ops *ops;
    struct field *fields;
    size_t count, capacity, offset;
    char *path, *device, *label, *runtime_path;
    char reason[160];
    int fd, error;
    enum parser parser;
    enum mode minimum;
    uint64_t history[4], last_sample, period, aux, config, range;
    pid_t pid;
    int cpu;
    void *state;
    enum status availability;
};

struct inventory {
    struct collector *sources;
    size_t count, capacity, metrics;
    json_object *hardware, *software, *interfaces, *wayland, *gpus, *display;
    pid_t compositor;
    uint64_t compositor_start, probe_address_limit, inherited_address_limit;
    char compositor_name[NAME_LEN];
    enum status association, window_status;
    char window_reason[160];
    bool failed;
};

struct collector *source_add(struct inventory *, enum parser, enum mode,
                            const char *path, const char *device, const char *label);
void field_add(struct inventory *, struct collector *, const char *key,
               const char *name, const char *unit, uint64_t scale);
void sources_probe(struct inventory *);
void inventory_destroy(struct inventory *);
bool inventory_init(struct inventory *, const struct options *);
void discover_gpu(struct inventory *);
bool gpu_suspended(const char *device_path);
void discover_optional_libraries(struct inventory *);
void discover_sensors(struct inventory *);
void discover_perf(struct inventory *);
void discover_processes(struct inventory *);
void discover_wayland(struct inventory *, const struct options *);
json_object *capabilities_json(const struct inventory *, const struct options *);
json_object *schema_json(const struct inventory *);
enum status scenario_status(const struct inventory *, const struct scenario *,
                            const char **reason);
const char *category(const struct collector *);
int perf_open(uint32_t type, uint64_t config, pid_t pid, int cpu, bool disabled);
struct perf_root { pid_t tid; uint64_t start; };
struct perf_root *perf_tasks(pid_t pid, size_t *count);
bool perf_scale(uint64_t raw, uint64_t enabled, uint64_t running, uint64_t *result);
extern const struct collector_ops perf_ops;
#define WB_NVML_FIELDS 8
bool nvml_allocated_vram(uint64_t total, uint64_t free_bytes, uint64_t reserved, uint64_t *allocated);
extern const struct collector_ops nvml_ops;

#endif
