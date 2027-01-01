/*
 * Page-map publication, rollback, and teardown.
 * Deliberately force the first-publication race using the metadata allocator
 * hook, then exercise real sized allocations and foreign frees.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { THREADS = 8, BLOCKS = 512 };
static atomic_uint entered, allocated, released;
static atomic_bool publish;
static _Thread_local bool gate_alloc, fail_alloc;

static void *metadata_alloc(size_t n) {
    if (fail_alloc) {
        fail_alloc = false;
        return NULL;
    }
    void *p = malloc(n);
    if (p) atomic_fetch_add(&allocated, 1);
    if (gate_alloc) {
        if (!p) abort();
        gate_alloc = false;
        atomic_fetch_add(&entered, 1);
        while (!atomic_load(&publish)) sched_yield();
    }
    return p;
}

static void metadata_free(void *p, size_t n) {
    (void)n;
    if (p) atomic_fetch_add(&released, 1);
    free(p);
}

#define MEMENTO_MALLOC(n) metadata_alloc(n)
#define MEMENTO_FREE(p,n) metadata_free(p,n)
#define MEMENTO_IMPLEMENTATION
#include "memento.h"

static void check(bool ok, const char *what) {
    if (!ok) {
        fprintf(stderr, "page map: FAIL: %s\n", what);
        abort();
    }
}

static void check_empty_map(void) {
    for (unsigned b = 0; b < MEMENTO_PM_BUCKETS; ++b)
        check(!memento_atomic_ptr_load_acquire(&memento_pm_bucket[b]), "empty directory bucket");
}

typedef struct {
    uintptr_t key;
    memento_pm_dir_t *got;
} creator_t;

static void *create_directory(void *arg) {
    creator_t *c = (creator_t*)arg;
    /* The key is an integer for a directory unit test, not a pointer
     * dereference. The hooked allocator forces all creators to miss
     * before any one can publish. */
    gate_alloc = true;
    c->got = memento_pm_dir(c->key << MEMENTO_PM_DIR_SHIFT, 1);
    check(c->got && c->got->key == c->key, "creation result");
    return NULL;
}

static void test_publication(void) {
    pthread_t threads[THREADS];
    creator_t c[THREADS];
    unsigned nkeys = UINTPTR_MAX > UINT32_MAX ? 2u : 1u;
    unsigned before_alloc = atomic_load(&allocated);
    unsigned before_free = atomic_load(&released);
    atomic_store(&entered, 0);
    atomic_store(&publish, false);

    for (unsigned i = 0; i < THREADS; ++i) {
        /* Same key AND a different key hashing to the same bucket. */
        c[i].key = 1u + (uintptr_t)(i % nkeys) * MEMENTO_PM_BUCKETS;
        c[i].got = NULL;
        check(pthread_create(&threads[i], NULL, create_directory, &c[i]) == 0,
              "concurrent creator");
    }
    while (atomic_load(&entered) != THREADS) sched_yield();
    atomic_store(&publish, true);
    for (unsigned i = 0; i < THREADS; ++i) {
        check(pthread_join(threads[i], NULL) == 0, "creator join");
        check(c[i].got == c[i % nkeys].got, "one unique directory per key");
    }
    check(atomic_load(&allocated) - before_alloc == THREADS, "every creator allocated");
    check(atomic_load(&released) - before_free == THREADS - nkeys, "losing candidates freed");
    unsigned seen = 0;
    for (memento_pm_dir_t *d = (memento_pm_dir_t*)memento_atomic_ptr_load_acquire(
                 &memento_pm_bucket[1]); d; d = d->next) {
        check(d->key == 1u || (nkeys == 2 && d->key == 1u + MEMENTO_PM_BUCKETS),
              "correct bucket chain");
        ++seen;
        check(seen <= nkeys, "no duplicate or cycle");
        for (size_t j = 0; j < MEMENTO_PM_LEAF_LEN; ++j)
            check(!memento_atomic_ptr_load_acquire(&d->leaf[j]), "initialized leaf");
    }
    check(seen == nkeys, "no lost colliding directory");
}

/* A portable reusable barrier (macOS has no pthread_barrier_t). */
static pthread_mutex_t barrier_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t barrier_cond = PTHREAD_COND_INITIALIZER;
static unsigned arrived, generation;

static void barrier(void) {
    check(pthread_mutex_lock(&barrier_lock) == 0, "barrier lock");
    unsigned g = generation;
    if (++arrived == THREADS) {
        arrived = 0;
        ++generation;
        check(pthread_cond_broadcast(&barrier_cond) == 0, "barrier broadcast");
    } else {
        while (generation == g)
            check(pthread_cond_wait(&barrier_cond, &barrier_lock) == 0, "barrier wait");
    }
    check(pthread_mutex_unlock(&barrier_lock) == 0, "barrier unlock");
}

static void *blocks[THREADS][BLOCKS];

static size_t object_size(unsigned i) {
    static const size_t sz[] = {32, 64, 128, 256, 512, 1024, 2048, 4096};
    return sz[i % (sizeof(sz) / sizeof(sz[0]))];
}

static void *allocate_and_free(void *arg) {
    unsigned id = *(const unsigned*)arg;
    memento_thread_heap_t *heap = memento_thread_heap_get();
    check(heap != NULL, "thread heap");
    barrier();
    for (unsigned i = 0; i < BLOCKS; ++i) {
        size_t n = object_size(i);
        unsigned char *p = (unsigned char*)memento_malloc(n);
        check(p != NULL, "sized allocation");
        memset(p, (int)(id + 1u), n);
        blocks[id][i] = p;
        check(memento_pagemap_lookup(p) == memento_page_of(p), "registered page");
        if (i)
            check(memento_pagemap_lookup(blocks[id][i-1]) ==
                  memento_page_of(blocks[id][i-1]), "previous live page remains registered");
    }
    barrier();
    unsigned neighbor = (id + 1u) % THREADS;
    for (unsigned i = 0; i < BLOCKS; ++i) {
        const unsigned char *p = (const unsigned char*)blocks[neighbor][i];
        size_t n = object_size(i);
        check(p[0] == (unsigned char)(neighbor + 1u) &&
              p[n-1] == (unsigned char)(neighbor + 1u), "published allocation intact");
        check(memento_pagemap_lookup(p) == memento_page_of(p), "foreign page lookup");
        check(memento_heap_usable_size(p) >= n, "sized usable capacity");
        memento_free((void*)p);
    }
    barrier();
    /* No outstanding users: the owner may release its own spans. */
    memento_heap_release_caches(heap);
    return NULL;
}

static void test_foreign(void) {
    pthread_t threads[THREADS];
    unsigned id[THREADS];
    for (unsigned i = 0; i < THREADS; ++i) {
        id[i] = i;
        check(pthread_create(&threads[i], NULL, allocate_and_free, &id[i]) == 0, "worker create");
    }
    for (unsigned i = 0; i < THREADS; ++i)
        check(pthread_join(threads[i], NULL) == 0, "worker join");
}

static void test_oom_and_reinit(void) {
    check(memento_init(), "init after shutdown");
    check_empty_map();
    memento_thread_heap_t *heap = memento_thread_heap_get();
    check(heap, "heap after shutdown");
    unsigned before = atomic_load(&allocated);
    fail_alloc = true;
    void *p = memento_malloc(256);
    check(!p && !fail_alloc, "directory OOM propagates through sized allocation");
    check(atomic_load(&allocated) == before, "no directory published under OOM");
    check_empty_map();
    size_t sc = memento_size_class_for(256 + MEMENTO_SIZED_HEADER_SIZE);
    check(heap->span_partial[sc] && heap->span_partial[sc]->carved == 0,
          "failed page reservation leaves virgin slot retryable");
    p = memento_malloc(256);
    check(p && memento_pagemap_lookup(p) == memento_page_of(p), "OOM retry succeeds");
    uintptr_t a = (uintptr_t)p;
    memento_free(p);
    memento_heap_release_caches(heap);
    /* The integer key is used only to inspect metadata, not dereference
     * the now-invalid allocation. */
    memento_malloc_trim();
    memento_pm_dir_t *d = memento_pm_dir(a, 0);
    check(d && !memento_atomic_ptr_load_acquire(&d->leaf[memento_pm_leaf_index(a)]),
          "unmapped page isn't discoverable");
}

int main(void) {
    alarm(60);
    check(memento_init(), "init");
    test_publication();
    test_foreign();
    memento_shutdown();
    check_empty_map();
    check(atomic_load(&allocated) == atomic_load(&released), "control allocations reclaimed");

    /* Repeated teardown and real allocation, including injected OOM. */
    for (unsigned i = 0; i < 4; ++i) {
        test_oom_and_reinit();
        memento_shutdown();
        check_empty_map();
        check(atomic_load(&allocated) == atomic_load(&released), "no metadata retained across shutdown");
    }
    alarm(0);
    printf("page map PASS: %u concurrent creators, %u cross-thread sized frees, "
           "%u metadata allocations/frees, OOM + 4 shutdown/reinit cycles\n",
           THREADS, THREADS * BLOCKS, atomic_load(&allocated));
    return 0;
}
