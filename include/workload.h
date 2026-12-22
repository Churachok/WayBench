#ifndef WB_WORKLOAD_H
#define WB_WORKLOAD_H

#include "collector.h"

struct workload_report {
    uint64_t windows, missed_actions, frame_callbacks;
    unsigned width, height;
    int error;
};

int run_wayland_workload(const char *scenario, uint64_t byte_limit, int ready_fd,
                         struct workload_report *report);

#endif
