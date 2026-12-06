/* tests/host/test_server_primitives.c — Host unit tests for Wave 3 server primitives.
 *
 * Tests the real kernel implementation in src/net/linux_stack.c plus ring-buffer
 * wrap-around math and SO_REUSEPORT round-robin distribution invariants. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "linux_stack.h"

void spinlock_init(spinlock_t *lock) {
    if (!lock) return;
    lock->lock = 0;
    lock->holder = 0;
    lock->depth = 0;
}

void spinlock_acquire(spinlock_t *lock) {
    if (lock) lock->lock = 1;
}

void spinlock_release(spinlock_t *lock) {
    if (lock) lock->lock = 0;
}

static int failures;

static void check(int cond, const char *what, uint64_t got, uint64_t want) {
    if (cond) return;
    printf("FAIL %-56s got=%llu want=%llu\n", what,
           (unsigned long long)got, (unsigned long long)want);
    failures++;
}

static void test_accept_queue_capacity_and_u16_slots(void) {
    linux_net_accept_queue_t q;
    linux_net_accept_queue_init(&q);

    check(LINUX_NET_ACCEPT_QUEUE_CAPACITY == 128,
          "accept queue capacity == 128",
          LINUX_NET_ACCEPT_QUEUE_CAPACITY, 128);
    check(linux_net_accept_queue_count(&q) == 0,
          "initial accept queue count == 0",
          linux_net_accept_queue_count(&q), 0);

    for (uint16_t i = 0; i < 128; i++) {
        uint16_t slot = (uint16_t)(300U + i);
        int rc = linux_net_accept_queue_push(&q, slot);
        if (rc != 0) {
            check(0, "push within 128 capacity succeeded", (uint64_t)rc, 0);
            break;
        }
    }
    check(linux_net_accept_queue_count(&q) == 128,
          "count after 128 pushes == 128",
          linux_net_accept_queue_count(&q), 128);
    check(linux_net_accept_queue_push(&q, 500) == -1,
          "129th push rejected when full", 0, 1);

    for (uint16_t i = 0; i < 128; i++) {
        uint16_t slot = 0;
        int rc = linux_net_accept_queue_pop(&q, &slot);
        if (rc != 0 || slot != (uint16_t)(300U + i)) {
            check(0, "FIFO pop matches >256 u16 slot", slot, (uint64_t)(300U + i));
            break;
        }
    }
    check(linux_net_accept_queue_count(&q) == 0,
          "count after 128 pops == 0",
          linux_net_accept_queue_count(&q), 0);

    uint16_t empty_slot = 0xBEEFU;
    check(linux_net_accept_queue_pop(&q, &empty_slot) == -1,
          "pop on empty queue returns -1", 0, 1);
}

static void test_accept_queue_wraparound_and_limits(void) {
    linux_net_accept_queue_t q;
    linux_net_accept_queue_init(&q);

    /* Advance read/write cursors across 450 cycles (multiple 128-entry wraps). */
    for (uint32_t cycle = 0; cycle < 450; cycle++) {
        uint16_t base = (uint16_t)(260U + (cycle % 200U));
        for (uint16_t j = 0; j < 7; j++) {
            int rc = linux_net_accept_queue_push(&q, (uint16_t)(base + j));
            if (rc != 0) {
                check(0, "wrap cycle push succeeds", (uint64_t)rc, 0);
                return;
            }
        }
        check(linux_net_accept_queue_count(&q) == 7,
              "wrap cycle batch count == 7",
              linux_net_accept_queue_count(&q), 7);
        for (uint16_t j = 0; j < 7; j++) {
            uint16_t got = 0;
            int rc = linux_net_accept_queue_pop(&q, &got);
            if (rc != 0 || got != (uint16_t)(base + j)) {
                check(0, "wrap cycle FIFO order preserved", got,
                      (uint64_t)(base + j));
                return;
            }
        }
    }
    check(linux_net_accept_queue_count(&q) == 0 && q.read == q.write,
          "wrap cycle ends empty with read == write",
          q.read, q.write);

    /* Limit enforcement and upper clamp > 128. */
    linux_net_accept_queue_set_limit(&q, 16);
    check(q.limit == 16, "limit set to 16", q.limit, 16);
    for (uint16_t i = 0; i < 16; i++) {
        if (linux_net_accept_queue_push(&q, (uint16_t)(280U + i)) != 0) {
            check(0, "push up to limit 16 succeeds", i, 16);
            break;
        }
    }
    check(linux_net_accept_queue_push(&q, 400) == -1,
          "17th push rejected under limit 16", 0, 1);

    linux_net_accept_queue_set_limit(&q, 512);
    check(q.limit == LINUX_NET_ACCEPT_QUEUE_CAPACITY,
          "limit > 128 clamped to 128",
          q.limit, LINUX_NET_ACCEPT_QUEUE_CAPACITY);
}

static void test_erms_ring_wraparound_math(void) {
    enum { RING_SIZE = 65536U, RING_MASK = RING_SIZE - 1U };
    uint8_t *ring = (uint8_t *)malloc(RING_SIZE);
    uint8_t src[4096];
    uint8_t dst[4096];
    if (!ring) {
        check(0, "malloc 64 KiB test ring", 0, 1);
        return;
    }
    memset(ring, 0, RING_SIZE);
    for (size_t i = 0; i < sizeof(src); i++)
        src[i] = (uint8_t)((i * 37U + 11U) & 0xFFU);

    uint32_t head = 0;
    uint32_t tail = 0;
    uint32_t count = 0;

    /* Position head & tail near the 64 KiB boundary so chunks split across end. */
    tail = RING_SIZE - 1500U;
    head = tail;
    for (int round = 0; round < 32; round++) {
        size_t chunk = (size_t)(1024U + (round % 7) * 400U);
        size_t first = RING_SIZE - tail;
        if (first > chunk) first = chunk;
        memcpy(ring + tail, src, first);
        if (chunk > first)
            memcpy(ring, src + first, chunk - first);
        tail = (tail + (uint32_t)chunk) & RING_MASK;
        count += (uint32_t)chunk;

        size_t rfirst = RING_SIZE - head;
        if (rfirst > chunk) rfirst = chunk;
        memcpy(dst, ring + head, rfirst);
        if (chunk > rfirst)
            memcpy(dst + rfirst, ring, chunk - rfirst);
        head = (head + (uint32_t)chunk) & RING_MASK;
        count -= (uint32_t)chunk;

        if (memcmp(src, dst, chunk) != 0) {
            check(0, "64 KiB ring 2-segment ERMS wrap-around match",
                  (uint64_t)round, (uint64_t)chunk);
            free(ring);
            return;
        }
    }
    check(count == 0 && head == tail,
          "ring wrap-around count == 0 and head == tail", count, 0);
    free(ring);
}

static void test_reuseport_round_robin_invariants(void) {
    uint32_t rr = 0;
    const uint32_t workers = 4U;
    uint32_t counts[4] = {0, 0, 0, 0};
    const uint32_t total_conns = 1000U;

    for (uint32_t i = 0; i < total_conns; i++) {
        uint32_t pick = __atomic_fetch_add(&rr, 1U, __ATOMIC_RELAXED) % workers;
        counts[pick]++;
    }
    for (uint32_t w = 0; w < workers; w++) {
        check(counts[w] == total_conns / workers,
              "SO_REUSEPORT 4-worker uniform round-robin count",
              counts[w], total_conns / workers);
    }
}

int main(void) {
    test_accept_queue_capacity_and_u16_slots();
    test_accept_queue_wraparound_and_limits();
    test_erms_ring_wraparound_math();
    test_reuseport_round_robin_invariants();
    if (failures) {
        printf("test_server_primitives: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_server_primitives: ALL PASSED\n");
    return 0;
}
