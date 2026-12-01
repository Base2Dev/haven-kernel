#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

/*
 * Mixed CPU/sleep workload generator for scheduler comparison tests.
 * Alternates short CPU bursts with brief sleeps to model interactive/IO jobs.
 * Usage: io_burn [total_rounds] [cpu_burst_ms] [sleep_ms]
 */
static uint64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

int main(int argc, char **argv) {
    int rounds = (argc >= 2) ? atoi(argv[1]) : 5;
    uint64_t burst_ms = (argc >= 3) ? (uint64_t)strtol(argv[2], NULL, 10) : 30ULL;
    long sleep_ms = (argc >= 4) ? strtol(argv[3], NULL, 10) : 40L;
    if (rounds < 1) {
        rounds = 1;
    }

    volatile uint64_t acc = 1;
    for (int r = 0; r < rounds; r++) {
        uint64_t start = monotonic_ms();
        while (monotonic_ms() - start < burst_ms) {
            for (int i = 0; i < 25000; i++) {
                acc = acc * 6364136223846793005ULL + 1ULL;
            }
        }
        struct timespec req;
        req.tv_sec = sleep_ms / 1000L;
        req.tv_nsec = (sleep_ms % 1000L) * 1000000L;
        nanosleep(&req, NULL);
    }
    (void)acc;
    return 0;
}
