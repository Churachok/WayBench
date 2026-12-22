#include "collector.h"
#include "trace.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/perf_event.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void counter_tests(void)
{
    uint64_t n;
    assert(parse_u64("18446744073709551615", &n) && n == UINT64_MAX);
    assert(!parse_u64("18446744073709551616", &n));
    assert(!parse_u64("-1", &n));
    assert(!parse_scaled("2 illegitimate", &n, 1));
    assert(!parse_scaled("18446744073709551615 kB", &n, 1));
    assert(find_counter("MemAvailable: 4 kB\nMemTotal: 7 kB\n", "MemAvailable", 1, &n) && n == 4096);
    assert(!find_counter("MemAvailableCount: 7 kB\n", "MemAvailable", 1, &n));
    assert(!find_counter("MemAvailable: \nMemFree: 7 kB\n", "MemAvailable", 1, &n));
    int64_t signed_value;
    assert(parse_i64("-5500\n", &signed_value) && signed_value == -5500);
    assert(status_errno(EACCES, true) == PERMISSION_DENIED);
    assert(status_errno(ENOENT, true) == TEMPORARILY_UNAVAILABLE);
    assert(status_errno(ENOENT, false) == UNSUPPORTED);
}

static void recorded_stat(void)
{
    uint64_t fields[50] = {0};
    char text[8192];
    assert(read_at_text(AT_FDCWD, "tests/fixtures/proc-self-stat", text, sizeof(text)) > 0);
    assert(parse_proc_stat(text, fields));
    assert(fields[18] != 0);
    assert(parse_proc_stat("8 (name ) ) with spaces) S 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22",
                          fields));
    assert(fields[18] == 19);
    assert(!parse_proc_stat("8 (malformed) S 1 2", fields));
}

static void fdinfo_fixtures(void)
{
    static const char *const paths[] = {"intel-i915", "intel-xe", "amd-amdgpu", "nouveau"};
    static const char *const keys[] = {"drm-engine-render", "drm-cycles-rcs",
        "drm-engine-gfx", "drm-resident-vram"};
    uint64_t value;
    for (size_t i = 0; i < ARRAY_LEN(paths); ++i) {
        char path[PATH_MAX], data[8192];
        assert(append_path(path, "tests/fixtures", paths[i]));
        assert(read_at_text(AT_FDCWD, path, data, sizeof(data)) > 0);
        assert(find_counter(data, "drm-client-id", 1, &value) && value == 12);
        assert(find_counter(data, keys[i], 1, &value) && value > 0);
        assert(!find_counter(data, "drm-impossible-key", 1, &value));
        if (i == 3) assert(value == 2048);
    }
}

static void collector_lifecycle(void)
{
    char path[] = "/tmp/wb-counter-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    assert(write(fd, "92\n", 3) == 3);
    struct inventory inv = {0};
    struct collector *source = source_add(&inv, NUMERIC, LIGHT, path, "power:test", "energy");
    assert(source);
    source->range = 100;
    field_add(&inv, source, "value", "energy_uj", "uJ", 1);
    field_add(&inv, source, "delta", "energy_delta_uj", "uJ", 1);
    field_add(&inv, source, "wrap", "energy_wrap_or_reset", "bool", 1);
    sources_probe(&inv);
    assert(source->availability == AVAILABLE && source->fd == -1);
    source->ops->init(source);
    source->ops->reset(source);
    char scratch[256];
    struct reading readings[3];
    struct run_sample point = {readings, scratch, sizeof(scratch), NS_PER_SEC, LIGHT};
    source->ops->sample(source, &point);
    assert(readings[0].status == AVAILABLE && readings[0].value == 92);
    assert(readings[1].status == NOT_TESTED);
    assert(pwrite(fd, "10\n", 3, 0) == 3);
    point.timestamp += NS_PER_SEC;
    source->ops->sample(source, &point);
    assert(readings[1].status == TEMPORARILY_UNAVAILABLE);
    assert(readings[2].status == AVAILABLE && readings[2].value == 1);
    assert(pwrite(fd, "12\n", 3, 0) == 3);
    point.timestamp += NS_PER_SEC;
    source->ops->sample(source, &point);
    assert(readings[1].status == AVAILABLE && readings[1].value == 2);
    assert(readings[2].status == AVAILABLE && readings[2].value == 0);
    source->ops->destroy(source);
    assert(source->fd == -1);
    close(fd);
    assert(unlink(path) == 0);
    sources_probe(&inv);
    assert(source->availability == TEMPORARILY_UNAVAILABLE || source->availability == UNSUPPORTED);
    inventory_destroy(&inv);
}

static void memory_and_time(void)
{
    struct process_memory memory;
    memory_snapshot(getpid(), &memory);
    assert(memory.rss.status == AVAILABLE && memory.rss.value > 0);
    assert(memory.vss.status == AVAILABLE && memory.vss.value >= memory.rss.value);
    assert(memory.threads.status == AVAILABLE && memory.threads.value > 0);
    uint64_t start = monotonic_ns();
    assert(start && wait_until(start + NS_PER_MS) == 0);
    assert(monotonic_ns() >= start + NS_PER_MS);
}

static void multiplexing_tests(void)
{
    uint64_t result;
    assert(perf_scale(250, 100, 25, &result) && result == 1000);
    assert(perf_scale(7, 3, 2, &result) && result == 10);
    assert(perf_scale(UINT64_MAX, UINT64_MAX, UINT64_MAX, &result) && result == UINT64_MAX);
    assert(!perf_scale(UINT64_MAX, 2, 1, &result));
    assert(!perf_scale(10, 10, 0, &result));
    assert(!perf_scale(10, 9, 10, &result));
    assert(nvml_allocated_vram(12288, 9747, 361, &result) && result == 2180);
    assert(!nvml_allocated_vram(8, 9, 0, &result));
    assert(!nvml_allocated_vram(8, 7, 2, &result));
    assert(read_counter("MemAvailable: bad\n", "MemAvailable", 1, &result) == READ_ERROR);
    assert(read_counter("MemFree: 1 kB\n", "MemAvailable", 1, &result) == UNSUPPORTED);
}

static void bounded_trace_test(void)
{
    size_t page = sizeof(struct perf_event_mmap_page);
    unsigned char *mapping = calloc(1, page + 128);
    assert(mapping);
    struct perf_event_mmap_page *meta = (void *)mapping;
    struct perf_event_header headers[2] = {
        {PERF_RECORD_SAMPLE, 0, sizeof(struct perf_event_header)},
        {PERF_RECORD_SAMPLE, 0, sizeof(struct perf_event_header)},
    };
    memcpy(mapping + page, headers, sizeof(headers));
    meta->data_head = sizeof(headers);
    struct trace_ring ring = {.fd = -1, .mapping = mapping, .data_offset = page,
                              .ring_size = 128, .started = true};
    unsigned char saved[sizeof(struct perf_event_header)];
    struct trace trace = {.rings = &ring, .ring_count = 1, .data = saved, .capacity = sizeof(saved)};
    trace_drain(&trace);
    assert(trace.used == sizeof(saved) && trace.samples == 2);
    assert(trace.prefix_only && trace.dropped_records == 1 && meta->data_tail == meta->data_head);
    free(mapping);
}

int main(void)
{
    counter_tests();
    multiplexing_tests();
    bounded_trace_test();
    recorded_stat();
    fdinfo_fixtures();
    collector_lifecycle();
    memory_and_time();
    puts("Проверки C пройдены");
    return 0;
}
