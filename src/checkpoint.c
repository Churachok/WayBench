#include "checkpoint.h"

#include <errno.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static json_object *executable_hash(void)
{
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    int fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
    bool ok = ctx && fd >= 0 && EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) == 1;
    unsigned char data[16384], digest[32];
    unsigned size = 0;
    while (ok) {
        ssize_t n = read(fd, data, sizeof(data));
        if (!n) break;
        if (n < 0 || EVP_DigestUpdate(ctx, data, (size_t)n) != 1) ok = false;
    }
    if (ok) ok = EVP_DigestFinal_ex(ctx, digest, &size) == 1 && size == sizeof(digest);
    if (fd >= 0) close(fd);
    EVP_MD_CTX_free(ctx);
    if (!ok) return NULL;
    char hash[65];
    for (size_t i = 0; i < sizeof(digest); ++i) snprintf(hash + 2 * i, 3, "%02x", digest[i]);
    return json_object_new_string(hash);
}

static json_object *identity(const struct options *o, const struct inventory *inv)
{
    json_object *doc = json_object_new_object();
    json_object_object_add(doc, "format_version", json_object_new_int(WB_FORMAT_VERSION));
    json_object_object_add(doc, "waybench_version", json_object_new_string(WB_VERSION));
    json_object_object_add(doc, "boot_id", read_kernel_text("/proc/sys/kernel/random/boot_id"));
    json_object_object_add(doc, "online_cpus", read_kernel_text("/sys/devices/system/cpu/online"));
    json_object_object_add(doc, "binary_sha256", executable_hash());
    json_object_object_add(doc, "compositor_pid", json_object_new_int64(inv->compositor));
    json_object_object_add(doc, "compositor_start_ticks", json_object_new_uint64(inv->compositor_start));
    json_object_object_add(doc, "calibration", json_object_new_boolean(o->calibration != CAL_NONE));
    return doc;
}

static json_object *plan_options(const struct options *o)
{
    json_object *doc = json_object_new_object();
    static const char *const modes[] = {"light", "standard", "deep"};
    json_object_object_add(doc, "mode", json_object_new_string(modes[o->mode]));
    json_object_object_add(doc, "scenario", json_object_new_string(o->scenario));
    json_object_object_add(doc, "all", json_object_new_boolean(o->all));
    json_object_object_add(doc, "tty", json_object_new_boolean(o->require_tty));
    if (o->pid > 0) json_object_object_add(doc, "pid", json_object_new_int64(o->pid));
    if (o->compositor[0])
        json_object_object_add(doc, "compositor", json_object_new_string(o->compositor));
    if (o->mode == DEEP) {
        json_object_object_add(doc, "profile", json_object_new_string(o->profile));
        json_object_object_add(doc, "profile-scope", json_object_new_string(o->system_profile ? "system" : "thread"));
    }
    const struct { const char *key; uint64_t value; } numbers[] = {
        {"duration", o->duration / NS_PER_SEC}, {"interval", o->interval / NS_PER_MS},
        {"warmup", o->warmup / NS_PER_SEC}, {"cooldown", o->cooldown / NS_PER_SEC},
        {"memory-mib", o->memory / MIB}, {"workload-memory-mib", o->workload_memory / MIB},
        {"max-output-mib", o->output_limit / MIB},
        {"trace-buffer-kib", o->trace_bytes / 1024}, {"trace-ring-pages", o->trace_pages},
        {"repeat", o->repeat}, {"max-temp-c", o->max_temp_mc / 1000},
    };
    for (size_t i = 0; i < ARRAY_LEN(numbers); ++i)
        if (numbers[i].value || strcmp(numbers[i].key, "max-temp-c"))
            json_object_object_add(doc, numbers[i].key, json_object_new_uint64(numbers[i].value));
    return doc;
}

int checkpoint_plan(const char *root, const struct options *o, const struct inventory *inv, bool resume)
{
    json_object *doc = identity(o, inv);
    json_object *options = plan_options(o);
    json_object_object_add(doc, "options", json_object_get(options));
    int result = -1;
    if (resume) {
        char path[PATH_MAX];
        json_object *previous = append_path(path, root, "resume_identity.json") ? json_object_from_file(path) : NULL;
        json_object *saved = append_path(path, root, "resume_options.json") ? json_object_from_file(path) : NULL;
        if (json_object_object_get(doc, "boot_id") && json_object_object_get(doc, "binary_sha256") &&
            json_object_equal(doc, previous) && json_object_equal(options, saved)) result = 0;
        json_object_put(previous);
        json_object_put(saved);
    } else if (write_json(root, "resume_options.json", options) == 0) {
        result = write_json(root, "resume_identity.json", doc);
    }
    json_object_put(options);
    json_object_put(doc);
    return result;
}

int checkpoint_prepare(const char *dir, bool resume)
{
    if (mkdir(dir, 0700) == 0) return 0;
    if (errno != EEXIST || !resume) return -1;
    struct stat st;
    if (lstat(dir, &st) < 0 || !S_ISDIR(st.st_mode)) return -1;
    char file[PATH_MAX];
    if (!append_path(file, dir, "checkpoint.json")) return -1;
    json_object *marker = json_object_from_file(file);
    const char *result = json_object_get_string(json_object_object_get(marker, "result"));
    int terminal = result && !strcmp(result, "completed") ? 1 :
                   result && !strcmp(result, "skipped") ? 2 : 0;
    json_object_put(marker);
    if (terminal) return terminal;
    for (unsigned attempt = 1; attempt <= 999; ++attempt) {
        int n = snprintf(file, sizeof(file), "%s.attempt-%03u", dir, attempt);
        if (n < 0 || (size_t)n >= sizeof(file)) return -1;
        if (lstat(file, &st) == 0) continue;
        if (errno != ENOENT || rename(dir, file) < 0 || mkdir(dir, 0700) < 0) return -1;
        return 0;
    }
    errno = EOVERFLOW;
    return -1;
}

int checkpoint_commit(const char *dir, const char *result)
{
    json_object *doc = json_object_new_object();
    json_object_object_add(doc, "result", json_object_new_string(result));
    json_object_object_add(doc, "committed_monotonic_ns", json_object_new_uint64(monotonic_ns()));
    int status = write_json(dir, "checkpoint.json", doc);
    json_object_put(doc);
    return status;
}
