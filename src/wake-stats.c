#include <pthread.h>
#include <stdlib.h>

#include "render-stats.h"
#include "wake-stats.h"

WakeStats *wakeStats;

static void startFromEnvironment(void)
{
#ifndef __EMSCRIPTEN__
    const char *path = getenv("LIBX11_COMPAT_WAKE_STATS");
    if (path && *path)
        wakeStats = mapCounterFile(path, sizeof(WakeStats));
#endif
}

void wakeStatsStartFromEnvironment(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, startFromEnvironment);
}
