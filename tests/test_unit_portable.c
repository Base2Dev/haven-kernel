#include "clean/sha256.h"
#include "events.h"
#include "sched/policy.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* Portable implementation of haven_json_escape for Windows/Linux unit testing */
size_t haven_json_escape(char *dst, size_t dst_sz, const char *src);

static void digest_to_hex(const uint8_t digest[32], char hex[65]) {
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        hex[i * 2] = hx[(digest[i] >> 4) & 0x0f];
        hex[i * 2 + 1] = hx[digest[i] & 0x0f];
    }
    hex[64] = '\0';
}

static void test_sha256_vectors(void) {
    uint8_t d[HAVEN_SHA256_DIGEST_SIZE];
    char hex[65];
    haven_sha256_ctx_t ctx;

    /* NIST FIPS 180-4 vector 1: "" */
    haven_sha256_init(&ctx);
    haven_sha256_final(&ctx, d);
    digest_to_hex(d, hex);
    if (strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") != 0) {
        fprintf(stderr, "SHA256('') got=%s\n", hex);
        assert(0);
    }

    /* NIST FIPS 180-4 vector 2: "abc" */
    haven_sha256_init(&ctx);
    haven_sha256_update(&ctx, (const uint8_t *)"abc", 3);
    haven_sha256_final(&ctx, d);
    digest_to_hex(d, hex);
    assert(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);

    /* NIST FIPS 180-4 vector 3: 448-bit two-block message */
    const char *msg2 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    haven_sha256_init(&ctx);
    haven_sha256_update(&ctx, (const uint8_t *)msg2, strlen(msg2));
    haven_sha256_final(&ctx, d);
    digest_to_hex(d, hex);
    assert(strcmp(hex, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1") == 0);

    /* Incremental chunked update across 64-byte block boundaries */
    uint8_t buf[200];
    for (size_t i = 0; i < sizeof(buf); i++) {
        buf[i] = (uint8_t)(i * 7U + 3U);
    }
    uint8_t d_single[32], d_chunked[32];
    haven_sha256_init(&ctx);
    haven_sha256_update(&ctx, buf, sizeof(buf));
    haven_sha256_final(&ctx, d_single);

    haven_sha256_init(&ctx);
    haven_sha256_update(&ctx, buf, 13);
    haven_sha256_update(&ctx, buf + 13, 64);
    haven_sha256_update(&ctx, buf + 77, 123);
    haven_sha256_final(&ctx, d_chunked);
    assert(memcmp(d_single, d_chunked, 32) == 0);

    /* File prefix vs full-file SHA-256 test (simulates smartclean stage 2 vs stage 3) */
    const char *tmpf1 = "build/unit_sha_test1.bin";
    const char *tmpf2 = "build/unit_sha_test2.bin";
    FILE *f1 = fopen(tmpf1, "wb");
    FILE *f2 = fopen(tmpf2, "wb");
    assert(f1 != NULL && f2 != NULL);
    for (int i = 0; i < 5000; i++) {
        fputc('A', f1);
        fputc((i < 4096) ? 'A' : 'B', f2);
    }
    fclose(f1);
    fclose(f2);

    uint8_t p1[32], p2[32], full1[32], full2[32];
    assert(haven_sha256_file(tmpf1, 4096, p1));
    assert(haven_sha256_file(tmpf2, 4096, p2));
    assert(memcmp(p1, p2, 32) == 0); /* Stage 2: identical 4KB prefix */
    assert(haven_sha256_file(tmpf1, 0, full1));
    assert(haven_sha256_file(tmpf2, 0, full2));
    assert(memcmp(full1, full2, 32) != 0); /* Stage 3: distinct full content */
    remove(tmpf1);
    remove(tmpf2);

    printf("  [PASS] SHA-256 NIST vectors, chunked hashing, & staged prefix/full file hashing\n");
}

static void init_mock_job(sched_job_t *j, pid_t pid, int prio, uint64_t ready_ms) {
    memset(j, 0, sizeof(*j));
    j->active = true;
    j->initial_stop_pending = false;
    j->info.pid = pid;
    j->info.pgid = pid;
    j->info.priority = prio;
    j->effective_prio = prio;
    j->info.state = HAVEN_PROC_READY;
    j->ready_since_ms = ready_ms;
}

static void test_policy_rr_and_priority(void) {
    sched_policy_state_t ps;
    sched_job_t jobs[HAVEN_MAX_JOBS];
    memset(jobs, 0, sizeof(jobs));

    policy_init(&ps);
    assert(ps.algo == HAVEN_ALGO_RR);
    assert(ps.quantum_ms == HAVEN_DEFAULT_QUANTUM_MS);

    init_mock_job(&jobs[0], 101, 5, 10);
    init_mock_job(&jobs[1], 102, 1, 20);
    init_mock_job(&jobs[2], 103, 3, 30);

    policy_enqueue(&ps, jobs, 0);
    policy_enqueue(&ps, jobs, 1);
    policy_enqueue(&ps, jobs, 2);

    /* Verify JSON queue formatting */
    char qbuf[128];
    policy_format_queue_json(&ps, jobs, qbuf, sizeof(qbuf));
    assert(strcmp(qbuf, "[101,102,103]") == 0);

    /* RR pops in FIFO order */
    assert(policy_pop_next(&ps, jobs) == 0);
    jobs[0].info.state = HAVEN_PROC_RUNNING;
    assert(policy_should_preempt(&ps, jobs, 0) == true);

    /* Live switch to Priority rebuilds remaining queue by priority (102 prio=1 before 103 prio=3)
     */
    ps.algo = HAVEN_ALGO_PRIORITY_PREEMPT;
    policy_rebuild(&ps, jobs);
    policy_format_queue_json(&ps, jobs, qbuf, sizeof(qbuf));
    assert(strcmp(qbuf, "[102,103]") == 0);
    assert(policy_should_preempt(&ps, jobs, 0) == true);

    /* Re-enqueue job 0 and verify non-preemptive never preempts */
    jobs[0].info.state = HAVEN_PROC_READY;
    policy_enqueue(&ps, jobs, 0);
    ps.algo = HAVEN_ALGO_PRIORITY_NONPREEMPT;
    assert(policy_should_preempt(&ps, jobs, 1) == false);

    printf("  [PASS] Policy RR, Priority, live rebuild, and preemption checks\n");
}

static void test_policy_aging_and_mlfq(void) {
    sched_policy_state_t ps;
    sched_job_t jobs[HAVEN_MAX_JOBS];
    memset(jobs, 0, sizeof(jobs));

    policy_init(&ps);
    ps.algo = HAVEN_ALGO_PRIORITY_PREEMPT;
    ps.aging_enabled = true;

    /* Low priority job 0 waiting since t=0 vs fresh high priority job 1 at t=2400 */
    init_mock_job(&jobs[0], 201, 5, 0);
    init_mock_job(&jobs[1], 202, 2, 2400);
    policy_enqueue(&ps, jobs, 0);
    policy_enqueue(&ps, jobs, 1);

    /* At t=2500, job 0 waited 2500ms -> boost = 2500/500 = 5 -> effective_prio = 0 < 2! */
    policy_on_tick(&ps, jobs, 2500);
    assert(jobs[0].effective_prio == 0);
    assert(policy_pop_next(&ps, jobs) == 0);

    /* Test MLFQ quanta and periodic boost */
    memset(jobs, 0, sizeof(jobs));
    policy_init(&ps);
    ps.algo = HAVEN_ALGO_MLFQ;
    ps.last_boost_ms = 1000;

    init_mock_job(&jobs[0], 301, 5, 1000);
    init_mock_job(&jobs[1], 302, 5, 1000);
    jobs[0].info.mlfq_level = 1; /* Allowed ticks = 2 */
    jobs[0].slice_ticks = 1;
    jobs[0].info.state = HAVEN_PROC_RUNNING;
    jobs[1].info.mlfq_level = 1;
    policy_enqueue(&ps, jobs, 1);
    assert(policy_should_preempt(&ps, jobs, 0) == false);

    jobs[0].slice_ticks = 2;
    assert(policy_should_preempt(&ps, jobs, 0) == true);

    /* Periodic boost at 1000 + 2000 = 3000ms resets both jobs to Q0 */
    bool boosted = policy_on_tick(&ps, jobs, 3000);
    assert(boosted == true);
    assert(jobs[0].info.mlfq_level == 0);
    assert(jobs[1].info.mlfq_level == 0);

    /* Verify initial_stop_pending skips undispatched jobs */
    jobs[1].initial_stop_pending = true;
    assert(policy_pop_next(&ps, jobs) == -1);
    jobs[1].initial_stop_pending = false;
    assert(policy_pop_next(&ps, jobs) == 1);

    printf("  [PASS] Policy Priority aging & MLFQ boost checks\n");
}

static void test_json_escape(void) {
    char out[128];
    haven_json_escape(out, sizeof(out), "a\"b\\c\nd\te");
    assert(strcmp(out, "a\\\"b\\\\c\\nd\\te") == 0);

    char small[5];
    haven_json_escape(small, sizeof(small), "hello\"world");
    assert(strcmp(small, "hell") == 0);

    char esc_cut[4];
    haven_json_escape(esc_cut, sizeof(esc_cut), "ab\"cd");
    assert(strcmp(esc_cut, "ab") == 0); /* Does not split \" into dangling backslash */
    printf("  [PASS] JSON string escaping & truncation safety\n");
}

int main(void) {
    printf("[test_unit_portable] Running portable C11 unit tests...\n");
    test_sha256_vectors();
    test_policy_rr_and_priority();
    test_policy_aging_and_mlfq();
    test_json_escape();
    printf("[test_unit_portable] All portable unit tests passed!\n");
    return 0;
}
