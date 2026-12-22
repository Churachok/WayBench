#include "benchmark.h"

#include <inttypes.h>
#include <string.h>
#include <unistd.h>

static void csv_text(FILE *f, const char *text)
{
    fputc('"', f);
    for (; *text; ++text) {
        if (*text == '"') fputc('"', f);
        fputc(*text, f);
    }
    fputc('"', f);
}

static FILE *open_csv(const char *dir, const char *name)
{
    char path[PATH_MAX];
    if (!append_path(path, dir, name)) return NULL;
    return fopen(path, "wx");
}

static bool close_csv(FILE *f)
{
    bool ok = !ferror(f) && fflush(f) == 0 && fsync(fileno(f)) == 0;
    if (fclose(f) != 0) ok = false;
    return ok;
}

static void identification(FILE *f, struct identity id, uint64_t time)
{
    fprintf(f, "%s,%s,%u,%" PRIu64, id.run, id.scenario, id.repetition, time);
}

static void reading_value(FILE *f, const struct reading *r, bool is_signed)
{
    if (!r || r->status != AVAILABLE) return;
    if (is_signed) fprintf(f, "%" PRId64, (int64_t)r->value);
    else fprintf(f, "%" PRIu64, r->value);
}

static int export_metrics(const char *dir, struct identity id, const struct inventory *inv,
                          const struct options *o, const struct result_buffer *buffer)
{
    FILE *f = open_csv(dir, "metrics.csv");
    if (!f) return -1;
    fputs("run_id,scenario_id,repetition_id,timestamp_ns,group,device_id,collector,metric,unit,value,status,source_read_begin_ns,source_read_end_ns\n", f);
    if (o->calibration == CAL_CONTROL || o->calibration == CAL_EMPTY)
        return close_csv(f) ? 0 : -1;
    for (size_t sample = 0; sample < buffer->count && !ferror(f); ++sample) {
        const struct reading *values = buffer->values + sample * inv->metrics;
        for (size_t i = 0; i < inv->count; ++i) {
            const struct collector *c = &inv->sources[i];
            if (c->minimum > o->mode) continue;
            for (size_t j = 0; j < c->count; ++j) {
                const struct field *field = &c->fields[j];
                identification(f, id, buffer->points[sample].timestamp);
                fprintf(f, ",%s,", category(c));
                csv_text(f, c->device);
                fputc(',', f);
                csv_text(f, c->label);
                fputc(',', f);
                csv_text(f, field->name);
                fprintf(f, ",%s,", field->unit);
                const struct reading *r = &values[c->offset + j];
                reading_value(f, r, unit_signed(field->unit));
                fprintf(f, ",%s,", status_name(r->status));
                const struct source_time *at = &buffer->times[sample * inv->count + i];
                if (at->begin_ns) fprintf(f, "%" PRIu64 ",%" PRIu64, at->begin_ns, at->end_ns);
                else fputc(',', f);
                fputc('\n', f);
            }
        }
    }
    return close_csv(f) ? 0 : -1;
}

static size_t index_of(const struct inventory *inv, const char *device, const char *name)
{
    for (size_t i = 0; i < inv->count; ++i) {
        const struct collector *c = &inv->sources[i];
        if (strcmp(c->device, device)) continue;
        for (size_t j = 0; j < c->count; ++j)
            if (!strcmp(c->fields[j].name, name)) return c->offset + j;
    }
    return SIZE_MAX;
}

static void percent(FILE *f, uint64_t delta, uint64_t span)
{
    if (span) fprintf(f, "%.6Lf", 100.0L * delta / span);
}

static void cpu_ticks_percent(FILE *f, const struct reading *before, const struct reading *after,
                              uint64_t elapsed, long ticks)
{
    if (ticks > 0 && elapsed && before->status == AVAILABLE && after->status == AVAILABLE &&
        after->value >= before->value)
        fprintf(f, "%.6Lf", 100.0L * (after->value - before->value) * NS_PER_SEC / ticks / elapsed);
}

static void cpu_total(FILE *f, const struct reading *current, const struct reading *previous)
{
    uint64_t total = 0;
    for (size_t i = 0; i < 8; ++i) {
        if (current[i].status != AVAILABLE || previous[i].status != AVAILABLE ||
            previous[i].value > current[i].value || current[i].value - previous[i].value > UINT64_MAX - total)
            return;
        total += current[i].value - previous[i].value;
    }
    if (total && current[8].status == AVAILABLE && previous[8].status == AVAILABLE &&
        current[8].value >= previous[8].value && current[8].value - previous[8].value <= total)
        percent(f, current[8].value - previous[8].value, total);
}

static void uss(FILE *f, const struct reading *values, size_t clean, size_t dirty)
{
    if (clean != SIZE_MAX && dirty != SIZE_MAX &&
        values[clean].status == AVAILABLE && values[dirty].status == AVAILABLE &&
        values[clean].value <= UINT64_MAX - values[dirty].value)
        fprintf(f, "%" PRIu64, values[clean].value + values[dirty].value);
}

static const struct { enum resource_field field; const char *name; } resource_fields[] = {
    {RES_USER, "cpu_user_ticks"}, {RES_SYSTEM, "cpu_system_ticks"},
    {RES_RSS, "rss_bytes"}, {RES_PSS, "pss_bytes"}, {RES_USS, "uss_bytes"},
    {RES_VSS, "vss_bytes"}, {RES_PEAK, "peak_rss_bytes"}, {RES_THREADS, "threads"},
    {RES_FDS, "open_fds"}, {RES_READ, "read_bytes"}, {RES_WRITE, "write_bytes"},
    {RES_VOLUNTARY, "voluntary_switches"}, {RES_INVOLUNTARY, "involuntary_switches"},
    {RES_MINOR, "minor_faults"}, {RES_MAJOR, "major_faults"}
};

static struct reading sum_ticks(const struct reading *user, const struct reading *system)
{
    if (user->status != AVAILABLE || system->status != AVAILABLE ||
        user->value > UINT64_MAX - system->value)
        return (struct reading){0, NOT_TESTED};
    return (struct reading){user->value + system->value, AVAILABLE};
}

static uint64_t elapsed_ns(uint64_t a, uint64_t b)
{
    return a > b && b ? a - b : 0;
}

static void frame_cpu_percent(FILE *f, const struct process_frame *before,
                              const struct process_frame *after, long ticks)
{
    struct reading a = sum_ticks(&after->readings[RES_USER], &after->readings[RES_SYSTEM]);
    struct reading b = sum_ticks(&before->readings[RES_USER], &before->readings[RES_SYSTEM]);
    cpu_ticks_percent(f, &b, &a, elapsed_ns(after->cpu_timestamp, before->cpu_timestamp), ticks);
}

static uint64_t read_end(const struct inventory *inv, const struct result_buffer *buffer,
                         size_t sample, size_t index)
{
    for (size_t i = 0; i < inv->count; ++i) {
        const struct collector *c = &inv->sources[i];
        if (index >= c->offset && index - c->offset < c->count)
            return buffer->times[sample * inv->count + i].end_ns;
    }
    return 0;
}

static void frame_csv(FILE *f, const struct process_frame *frame, bool workload)
{
    fputc(',', f);
    if (frame->cpu_timestamp) fprintf(f, "%" PRIu64, frame->cpu_timestamp);
    for (size_t j = 0; j < ARRAY_LEN(resource_fields); ++j) {
        if (workload && resource_fields[j].field >= RES_RSS && resource_fields[j].field <= RES_USS) continue;
        fputc(',', f);
        reading_value(f, &frame->readings[resource_fields[j].field], false);
    }
}

static int export_main(const char *dir, struct identity id, const struct inventory *inv,
                       const struct result_buffer *buffer)
{
    FILE *f = open_csv(dir, "samples.csv");
    if (!f) return -1;
    fputs("run_id,scenario_id,repetition_id,timestamp_ns,interval_ns,scheduled_ns,"
          "lateness_ns,missed_intervals,benchmark_collection_duration_ns,benchmark_buffer_bytes,"
          "benchmark_cpu_user_ns,benchmark_cpu_system_ns,benchmark_cpu_percent,"
          "benchmark_minor_faults,benchmark_major_faults,benchmark_voluntary_switches,"
          "benchmark_involuntary_switches,system_cpu_percent,system_mem_available_bytes,"
          "benchmark_rss_bytes,benchmark_pss_bytes,benchmark_uss_bytes,benchmark_read_bytes,"
          "benchmark_write_bytes,compositor_cpu_percent,compositor_rss_bytes,compositor_pss_bytes,"
          "compositor_uss_bytes,workload_rss_bytes,workload_pss_bytes,workload_uss_bytes,"
          "workload_cpu_percent,benchmark_cpu_timestamp_ns,benchmark_vss_bytes,benchmark_peak_rss_bytes,"
          "benchmark_threads,benchmark_open_fds,benchmark_read_calls,benchmark_write_calls,"
          "parent_cpu_percent,compositor_cpu_timestamp_ns", f);
    static const char *const roles[] = {"parent", "workload"};
    for (size_t r = 0; r < ARRAY_LEN(roles); ++r) {
        fprintf(f, ",%s_cpu_timestamp_ns", roles[r]);
        for (size_t j = 0; j < ARRAY_LEN(resource_fields); ++j) {
            if (r == 1 && resource_fields[j].field >= RES_RSS && resource_fields[j].field <= RES_USS) continue;
            fprintf(f, ",%s_%s", roles[r], resource_fields[j].name);
        }
    }
    fputc('\n', f);
    size_t cpu = index_of(inv, "cpu", "system_cpu_user_ticks");
    size_t mem = index_of(inv, "system", "mem_available_bytes");
    size_t rss = index_of(inv, "benchmark", "rss_bytes");
    size_t pss = index_of(inv, "benchmark", "pss_bytes");
    size_t clean = index_of(inv, "benchmark", "private_clean_bytes");
    size_t dirty = index_of(inv, "benchmark", "private_dirty_bytes");
    size_t read = index_of(inv, "benchmark", "read_bytes");
    const size_t extra[] = {index_of(inv, "benchmark", "vss_bytes"),
        index_of(inv, "benchmark", "peak_rss_bytes"), index_of(inv, "benchmark", "threads"),
        SIZE_MAX, index_of(inv, "benchmark", "read_calls"), index_of(inv, "benchmark", "write_calls")};
    size_t write = index_of(inv, "benchmark", "write_bytes");
    size_t comp_cpu = index_of(inv, "compositor", "cpu_user_ticks");
    size_t comp_rss = index_of(inv, "compositor", "rss_bytes");
    size_t comp_pss = index_of(inv, "compositor", "pss_bytes");
    size_t comp_clean = index_of(inv, "compositor", "private_clean_bytes");
    size_t comp_dirty = index_of(inv, "compositor", "private_dirty_bytes");
    long ticks = sysconf(_SC_CLK_TCK);
    for (size_t i = 0; i < buffer->count && !ferror(f); ++i) {
        const struct point *p = &buffer->points[i];
        const struct reading *now = buffer->values + i * inv->metrics;
        const struct reading *before = i > 0 ? now - inv->metrics : NULL;
        identification(f, id, p->timestamp);
        fprintf(f, ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%zu,",
                   p->elapsed, p->scheduled, p->timestamp > p->scheduled ?
                   p->timestamp - p->scheduled : 0, p->missed, p->collection, buffer->bytes);
        if (p->usage_available)
            fprintf(f, "%" PRIu64 ",%" PRIu64 ",", timeval_ns(p->usage.ru_utime), timeval_ns(p->usage.ru_stime));
        else fputs(",,", f);
        if (i && p->usage_available && buffer->points[i - 1].usage_available) {
            const struct rusage *prev = &buffer->points[i - 1].usage;
            uint64_t a = timeval_ns(p->usage.ru_utime) + timeval_ns(p->usage.ru_stime);
            uint64_t b = timeval_ns(prev->ru_utime) + timeval_ns(prev->ru_stime);
            if (a >= b) percent(f, a - b, elapsed_ns(p->usage_timestamp, buffer->points[i - 1].usage_timestamp));
        }
        if (p->usage_available)
            fprintf(f, ",%ld,%ld,%ld,%ld,", p->usage.ru_minflt, p->usage.ru_majflt,
                    p->usage.ru_nvcsw, p->usage.ru_nivcsw);
        else fputs(",,,,,", f);
        if (before && cpu != SIZE_MAX) cpu_total(f, now + cpu, before + cpu);
        const size_t first[] = {mem, rss, pss};
        for (size_t j = 0; j < ARRAY_LEN(first); ++j) {
            fputc(',', f);
            if (first[j] != SIZE_MAX) reading_value(f, &now[first[j]], false);
        }
        fputc(',', f);
        uss(f, now, clean, dirty);
        fputc(',', f);
        if (read != SIZE_MAX) reading_value(f, &now[read], false);
        fputc(',', f);
        if (write != SIZE_MAX) reading_value(f, &now[write], false);
        fputc(',', f);
        uint64_t comp_stamp = comp_cpu != SIZE_MAX ? read_end(inv, buffer, i, comp_cpu) : 0;
        if (before && comp_cpu != SIZE_MAX) {
            struct reading a = sum_ticks(&now[comp_cpu], &now[comp_cpu + 1]);
            struct reading b = sum_ticks(&before[comp_cpu], &before[comp_cpu + 1]);
            cpu_ticks_percent(f, &b, &a, elapsed_ns(comp_stamp, read_end(inv, buffer, i - 1, comp_cpu)), ticks);
        }
        fputc(',', f);
        if (comp_rss != SIZE_MAX) reading_value(f, &now[comp_rss], false);
        fputc(',', f);
        if (comp_pss != SIZE_MAX) reading_value(f, &now[comp_pss], false);
        fputc(',', f);
        uss(f, now, comp_clean, comp_dirty);
        const enum resource_field wm[] = {RES_RSS, RES_PSS, RES_USS};
        for (size_t j = 0; j < ARRAY_LEN(wm); ++j) {
            fputc(',', f);
            reading_value(f, &p->workload.readings[wm[j]], false);
        }
        fputc(',', f);
        if (i) frame_cpu_percent(f, &buffer->points[i - 1].workload, &p->workload, ticks);
        fputc(',', f);
        if (p->usage_available) fprintf(f, "%" PRIu64, p->usage_timestamp);
        for (size_t j = 0; j < ARRAY_LEN(extra); ++j) {
            fputc(',', f);
            if (j == 3) reading_value(f, &p->benchmark_fds, false);
            else if (extra[j] != SIZE_MAX) reading_value(f, &now[extra[j]], false);
        }
        fputc(',', f);
        if (i) frame_cpu_percent(f, &buffer->points[i - 1].parent, &p->parent, ticks);
        fputc(',', f);
        if (comp_stamp) fprintf(f, "%" PRIu64, comp_stamp);
        frame_csv(f, &p->parent, false);
        frame_csv(f, &p->workload, true);
        fputc('\n', f);
    }
    return close_csv(f) ? 0 : -1;
}

int export_samples(const char *dir, struct identity id, const struct inventory *inv,
                   const struct options *o, const struct result_buffer *buffer)
{
    int samples = export_main(dir, id, inv, buffer);
    int metrics = export_metrics(dir, id, inv, o, buffer);
    return samples < 0 || metrics < 0 ? -1 : 0;
}
