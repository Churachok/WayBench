#include "benchmark.h"

#include <errno.h>
#include <string.h>

uint64_t timeval_ns(struct timeval t)
{
    return (uint64_t)t.tv_sec * NS_PER_SEC + (uint64_t)t.tv_usec * 1000;
}

uint64_t effective_limit(uint64_t requested, uint64_t inherited)
{
    return requested < inherited ? requested : inherited;
}

uint64_t worker_budget(const struct options *o, bool graphics)
{
    return o->memory - o->memory / 4 - (graphics ? o->workload_memory : 0);
}

json_object *rusage_json(const struct rusage *r)
{
    if (!r) return NULL;
    json_object *obj = json_object_new_object();
    json_object_object_add(obj, "cpu_user_ns", json_object_new_uint64(timeval_ns(r->ru_utime)));
    json_object_object_add(obj, "cpu_system_ns", json_object_new_uint64(timeval_ns(r->ru_stime)));
    json_object_object_add(obj, "peak_rss_bytes", json_object_new_uint64((uint64_t)r->ru_maxrss * 1024));
    json_object_object_add(obj, "minor_faults", json_object_new_int64(r->ru_minflt));
    json_object_object_add(obj, "major_faults", json_object_new_int64(r->ru_majflt));
    json_object_object_add(obj, "voluntary_switches", json_object_new_int64(r->ru_nvcsw));
    json_object_object_add(obj, "involuntary_switches", json_object_new_int64(r->ru_nivcsw));
    json_object_object_add(obj, "fs_input_operations", json_object_new_int64(r->ru_inblock));
    json_object_object_add(obj, "fs_output_operations", json_object_new_int64(r->ru_oublock));
    return obj;
}

static struct reading counter(const char *text, const char *key, enum status status)
{
    struct reading result = {0, status};
    if (status == AVAILABLE) result.status = read_counter(text, key, 1, &result.value);
    return result;
}

void process_frame_read(int dir, pid_t pid, bool heavy, struct process_frame *out)
{
    *out = (struct process_frame){0};
    for (size_t i = 0; i < RES_COUNT; ++i)
        out->readings[i].status = pid <= 0 ? NOT_TESTED : TEMPORARILY_UNAVAILABLE;
    if (dir < 0 || pid <= 0) return;
    char text[8192];
    struct reading *v = out->readings;
    uint64_t fields[50] = {0};
    if (read_at_text(dir, "stat", text, sizeof(text)) >= 0) {
        out->cpu_timestamp = monotonic_ns();
        if (parse_proc_stat(text, fields)) {
            v[RES_USER] = (struct reading){fields[10], AVAILABLE};
            v[RES_SYSTEM] = (struct reading){fields[11], AVAILABLE};
            v[RES_MINOR] = (struct reading){fields[6], AVAILABLE};
            v[RES_MAJOR] = (struct reading){fields[8], AVAILABLE};
        } else v[RES_USER].status = v[RES_SYSTEM].status = READ_ERROR;
    } else v[RES_USER].status = v[RES_SYSTEM].status = status_errno(errno, true);
    enum status status = read_at_text(dir, "status", text, sizeof(text)) < 0 ?
        status_errno(errno, true) : AVAILABLE;
    v[RES_RSS] = counter(text, "VmRSS", status);
    v[RES_VSS] = counter(text, "VmSize", status);
    v[RES_PEAK] = counter(text, "VmHWM", status);
    v[RES_THREADS] = counter(text, "Threads", status);
    v[RES_VOLUNTARY] = counter(text, "voluntary_ctxt_switches", status);
    v[RES_INVOLUNTARY] = counter(text, "nonvoluntary_ctxt_switches", status);
    status = read_at_text(dir, "io", text, sizeof(text)) < 0 ? status_errno(errno, true) : AVAILABLE;
    v[RES_READ] = counter(text, "read_bytes", status);
    v[RES_WRITE] = counter(text, "write_bytes", status);
    v[RES_PSS].status = v[RES_USS].status = v[RES_FDS].status = NOT_TESTED;
    if (heavy) {
        struct process_memory m;
        memory_snapshot(pid, &m);
        v[RES_PSS] = m.pss;
        v[RES_USS] = m.uss;
        v[RES_FDS] = m.fds;
    }
}
