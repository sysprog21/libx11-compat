/*
 * Print the wake counters of a running client: timer callbacks, pipe writes and
 * idle waits, as three numbers on one line. Usage: read-idle-counters FILE
 */
#include <fcntl.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "wake-stats.h"

int main(int argc, char **argv)
{
    if (argc != 2)
        return 2;
    int fd = open(argv[1], O_RDONLY);
    if (fd < 0)
        return 1;

    /* The client sizes the file at its first counted wake; before that the
     * mapping would fault on the first read. Nothing counted reads as zeros.
     */
    struct stat info;
    if (fstat(fd, &info) != 0 || info.st_size < (off_t) sizeof(WakeStats)) {
        close(fd);
        printf("0 0 0\n");
        return 0;
    }
    const WakeStats *stats =
        mmap(NULL, sizeof(*stats), PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (stats == MAP_FAILED)
        return 1;
    printf("%llu %llu %llu\n", (unsigned long long) stats->timerCallbacks,
           (unsigned long long) stats->pipeWrites,
           (unsigned long long) stats->idleWaits);
    return 0;
}
