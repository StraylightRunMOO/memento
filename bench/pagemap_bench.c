/* Warm page-map lookup and sized allocation/free churn.
 * Build: cc -std=c11 -O3 -march=native -D_DEFAULT_SOURCE -Iinclude
 *        bench/pagemap_bench.c -pthread -o pagemap_bench
 * Compile the same source against old/new headers. Single-threaded and
 * pre-touched; measures steady-state lookup, not directory insert races.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#define MEMENTO_IMPLEMENTATION
#include "memento.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

enum { ITEMS = 8192, LOOKUPS = 1 << 24, CHURN = 2000000 };
static void *ptrs[ITEMS];

static uint64_t now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) abort();
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static void lookup_bench(const char *name, size_t n) {
    uintptr_t sum = 0;
    for (size_t i = 0; i < n; ++i)
        if (memento_pagemap_lookup(ptrs[i]) != memento_page_of(ptrs[i])) abort();
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < LOOKUPS; ++i)
        sum += (uintptr_t)memento_pagemap_lookup(ptrs[i & (n - 1u)]);
    uint64_t dt = now_ns() - t0;
    printf("%s %.3f ns/lookup checksum=%" PRIuPTR "\n",
           name, (double)dt / (double)LOOKUPS, sum);
}

static void churn(void) {
    for (unsigned i = 0; i < 10000u; ++i) {
        void *p = memento_malloc(64);
        if (!p) abort();
        memento_free(p);
    }
    uint64_t t0 = now_ns();
    uintptr_t sum = 0;
    for (unsigned i = 0; i < CHURN; ++i) {
        void *p = memento_malloc(64);
        if (!p) abort();
        sum += (uintptr_t)p;
        memento_free(p);
    }
    uint64_t dt = now_ns() - t0;
    printf("sized_churn %.3f ns/pair checksum=%" PRIuPTR "\n",
           (double)dt / (double)CHURN, sum);
}

int main(void) {
    if (!memento_init()) return 1;
    for (size_t i = 0; i < ITEMS; ++i) {
        ptrs[i] = memento_malloc(2048);
        if (!ptrs[i]) abort();
    }
    /* Deterministically shuffle the live pointers outside the timed loop. */
    uint32_t rng = UINT32_C(0x12345678);
    for (size_t i = ITEMS - 1u; i; --i) {
        rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
        size_t j = (size_t)rng % (i + 1u);
        void *tmp = ptrs[i]; ptrs[i] = ptrs[j]; ptrs[j] = tmp;
    }
    lookup_bench("hot64", 64);
    lookup_bench("shuffled8192", ITEMS);
    churn();
    for (size_t i = 0; i < ITEMS; ++i) memento_free(ptrs[i]);
    memento_shutdown();
    return 0;
}
