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
    fputs("run_id,scenario_id,repetition_id,timestamp_ns,group,device_id,collector,metric,unit,value,status\n", f);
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
                fprintf(f, ",%s\n", status_name(r->status));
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

static uint64_t tv_ns(struct timeval t)
{
    return (uint64_t)t.tv_sec * NS_PER_SEC + (uint64_t)t.tv_usec * 1000;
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
          "workload_cpu_percent\n", f);
    size_t cpu = index_of(inv, "cpu", "system_cpu_user_ticks");
    size_t mem = index_of(inv, "system", "mem_available_bytes");
    size_t rss = index_of(inv, "benchmark", "rss_bytes");
    size_t pss = index_of(inv, "benchmark", "pss_bytes");
    size_t clean = index_of(inv, "benchmark", "private_clean_bytes");
    size_t dirty = index_of(inv, "benchmark", "private_dirty_bytes");
    size_t read = index_of(inv, "benchmark", "read_bytes");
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
            fprintf(f, "%" PRIu64 ",%" PRIu64 ",", tv_ns(p->usage.ru_utime), tv_ns(p->usage.ru_stime));
        else fputs(",,", f);
        if (i && p->usage_available && buffer->points[i - 1].usage_available) {
            const struct rusage *prev = &buffer->points[i - 1].usage;
            uint64_t a = tv_ns(p->usage.ru_utime) + tv_ns(p->usage.ru_stime);
            uint64_t b = tv_ns(prev->ru_utime) + tv_ns(prev->ru_stime);
            if (a >= b) percent(f, a - b, p->elapsed);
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
        if (before && comp_cpu != SIZE_MAX &&
            now[comp_cpu].status == AVAILABLE && now[comp_cpu + 1].status == AVAILABLE &&
            before[comp_cpu].status == AVAILABLE && before[comp_cpu + 1].status == AVAILABLE) {
            struct reading a = {now[comp_cpu].value + now[comp_cpu + 1].value, AVAILABLE};
            struct reading b = {before[comp_cpu].value + before[comp_cpu + 1].value, AVAILABLE};
            cpu_ticks_percent(f, &b, &a, p->elapsed, ticks);
        }
        fputc(',', f);
        if (comp_rss != SIZE_MAX) reading_value(f, &now[comp_rss], false);
        fputc(',', f);
        if (comp_pss != SIZE_MAX) reading_value(f, &now[comp_pss], false);
        fputc(',', f);
        uss(f, now, comp_clean, comp_dirty);
        const struct reading *workload[] = {&p->workload_rss, &p->workload_pss, &p->workload_uss};
        for (size_t j = 0; j < ARRAY_LEN(workload); ++j) {
            fputc(',', f);
            reading_value(f, workload[j], false);
        }
        fputc(',', f);
        if (i) cpu_ticks_percent(f, &buffer->points[i - 1].workload_cpu_ticks,
                                 &p->workload_cpu_ticks, p->elapsed, ticks);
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
