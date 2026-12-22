/* Независимый эталон для испытания наследования perf на короткоживущих потоках. */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <linux/perf_event.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static pthread_barrier_t ready;
static pthread_barrier_t go;

static uint64_t thread_time(void)
{
    struct timespec time;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time) < 0) return 0;
    return (uint64_t)time.tv_sec * UINT64_C(1000000000) + (uint64_t)time.tv_nsec;
}

struct job { unsigned id; uint64_t cpu_ns; };

static void *job(void *data)
{
    const struct job *j = data;
    if (!j->id) {
        pthread_barrier_wait(&ready);
        pthread_barrier_wait(&go);
    }
    struct perf_event_attr attr = {.size = sizeof(attr), .type = PERF_TYPE_HARDWARE,
        .config = PERF_COUNT_HW_INSTRUCTIONS, .disabled = 1, .exclude_kernel = 1,
        .exclude_hv = 1, .read_format = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING};
    int fd = (int)syscall(SYS_perf_event_open, &attr, 0, -1, -1, PERF_FLAG_FD_CLOEXEC);
    int error = fd < 0 ? errno : 0;
    if (fd >= 0 && ioctl(fd, PERF_EVENT_IOC_ENABLE, 0) < 0) error = errno;
    uint64_t start = thread_time(), end = start;
    volatile uint32_t sum = j->id;
    if (start)
        do {
            for (unsigned i = 0; i < 2048; ++i) sum = sum * 1664525u + i + 1013904223u;
            end = thread_time();
        } while (end && end - start < j->cpu_ns);
    uint64_t sample[3] = {0};
    if (fd >= 0) {
        if (ioctl(fd, PERF_EVENT_IOC_DISABLE, 0) < 0) error = errno;
        if (read(fd, sample, sizeof(sample)) != (ssize_t)sizeof(sample)) error = EIO;
        close(fd);
    }
    printf("%u,%jd,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%d\n",
           j->id, (intmax_t)syscall(SYS_gettid), end - start, sample[0], sample[1], sample[2], error);
    fflush(stdout);
    return NULL;
}

int main(void)
{
    sigset_t set;
    if (sigemptyset(&set) || sigaddset(&set, SIGUSR1) || pthread_sigmask(SIG_BLOCK, &set, NULL) ||
        pthread_barrier_init(&ready, NULL, 2) || pthread_barrier_init(&go, NULL, 2)) return 1;
    struct job first = {0, 40000000};
    pthread_t old;
    if (pthread_create(&old, NULL, job, &first)) return 1;
    pthread_barrier_wait(&ready);
    fputs("job,tid,thread_cpu_ns,raw_instructions,enabled_ns,running_ns,errno\n", stdout);
    fflush(stdout);
    int signal_number;
    if (sigwait(&set, &signal_number)) return 1;
    pthread_barrier_wait(&go);
    if (pthread_join(old, NULL)) return 1;
    for (unsigned i = 1; i < 5; ++i) {
        struct job next = {i, 40000000};
        pthread_t spawned;
        if (pthread_create(&spawned, NULL, job, &next) || pthread_join(spawned, NULL)) return 1;
    }
    struct timespec remaining = {4, 0};
    while (nanosleep(&remaining, &remaining) < 0 && errno == EINTR) {}
    pthread_barrier_destroy(&ready);
    pthread_barrier_destroy(&go);
    return 0;
}
