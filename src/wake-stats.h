#ifndef WAKE_STATS_H
#define WAKE_STATS_H

#include <stdatomic.h>
#include <stdint.h>

/* How often an idle client is woken, for profiling. Off unless
 * LIBX11_COMPAT_WAKE_STATS names a file: the counters live in a mapping of it,
 * so a process reading the file sees them move while the client runs. The
 * counters are lock-free and need no initialization beyond a zero-filled file.
 */
typedef struct {
    _Atomic uint64_t timerCallbacks; /* the 33 ms wake timer fired */
    _Atomic uint64_t pipeWrites;     /* a connection was made readable */
    _Atomic uint64_t idleWaits; /* a blocking call slept for an idle turn */
} WakeStats;

/* The counters, or NULL when not asked for. Set once by the first display, so
 * an idle turn that counts pays one load and no call.
 */
extern WakeStats *wakeStats;

/* Map the file named by LIBX11_COMPAT_WAKE_STATS, if any. */
void wakeStatsStartFromEnvironment(void);

#endif
