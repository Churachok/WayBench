#include "collector.h"

#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

struct utilization { unsigned gpu, memory; };
struct memory_info { unsigned long long total, free, used; };

struct nvml {
    void *lib, *device;
    bool initialized;
    int (*shutdown)(void);
    int (*utilization)(void *, struct utilization *);
    int (*memory)(void *, struct memory_info *);
    int (*temperature)(void *, unsigned, unsigned *);
    int (*power)(void *, unsigned *);
};

static void symbol(void *lib, const char *name, void *target, size_t size)
{
    void *ptr = dlsym(lib, name);
    if (size == sizeof(ptr)) memcpy(target, &ptr, size);
}

static enum status nv_status(int code)
{
    switch (code) {
    case 0: return AVAILABLE;
    case 3: return UNSUPPORTED;
    case 4: return PERMISSION_DENIED;
    case 6:
    case 10:
    case 15: return TEMPORARILY_UNAVAILABLE;
    case 9:
    case 12:
    case 13: return DEPENDENCY_MISSING;
    default: return READ_ERROR;
    }
}

static void nv_destroy(struct collector *c)
{
    struct nvml *api = c->state;
    if (!api) return;
    if (api->initialized) api->shutdown();
    if (api->lib) dlclose(api->lib);
    free(api);
    c->state = NULL;
}

static void nv_init(struct collector *c)
{
    if (gpu_suspended(c->path)) {
        c->error = TEMPORARILY_UNAVAILABLE;
        snprintf(c->reason, sizeof(c->reason), "GPU находится в runtime suspend");
        return;
    }
    struct nvml *api = calloc(1, sizeof(*api));
    if (!api) { c->error = READ_ERROR; return; }
    c->state = api;
    api->lib = dlopen("libnvidia-ml.so.1", RTLD_LOCAL | RTLD_NOW);
    c->error = DEPENDENCY_MISSING;
    if (!api->lib) {
        snprintf(c->reason, sizeof(c->reason), "Не удалось загрузить libnvidia-ml.so.1");
        goto fail;
    }
    int (*init)(void) = NULL;
    int (*device)(const char *, void **) = NULL;
    symbol(api->lib, "nvmlInit_v2", &init, sizeof(init));
    symbol(api->lib, "nvmlShutdown", &api->shutdown, sizeof(api->shutdown));
    symbol(api->lib, "nvmlDeviceGetHandleByPciBusId_v2", &device, sizeof(device));
    if (!init || !api->shutdown || !device) {
        snprintf(c->reason, sizeof(c->reason), "NVML не экспортирует ожидаемый ABI");
        goto fail;
    }
    int result = init();
    c->error = nv_status(result);
    if (result != 0) goto api_error;
    api->initialized = true;
    const char *pci = strrchr(c->path, '/');
    result = device(pci ? pci + 1 : c->path, &api->device);
    c->error = nv_status(result);
    if (result != 0) goto api_error;
    symbol(api->lib, "nvmlDeviceGetUtilizationRates", &api->utilization, sizeof(api->utilization));
    symbol(api->lib, "nvmlDeviceGetMemoryInfo", &api->memory, sizeof(api->memory));
    symbol(api->lib, "nvmlDeviceGetTemperature", &api->temperature, sizeof(api->temperature));
    symbol(api->lib, "nvmlDeviceGetPowerUsage", &api->power, sizeof(api->power));
    return;

api_error:
    snprintf(c->reason, sizeof(c->reason), "Код ошибки NVML: %d", result);
fail:
    nv_destroy(c);
}

static void nv_reset(struct collector *c)
{
    c->last_sample = 0;
}

static void nv_sample(struct collector *c, struct run_sample *sample)
{
    struct reading *out = sample->values + c->offset;
    struct nvml *api = c->state;
    for (size_t i = 0; i < c->count; ++i)
        out[i] = (struct reading){0, api ? UNSUPPORTED : (enum status)c->error};
    if (!api) return;
    struct utilization usage = {0};
    struct memory_info memory = {0};
    unsigned temperature = 0, power = 0;
    if (api->utilization) {
        enum status status = nv_status(api->utilization(api->device, &usage));
        out[0] = (struct reading){usage.gpu, status};
    }
    if (api->memory) {
        enum status status = nv_status(api->memory(api->device, &memory));
        out[1] = (struct reading){memory.used, status};
        out[2] = (struct reading){memory.total, status};
    }
    if (api->temperature) {
        enum status status = nv_status(api->temperature(api->device, 0, &temperature));
        out[3] = (struct reading){temperature, status};
    }
    if (api->power) {
        enum status status = nv_status(api->power(api->device, &power));
        out[4] = (struct reading){power, status};
    }
}

static void nv_probe(struct collector *c, struct run_sample *sample)
{
    nv_init(c);
    nv_sample(c, sample);
    c->availability = sample->values[c->offset].status;
    for (size_t i = 0; i < c->count; ++i)
        if (sample->values[c->offset + i].status == AVAILABLE) c->availability = AVAILABLE;
    nv_destroy(c);
}

const struct collector_ops nvml_ops = {nv_probe, nv_init, nv_sample, nv_reset, nv_destroy};
