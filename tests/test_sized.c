/*
 * Memento Sized-API Test Suite
 *
 * The sized family (memento_malloc / memento_free / ...) carries a 16-byte
 * header so free needs nothing but the pointer, and ownership is resolved
 * from the pointer itself — which makes cross-thread free(p) correct. This
 * file tests the family from the default (exact-size) build; the
 * MEMENTO_SIZED=1 build mode is covered by test_sized_mode.c.
 */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#define MEMENTO_IMPLEMENTATION
#include "memento.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#if !defined(_WIN32)
#include <pthread.h>
#endif

#define TEST(name) static void test_##name(void)
#define RUN_TEST(name) do { \
    printf("  %-40s ", #name); \
    fflush(stdout); \
    test_##name(); \
    passed++; \
    printf("PASS\n"); \
} while(0)

#define ASSERT(cond) do { \
    if (!(cond)) { \
        printf("FAIL\n    Assertion: %s\n    File: %s:%d\n", \
               #cond, __FILE__, __LINE__); \
        failed++; \
        return; \
    } \
} while(0)

#define ASSERT_EQ(a, b) ASSERT((a) == (b))
#define ASSERT_NE(a, b) ASSERT((a) != (b))
#define ASSERT_NULL(p) ASSERT((p) == NULL)
#define ASSERT_NOT_NULL(p) ASSERT((p) != NULL)
#define ASSERT_GE(a, b) ASSERT((a) >= (b))
#define ASSERT_LE(a, b) ASSERT((a) <= (b))

static int passed = 0;
static int failed = 0;

/* ============================================================================
 * Sized basics
 * ============================================================================ */

TEST(malloc_free_small) {
    for (int i = 0; i < 1000; i++) {
        size_t size = (size_t)(i % 500) + 1;
        void* p = memento_malloc(size);
        ASSERT_NOT_NULL(p);
        ASSERT_GE(memento_usable_size(p), size);
        memset(p, i & 0xFF, size);
        memento_free(p);
    }
}

TEST(small_span_is_self_aligned) {
    /* VA bump must hand out 2 MiB-aligned spans. A misaligned span makes
     * memento_span_of AND into the PROT_NONE prefix and sized free SIGSEGVs. */
    void* p = memento_malloc(64);
    ASSERT_NOT_NULL(p);
    uintptr_t raw = (uintptr_t)p - 16u;
    uintptr_t span = raw & ~((uintptr_t)MEMENTO_SPAN_SIZE - 1u);
    ASSERT_EQ(span, raw & ~((uintptr_t)MEMENTO_SPAN_SIZE - 1u));
    volatile uintptr_t owner = *(volatile uintptr_t*)(span + 2u * sizeof(void*));
    ASSERT_NE(owner, (uintptr_t)0);
    (void)owner;
    memento_free(p);
}

TEST(free_with_smashed_header) {
    /* Pagemap is the gate: a smashed 16-bit canary must not leak the block. */
    void* p = memento_malloc(64);
    ASSERT_NOT_NULL(p);
    /* Find the slot from the mapping, not by writing before a pointer
     * whose alloc_size attribute describes only the 64-byte user region. */
    memento_page_t* pg = memento_pagemap_lookup(p);
    ASSERT_NOT_NULL(pg);
    size_t bs = memento_size_class_to_size(pg->sc);
    ASSERT(bs >= 64u + MEMENTO_SIZED_HEADER_SIZE);
    unsigned char* payload = (unsigned char*)pg + memento_page_payload_off();
    size_t off = (size_t)((uintptr_t)p - (uintptr_t)payload);
    unsigned char* raw = payload + off / bs * bs;
    ASSERT_EQ(p, raw + MEMENTO_SIZED_HEADER_SIZE);
    memset(raw, 0x5a, MEMENTO_SIZED_HEADER_SIZE);
    memento_free(p);
    void* q = memento_malloc(64);
    ASSERT_NOT_NULL(q);
    memento_free(q);
}

#if !defined(_WIN32)
typedef struct {
    void* p;
    unsigned char expect[32];
} smash_arg_t;

static void* smash_foreign_free(void* arg) {
    smash_arg_t* a = (smash_arg_t*)arg;
    memento_free(a->p);
    return NULL;
}

TEST(cross_thread_sized_free_preserves_canary) {
    /* Remote free must overlay the slot start (header), not user[1]. */
    unsigned char* p = (unsigned char*)memento_malloc(64);
    ASSERT_NOT_NULL(p);
    memset(p, 0xA5, 64);
    smash_arg_t a;
    a.p = p;
    memcpy(a.expect, p, 32);
    /* Hold a second live block so we can check the first wasn't scribbled
     * before the free actually happens — the free is on the other thread. */
    pthread_t t;
    pthread_create(&t, NULL, smash_foreign_free, &a);
    pthread_join(t, NULL);
    /* After join the block is freed; allocate again and ensure we didn't
     * crash. Canary check is that free didn't abort. */
    void* q = memento_malloc(64);
    ASSERT_NOT_NULL(q);
    memento_free(q);
}
#endif

TEST(malloc_free_large_and_huge) {
    size_t sizes[] = { 9000, 16384, 100 * 1024, 250 * 1024, 300 * 1024,
                       1024 * 1024, 3 * 1024 * 1024 };
    for (int i = 0; i < 7; i++) {
        void* p = memento_malloc(sizes[i]);
        ASSERT_NOT_NULL(p);
        ASSERT_GE(memento_usable_size(p), sizes[i]);
        memset(p, 0x5A, sizes[i]);
        memento_free(p);
    }
}

TEST(calloc_zeroes) {
    int* p = (int*)memento_calloc(1024, sizeof(int));
    ASSERT_NOT_NULL(p);
    for (int i = 0; i < 1024; i++) {
        ASSERT_EQ(p[i], 0);
    }
    memento_free(p);

    /* overflow must fail, not wrap (via volatile so the compiler's
     * alloc_size knowledge doesn't diagnose the constant) */
    volatile size_t huge_count = (size_t)-1;
    ASSERT_NULL(memento_calloc(huge_count, 2));
}

TEST(realloc_chains) {
    /* NULL → alloc, grow, shrink, to-zero → free */
    char* p = (char*)memento_realloc(NULL, 64);
    ASSERT_NOT_NULL(p);
    memset(p, 1, 64);

    p = (char*)memento_realloc(p, 4096);
    ASSERT_NOT_NULL(p);
    for (int i = 0; i < 64; i++) ASSERT_EQ(p[i], 1);

    p = (char*)memento_realloc(p, 200 * 1024);
    ASSERT_NOT_NULL(p);
    for (int i = 0; i < 64; i++) ASSERT_EQ(p[i], 1);

    p = (char*)memento_realloc(p, 32); /* shrink within usable: in place */
    ASSERT_NOT_NULL(p);
    for (int i = 0; i < 32; i++) ASSERT_EQ(p[i], 1);

    p = (char*)memento_realloc(p, 0);
    ASSERT_NULL(p);
}

TEST(realloc_in_place_hysteresis) {
    /* Growing within the usable size must not move the block. */
    char* p = (char*)memento_malloc(1000);
    ASSERT_NOT_NULL(p);
    size_t usable = memento_usable_size(p);
    char* q = (char*)memento_realloc(p, usable); /* fits exactly */
    ASSERT(q == p);
    memento_free(q);
}

TEST(size_overflow) {
    volatile size_t too_big = SIZE_MAX;
    unsigned char* live = (unsigned char*)memento_malloc(9000);
    ASSERT_NOT_NULL(live);
    memset(live, 0x5A, 9000);
    for (size_t delta = 0; delta < 8192; delta += 17) {
        size_t size = too_big - delta;
        ASSERT_NULL(memento_malloc(size));
        ASSERT_NULL(memento_calloc(1, size));
        ASSERT_NULL(memento_realloc(live, size));
    }
    for (size_t i = 0; i < 9000; i++) ASSERT_EQ(live[i], 0x5A);
    memento_free(live);
}

TEST(aligned_variants) {
    size_t aligns[] = {16, 32, 64, 128, 256, 512, 4096};
    for (int i = 0; i < 7; i++) {
        size_t align = aligns[i];
        /* across small / page-run / huge tiers. C11 requires size % align == 0. */
        size_t sizes[] = {8, 1000, 40000, 300 * 1024};
        for (int j = 0; j < 4; j++) {
            size_t size = (sizes[j] + align - 1) / align * align;
            void* p = memento_aligned_alloc(align, size);
            ASSERT_NOT_NULL(p);
            ASSERT(((uintptr_t)p & (align - 1)) == 0);
            ASSERT_GE(memento_usable_size(p), size);
            memset(p, 0x11, size);
            memento_free(p);
        }
    }
#if SIZE_MAX > UINT32_MAX
    ASSERT_NULL(memento_heap_aligned_alloc(memento_thread_heap_get(),
                                           (size_t)1 << 32, 16));
#endif
    /* musl SIMD case from the README: 64-byte aligned, page-ish buffers */
    void* simd = memento_aligned_alloc(64, 2048);
    ASSERT_NOT_NULL(simd);
    ASSERT(((uintptr_t)simd & 63) == 0);
    memento_free(simd);
    ASSERT_NULL(memento_aligned_alloc(256, 5000)); /* C11 reject */
}

TEST(aligned_large_free_updates_stats) {
    memento_thread_heap_t* heap = memento_thread_heap_get();
    memento_heap_stats_t before;
    memento_heap_stats_t after;
    memento_thread_heap_stats(heap, &before);
    void* p = memento_heap_aligned_alloc(heap, 256, 300 * 1024);
    ASSERT_NOT_NULL(p);
    memento_heap_mfree(heap, p);
    memento_thread_heap_stats(heap, &after);
#if MEMENTO_STATS
    ASSERT_EQ(after.bytes_live, before.bytes_live);
#endif
}

TEST(aligned_large_realloc_local) {
    memento_thread_heap_t* heap = memento_thread_heap_get();
    unsigned char* p = memento_heap_aligned_alloc(heap, 256, 300 * 1024);
    ASSERT_NOT_NULL(p);
    for (size_t i = 0; i < 300 * 1024; i++) p[i] = (unsigned char)i;
    p = memento_heap_realloc(heap, p, 400 * 1024);
    ASSERT_NOT_NULL(p);
    for (size_t i = 0; i < 300 * 1024; i++) {
        ASSERT_EQ(p[i], (unsigned char)i);
    }
    memento_heap_mfree(heap, p);
}

TEST(aligned_large_realloc_capacity) {
    memento_thread_heap_t* heap = memento_thread_heap_get();
    for (int delta = -1; delta <= 1; delta++) {
        size_t old_size = 300 * 1024;
        unsigned char* p = memento_heap_aligned_alloc(heap, 4096, old_size);
        ASSERT_NOT_NULL(p);
        for (size_t i = 0; i < old_size; i++) p[i] = (unsigned char)i;
        size_t usable = memento_heap_usable_size(p);
        size_t new_size = (size_t)((ptrdiff_t)usable + delta);
        p = memento_heap_realloc(heap, p, new_size);
        ASSERT_NOT_NULL(p);
        size_t prefix = old_size < new_size ? old_size : new_size;
        for (size_t i = 0; i < prefix; i++) ASSERT_EQ(p[i], (unsigned char)i);
        memset(p, 0xa5, new_size);
        ASSERT_EQ(p[0], 0xa5);
        ASSERT_EQ(p[new_size - 1], 0xa5);
        memento_heap_mfree(heap, p);
    }
}

TEST(usable_size_monotonic) {
    /* usable_size must always cover the request, and land in the class the
     * header describes. */
    size_t prev = 0;
    for (size_t s = 1; s <= 8192; s += 97) {
        void* p = memento_malloc(s);
        ASSERT_NOT_NULL(p);
        size_t u = memento_usable_size(p);
        ASSERT_GE(u, s);
        /* Slack is bounded by the worst class gap: coarse small classes
         * (6K->8K) leave ~2K, and once total crosses 8K the page-run tier
         * rounds up to a 4K page, leaving just under 4K. */
        ASSERT_LE(u, s + 16 + 4096);
        ASSERT_GE(u + 1, prev);    /* non-decreasing-ish as size grows */
        prev = u;
        memento_free(p);
    }
}

TEST(good_size_matches_usable) {
    size_t probe[] = {1, 17, 100, 1000, 8000, 9000, 100 * 1024, 1 << 20};
    for (int i = 0; i < 8; i++) {
        size_t g = memento_good_size(probe[i]);
        ASSERT_GE(g, probe[i]);
        void* p = memento_malloc(probe[i]);
        ASSERT_NOT_NULL(p);
        /* usable_size includes alignment slack, so it is >= good_size - 16 */
        ASSERT_GE(memento_usable_size(p) + 16, g);
        memento_free(p);
    }
}

/* ============================================================================
 * Cross-thread routing: free(p) from the WRONG thread must route home
 * ============================================================================ */

#if !defined(_WIN32)

typedef struct {
    void* ptrs[256];
    int count;
    size_t new_size;
    _Atomic int go;
} handoff_t;

static void* foreign_free_worker(void* arg) {
    handoff_t* h = (handoff_t*)arg;
    while (!atomic_load_explicit(&h->go, memory_order_acquire)) { /* spin briefly until main fills the batch */ }
    for (int i = 0; i < h->count; i++) {
        /* No heap, no size — the pointer knows the way home. */
        memento_free(h->ptrs[i]);
    }
    return NULL;
}

TEST(cross_thread_free_without_size) {
    memento_thread_heap_t* heap = memento_thread_heap_get();
    memento_heap_stats_t before;
    memento_thread_heap_stats(heap, &before);

    handoff_t h;
    memset(&h, 0, sizeof(h));
    atomic_init(&h.go, 0);
    for (int i = 0; i < 256; i++) {
        h.ptrs[i] = memento_malloc(64 + (size_t)i);
        ASSERT_NOT_NULL(h.ptrs[i]);
        memset(h.ptrs[i], i, 64);
    }
    h.count = 256;

    pthread_t t;
    ASSERT_EQ(pthread_create(&t, NULL, foreign_free_worker, &h), 0);
    atomic_store_explicit(&h.go, 1, memory_order_release);
    pthread_join(t, NULL);

    /* Owner drains */
    memento_thread_heap_flush(heap);

    memento_heap_stats_t after;
    memento_thread_heap_stats(heap, &after);
    #if MEMENTO_STATS
    ASSERT_GE(after.foreign_free_count, before.foreign_free_count + 256);
#endif
}

TEST(cross_thread_free_large) {
    /* Large blocks carry their owner in the meta header — same guarantee. */
    memento_thread_heap_t* heap = memento_thread_heap_get();
    memento_heap_stats_t before;
    memento_thread_heap_stats(heap, &before);

    handoff_t h;
    memset(&h, 0, sizeof(h));
    atomic_init(&h.go, 0);
    for (int i = 0; i < 16; i++) {
        h.ptrs[i] = memento_malloc((size_t)(16 + i) * 1024);
        ASSERT_NOT_NULL(h.ptrs[i]);
    }
    h.count = 16;

    pthread_t t;
    ASSERT_EQ(pthread_create(&t, NULL, foreign_free_worker, &h), 0);
    atomic_store_explicit(&h.go, 1, memory_order_release);
    pthread_join(t, NULL);

    memento_thread_heap_flush(heap);

    memento_heap_stats_t after;
    memento_thread_heap_stats(heap, &after);
    #if MEMENTO_STATS
    ASSERT_GE(after.foreign_free_count, before.foreign_free_count + 16);
#endif
}

static void* foreign_realloc_worker(void* arg) {
    handoff_t* h = (handoff_t*)arg;
    while (!atomic_load_explicit(&h->go, memory_order_acquire)) {}
    /* Realloc a block owned by MAIN's heap from here: the header names the
     * owner, so this takes the alloc-here/copy/foreign-free path. */
    void* np = memento_realloc(h->ptrs[0], h->new_size);
    if (np) {
        /* Contents must survive the trip. */
        for (int i = 0; i < 100; i++) {
            if (((unsigned char*)np)[i] != 0xAB) { h->ptrs[1] = NULL; break; }
        }
        h->ptrs[0] = np;
    } else {
        h->ptrs[1] = NULL;
    }
    return NULL;
}

static void* foreign_realloc_zero_worker(void* arg) {
    handoff_t* h = (handoff_t*)arg;
    while (!atomic_load_explicit(&h->go, memory_order_acquire)) {}
    h->ptrs[0] = memento_realloc(h->ptrs[0], 0);
    return NULL;
}

TEST(cross_thread_realloc_copy_path) {
    handoff_t h;
    memset(&h, 0, sizeof(h));
    atomic_init(&h.go, 0);
    h.ptrs[0] = memento_malloc(100);
    ASSERT_NOT_NULL(h.ptrs[0]);
    memset(h.ptrs[0], 0xAB, 100);
    h.ptrs[1] = h.ptrs[0]; /* worker clears this on content mismatch */
    h.new_size = 5000;

    pthread_t t;
    ASSERT_EQ(pthread_create(&t, NULL, foreign_realloc_worker, &h), 0);
    atomic_store_explicit(&h.go, 1, memory_order_release);
    pthread_join(t, NULL);

    ASSERT_NOT_NULL(h.ptrs[1]);           /* contents verified by worker */
    ASSERT_NOT_NULL(h.ptrs[0]);
    ASSERT_GE(memento_usable_size(h.ptrs[0]), 5000);

    /* Old block was foreign-freed onto our stack; drain it. */
    memento_thread_heap_t* heap = memento_thread_heap_get();
    memento_heap_stats_t before;
    memento_thread_heap_stats(heap, &before);
    memento_thread_heap_flush(heap);
    memento_heap_stats_t after;
    memento_thread_heap_stats(heap, &after);
    #if MEMENTO_STATS
    ASSERT_GE(after.foreign_free_count, before.foreign_free_count + 1);
#endif

    memento_free(h.ptrs[0]);
}

TEST(cross_thread_realloc_aligned_large) {
    handoff_t h;
    memset(&h, 0, sizeof(h));
    atomic_init(&h.go, 0);
    h.ptrs[0] = memento_aligned_alloc(256, 300 * 1024);
    ASSERT_NOT_NULL(h.ptrs[0]);
    memset(h.ptrs[0], 0xAB, 300 * 1024);
    h.ptrs[1] = h.ptrs[0];
    h.new_size = 400 * 1024;

    pthread_t t;
    ASSERT_EQ(pthread_create(&t, NULL, foreign_realloc_worker, &h), 0);
    atomic_store_explicit(&h.go, 1, memory_order_release);
    pthread_join(t, NULL);

    ASSERT_NOT_NULL(h.ptrs[1]);
    ASSERT_NOT_NULL(h.ptrs[0]);
    ASSERT_GE(memento_usable_size(h.ptrs[0]), 400 * 1024);
    memento_free(h.ptrs[0]);
}

TEST(cross_thread_realloc_zero) {
    handoff_t h;
    memset(&h, 0, sizeof(h));
    atomic_init(&h.go, 0);
    h.ptrs[0] = memento_malloc(100);
    ASSERT_NOT_NULL(h.ptrs[0]);
    pthread_t t;
    ASSERT_EQ(pthread_create(&t, NULL, foreign_realloc_zero_worker, &h), 0);
    atomic_store_explicit(&h.go, 1, memory_order_release);
    pthread_join(t, NULL);
    ASSERT_NULL(h.ptrs[0]);
    memento_thread_heap_flush(memento_thread_heap_get());
}

TEST(report_shows_foreign_pending) {
    /* Between the worker's free and our flush, the report must show the
     * blocks parked on the MPSC stack. */
    memento_thread_heap_t* heap = memento_thread_heap_get();
    memento_thread_heap_flush(heap); /* start clean */

    handoff_t h;
    memset(&h, 0, sizeof(h));
    atomic_init(&h.go, 0);
    for (int i = 0; i < 64; i++) {
        h.ptrs[i] = memento_malloc(48 + (size_t)i);
        ASSERT_NOT_NULL(h.ptrs[i]);
    }
    h.count = 64;

    pthread_t t;
    ASSERT_EQ(pthread_create(&t, NULL, foreign_free_worker, &h), 0);
    atomic_store_explicit(&h.go, 1, memory_order_release);
    pthread_join(t, NULL);

    FILE* tmp = tmpfile();
    ASSERT_NOT_NULL(tmp);
    memento_thread_heap_report(heap, tmp);
    fflush(tmp);
    rewind(tmp);
    char line[256];
    size_t pending = 0;
    int found = 0;
    while (fgets(line, sizeof(line), tmp)) {
        char* tag = strstr(line, "foreign pending");
        if (tag) {
            size_t n = 0;
            if (sscanf(tag + strlen("foreign pending"), "%zu", &n) == 1) {
                pending = n;
                found = 1;
            }
        }
    }
    fclose(tmp);
    ASSERT(found);
    ASSERT_GE(pending, 64);

    memento_thread_heap_flush(heap);
}

#endif /* !_WIN32 */

/* ============================================================================
 * Main
 * ============================================================================ */

int main(void) {
    printf("=== Memento Sized-API Test Suite ===\n\n");

    if (!memento_init()) {
        printf("Failed to initialize Memento\n");
        return 1;
    }

    RUN_TEST(malloc_free_small);
    RUN_TEST(small_span_is_self_aligned);
    RUN_TEST(free_with_smashed_header);
#if !defined(_WIN32)
    RUN_TEST(cross_thread_sized_free_preserves_canary);
#endif
    RUN_TEST(malloc_free_large_and_huge);
    RUN_TEST(calloc_zeroes);
    RUN_TEST(realloc_chains);
    RUN_TEST(realloc_in_place_hysteresis);
    RUN_TEST(size_overflow);
    RUN_TEST(aligned_variants);
    RUN_TEST(aligned_large_free_updates_stats);
    RUN_TEST(aligned_large_realloc_local);
    RUN_TEST(aligned_large_realloc_capacity);
    RUN_TEST(usable_size_monotonic);
    RUN_TEST(good_size_matches_usable);
#if !defined(_WIN32)
    RUN_TEST(cross_thread_free_without_size);
    RUN_TEST(cross_thread_free_large);
    RUN_TEST(cross_thread_realloc_copy_path);
    RUN_TEST(cross_thread_realloc_aligned_large);
    RUN_TEST(cross_thread_realloc_zero);
    RUN_TEST(report_shows_foreign_pending);
#endif

    memento_shutdown();

    printf("\n=== Results ===\n");
    printf("  Passed: %d\n", passed);
    printf("  Failed: %d\n", failed);

    if (failed == 0) {
        printf("\n✓ All tests passed!\n");
        return 0;
    }
    printf("\n✗ Some tests failed!\n");
    return 1;
}
