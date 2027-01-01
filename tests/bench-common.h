#ifndef BENCH_COMMON_H
#define BENCH_COMMON_H

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

/* What the benchmarks that feed scripts/bench-gate.py share: a monotonic clock
 * and the one row format the gate reads.
 */

static inline double benchNowNs(void)
{
    struct timespec ts = {0, 0};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        perror("clock_gettime");
        exit(2);
    }
    return (double) ts.tv_sec * 1e9 + (double) ts.tv_nsec;
}

/* One JSON object on a line: the case, the time it took and how many operations
 * that covered. A negative time is written as zero.
 */
static inline void benchEmitRow(const char *id,
                                double elapsedNs,
                                double operations)
{
    if (elapsedNs < 0)
        elapsedNs = 0;
    printf("{\"case_id\":\"%s\",\"elapsed_ns\":%llu,\"operations\":%llu}\n", id,
           (unsigned long long) elapsedNs, (unsigned long long) operations);
}

#endif
