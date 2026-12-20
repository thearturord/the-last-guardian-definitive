// SPDX-License-Identifier: GPL-2.0-or-later
// User-space-only task-clock samples, matched by CLOCK_MONOTONIC to frame_gaps.py.
// cc -O2 -Wall -Wextra -o render_samples render_samples.c
#define _GNU_SOURCE
#include <errno.h>
#include <linux/perf_event.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int drain(struct perf_event_mmap_page *meta, size_t page) {
    const uint64_t head = __atomic_load_n(&meta->data_head, __ATOMIC_ACQUIRE);
    uint64_t tail = meta->data_tail;
    const size_t size = meta->data_size;
    if (size != 64 * page || meta->data_offset != page || head-tail > size)
        return 0;
    while (tail != head) {
        size_t pos = tail % size, n = size-pos;
        if (n > head-tail) n = head-tail;
        if (fwrite((char *)meta+page+pos, 1, n, stdout) != n) return 0;
        tail += n;
    }
    __atomic_store_n(&meta->data_tail, tail, __ATOMIC_RELEASE);
    return 1;
}

static int named_thread(int tid) {
    char path[64], name[64];
    snprintf(path, sizeof(path), "/proc/%d/comm", tid);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int match = fgets(name, sizeof(name), f) && !strcmp(name, "ps4render\n");
    fclose(f);
    return match;
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    int tid = atoi(argv[1]);
    int period_us = atoi(argv[2]);
    if (tid <= 0 || !named_thread(tid) || period_us < 100 || period_us > 1000)
        return 2;
    struct perf_event_attr attr = {
        .type = PERF_TYPE_SOFTWARE, .size = sizeof(attr),
        .config = PERF_COUNT_SW_TASK_CLOCK, .sample_period = period_us*1000,
        .sample_type = PERF_SAMPLE_IP | PERF_SAMPLE_TIME | PERF_SAMPLE_CALLCHAIN,
        .disabled = 1, .exclude_kernel = 1, .exclude_hv = 1,
        .exclude_callchain_kernel = 1, .sample_max_stack = 32,
        .use_clockid = 1, .clockid = CLOCK_MONOTONIC,
    };
    int fd = syscall(SYS_perf_event_open, &attr, tid, -1, -1, PERF_FLAG_FD_CLOEXEC);
    if (fd < 0) { perror("perf_event_open"); return 1; }
    size_t page = sysconf(_SC_PAGESIZE);
    struct perf_event_mmap_page *meta = mmap(NULL, 65*page, PROT_READ | PROT_WRITE,
                                             MAP_SHARED, fd, 0);
    if (meta == MAP_FAILED) { perror("mmap"); return 1; }
    if (ioctl(fd, PERF_EVENT_IOC_ENABLE, 0)) { perror("enable"); return 1; }
    for (int i = 0; i < 160; ++i) {
        struct timespec delay = {0, 25000000};
        while (nanosleep(&delay, &delay) && errno == EINTR) {}
        if (!drain(meta, page)) return 1;
    }
    if (ioctl(fd, PERF_EVENT_IOC_DISABLE, 0) || !drain(meta,page) || fflush(stdout))
        return 1;
    munmap(meta, 65*page);
    close(fd);
    return 0;
}
