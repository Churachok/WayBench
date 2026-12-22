#ifndef WAYBENCH_H
#define WAYBENCH_H

#include <json-c/json.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

#define WB_VERSION "0.2.0"
#define WB_FORMAT_VERSION 2
#define NS_PER_SEC UINT64_C(1000000000)
#define NS_PER_MS UINT64_C(1000000)
#define MIB UINT64_C(1048576)
#define TEXT_LIMIT (256U * 1024U)
#define NAME_LEN 128
#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

enum status { AVAILABLE, UNSUPPORTED, PERMISSION_DENIED, DEPENDENCY_MISSING,
              TEMPORARILY_UNAVAILABLE, READ_ERROR, NOT_TESTED };
enum mode { LIGHT, STANDARD, DEEP };
enum calibration { CAL_NONE, CAL_CONTROL, CAL_EMPTY, CAL_LIGHT, CAL_STANDARD };

struct options {
    enum mode mode;
    enum calibration calibration;
    uint64_t duration, interval, warmup, cooldown, memory, output_limit, inherited_address_limit;
    uint64_t workload_memory, trace_bytes, max_temp_mc;
    unsigned repeat, trace_pages;
    int resume_fd;
    bool system_profile;
    pid_t pid;
    bool all;
    bool require_tty;
    char scenario[48], profile[24], compositor[64], output[PATH_MAX], resume[PATH_MAX];
};

struct reading {
    uint64_t value;
    enum status status;
};

struct process_memory {
    struct reading rss, pss, uss, vss, peak, threads, fds;
};

struct scenario {
    const char *id;
    const char *description;
    bool wayland;
    bool implemented;
};

extern volatile sig_atomic_t stopped;
extern const struct scenario scenarios[];
extern const size_t scenario_count;

const char *status_name(enum status s);
enum status status_errno(int error, bool discovered);
bool join_path(char *out, size_t size, const char *base, const char *tail);
bool append_path(char out[PATH_MAX], const char *base, const char *tail);
ssize_t read_fd_text(int fd, char *out, size_t size);
ssize_t read_at_text(int dir, const char *path, char *out, size_t size);
bool parse_u64(const char *s, uint64_t *value);
bool parse_i64(const char *s, int64_t *value);
bool unit_signed(const char *unit);
bool parse_scaled(const char *s, uint64_t *value, uint64_t default_scale);
enum status read_counter(const char *text, const char *key, uint64_t scale, uint64_t *result);
bool find_counter(const char *text, const char *key, uint64_t scale, uint64_t *result);
bool parse_proc_stat(const char *text, uint64_t fields[50]);
struct reading read_number(const char *path);
uint64_t monotonic_ns(void);
int wait_until(uint64_t deadline);
void install_signals(void);
void memory_snapshot(pid_t pid, struct process_memory *out);
json_object *memory_json(const struct process_memory *m);
uint64_t available_memory(void);
int write_json(const char *dir, const char *name, json_object *obj);
bool get_process_identity(pid_t pid, uint64_t *start, char name[NAME_LEN]);
bool same_process(pid_t pid, uint64_t start);
json_object *read_kernel_text(const char *path);
json_object *status_json(enum status s, const char *reason);
void *grow_array(void *old, size_t *capacity, size_t element_size, size_t needed);
uint64_t address_limit(void);
int guard_memory(uint64_t max_bytes, uint64_t inherited_limit);
json_object *storage_info(const char *path, bool *allowed);
int make_archive(const char *path, uint64_t limit);
int make_archive_at(const char *path, const char *destination, uint64_t limit);
int sync_directory(const char *path);
int validate_archive(const char *path);
int make_manifest(const char *dir, uint64_t max_bytes);

#endif
