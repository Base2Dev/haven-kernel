#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

/*
 * CPU workload generator for testing Haven Kernel scheduler policies.
 * Usage: cpu_burn [duration_ms]
 */
static uint64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

int main(int argc, char **argv) {
    uint64_t duration_ms = 500;
    if (argc >= 2) {
        long v = strtol(argv[1], NULL, 10);
        if (v > 0) {
            duration_ms = (uint64_t)v;
        }
    }

    uint64_t start = monotonic_ms();
    volatile uint64_t acc = 1;
    while (monotonic_ms() - start < duration_ms) {
        for (int i = 0; i < 100000; i++) {
            acc = acc * 6364136223846793005ULL + 1442695040888963407ULL;
        }
    }
    (void)acc;
    return 0;
}
