/* Empty-span transfer regression. Tiny cache limits force the production
 * overflow path without requiring hundreds of MiB of live allocations.
 * The test-only mutex adapter inspects state at publication and pauses the
 * donor AFTER unlocking, allowing a real recipient to claim the span while
 * the donor is still inside its flush. No hooks are added to the library. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MEMENTO_SPAN_CACHE_MAX 1u
#define MEMENTO_GLOBAL_PAGE_CACHE 4u
#define MEMENTO_SPAN_PREFETCH 3u
#define MEMENTO_HEAP_RECYCLING 0
#define MEMENTO_CPU_HEAPS 0
#ifndef MEMENTO_SPAN_SIZE
#define MEMENTO_SPAN_SIZE (4u * MEMENTO_PAGE_SIZE)
#endif
#define MEMENTO_ENABLE_THP 0
static int observed_unlock(pthread_mutex_t *mutex);
#define pthread_mutex_unlock(mutex) observed_unlock(mutex)
#define MEMENTO_IMPLEMENTATION
#include "memento.h"
#undef pthread_mutex_unlock

enum { DONOR_SPANS = 10, MAX_BLOCKS = 8192, BLOCK_SIZE = 7000 };
static atomic_bool published, adopted;
static _Thread_local bool watch_publication;
static _Thread_local bool paused_once;
static memento_span_t *first_published;

static void check(bool ok, const char *what) {
    if (!ok) {
        fprintf(stderr, "span handoff: FAIL: %s\n", what);
        abort();
    }
}

/* Inspect only while the actual global cache mutex is held. On donor's
 * first publication pause AFTER releasing the lock, not before. */
static int observed_unlock(pthread_mutex_t *mutex) {
    bool pause = false;
    if (mutex == &memento_gpage_lock && watch_publication) {
        unsigned count = 0;
        for (memento_span_t *s = memento_gspan_head; s; s = s->free_next) {
            check(++count <= MEMENTO_GLOBAL_PAGE_CACHE, "global list bounded and acyclic");
            check(s->owner == NULL && s->next == NULL && s->reclaimed != 0,
                  "published span has no donor ownership or linkage");
        }
        check(count == memento_gspan_count, "global count matches list");
        if (memento_gspan_head && !paused_once) {
            first_published = memento_gspan_head;
            paused_once = true;
            pause = true;
        }
    }
    int rc = pthread_mutex_unlock(mutex);
    if (pause && !rc) {
        atomic_store_explicit(&published, true, memory_order_release);
        while (!atomic_load_explicit(&adopted, memory_order_acquire)) sched_yield();
    }
    return rc;
}

static void check_heap(memento_thread_heap_t *heap) {
    unsigned seen = 0, cached = 0;
    for (memento_span_t *s = heap->span_list; s; s = s->next) {
        check(++seen <= DONOR_SPANS + MEMENTO_SPAN_PREFETCH, "owner list acyclic");
        check(s->owner == heap, "owner matches list");
    }
    check(seen == heap->stats.span_count, "owner span count");
    for (memento_span_t *s = heap->span_free; s; s = s->free_next) {
        check(++cached <= seen, "local free list bounded and acyclic");
        check(s->owner == heap, "cached span belongs to owning heap");
        unsigned found = 0;
        for (memento_span_t *p = heap->span_list; p; p = p->next)
            if (p == s) ++found;
        check(found == 1, "free span occurs once in owner list");
    }
    check(cached == heap->span_free_count, "local free count");
}

static unsigned global_count(void) {
    MEMENTO_GPAGE_LOCK();
    unsigned result = memento_gspan_count;
    MEMENTO_GPAGE_UNLOCK();
    return result;
}

static void *donor(void *arg) {
    (void)arg;
    memento_thread_heap_t *heap = memento_thread_heap_get();
    check(heap, "donor heap");
    void *blocks[MAX_BLOCKS];
    unsigned n = 0, spans = 0;
    memento_span_t *last = NULL;
    while (spans != DONOR_SPANS) {
        check(n < MAX_BLOCKS, "bounded allocation count");
        blocks[n] = memento_malloc(BLOCK_SIZE);
        check(blocks[n], "donor allocation");
        memento_span_t *s = memento_span_of(blocks[n++]);
        if (s != last) {
            last = s;
            ++spans;
        }
    }
    /* Hold the final active block. Free everything else, then flush: many
     * empty old spans, including multiple transfers in one traversal. */
    for (unsigned i = 0; i + 1 < n; ++i) memento_free(blocks[i]);
    watch_publication = true;
    memento_thread_heap_flush(heap);
    watch_publication = false;
    check(paused_once, "overflow reached global cache");
    check(global_count() == MEMENTO_GLOBAL_PAGE_CACHE, "single flush filled global cache");
    check_heap(heap);
    check(heap->span_free_count > MEMENTO_SPAN_CACHE_MAX, "full global cache falls back locally");
    check(memento_span_of(blocks[n-1])->owner == heap, "live donor block retained");
    memento_free(blocks[n-1]);
    memento_heap_release_caches(heap);
    check_heap(heap);
    return NULL;
}

static void *batch_recipient(void *arg) {
    (void)arg;
    memento_thread_heap_t *heap = memento_thread_heap_get();
    check(heap, "batch recipient heap");
    unsigned before = global_count();
    check(before >= MEMENTO_SPAN_PREFETCH, "global cache populated");
    unsigned char *p = memento_malloc(128);
    check(p, "batch recipient allocation");
    memset(p, 0x6b, 128);
    check(heap->span_free_count == MEMENTO_SPAN_PREFETCH - 1u, "prefetched surplus cached");
    check(global_count() == before - MEMENTO_SPAN_PREFETCH, "exact batch transfer");
    for (memento_span_t *s = heap->span_free; s; s = s->free_next)
        check(s->reclaimed != 0, "adopted surplus stays reclaimed until claim");
    for (unsigned i = 0; i < 4; ++i) {
        memento_thread_heap_flush(heap);
        check_heap(heap);
        check(heap->span_free_count == MEMENTO_SPAN_PREFETCH - 1u,
              "flush must not reclaim already-cached spans");
        check(global_count() == before - MEMENTO_SPAN_PREFETCH, "no duplicate global transfers");
        check(p[0] == 0x6b && p[127] == 0x6b, "live allocation survives repeated flush");
    }
    /* Force a distinct size class to claim a previously cached span. */
    void *q = memento_malloc(256);
    check(q && memento_span_of(q)->owner == heap, "surplus reused by new class");
    check(memento_span_of(q)->reclaimed == 0, "claimed span marked active");
    check(heap->span_free_count == MEMENTO_SPAN_PREFETCH - 2u, "one surplus consumed");
    memento_free(q);
    memento_free(p);
    memento_heap_release_caches(heap);
    check_heap(heap);
    return NULL;
}

/* Build an empty active page with a live bump cursor, then park its
 * span (the old class has advanced to a new partial span). Reclaim must
 * invalidate both the active page and the cursor before parking it. */
static void test_cursor(memento_thread_heap_t *heap) {
    size_t sc = memento_size_class_for(128);
    memento_span_t *s = memento_span_for_class(heap, sc);
    check(s, "cursor span");
    memento_page_t *pg = memento_page_claim_virgin(heap, s, sc);
    check(pg && !pg->nused && heap->carve[sc].stride != 0, "empty page with carve cursor");
    /* Acquire another class before either is reclaimed. Its prefetch
     * leaves a full local cache, forcing the direct (non-flush) handoff. */
    size_t other = memento_size_class_for(256);
    memento_span_t *t = memento_span_for_class(heap, other);
    check(t && t != s && memento_page_claim_virgin(heap, t, other),
          "second cursor span");
    heap->span_partial[sc] = NULL;
    heap->span_partial[other] = NULL;
    memento_span_reclaim(heap, s, sc);
    check(!heap->active[sc] && !heap->carve[sc].bump &&
          !heap->carve[sc].rem && !heap->carve[sc].stride,
          "reclaim invalidates carve cursor");
    memento_span_reclaim(heap, t, other);
    check_heap(heap);
    check(global_count() >= 2, "direct handoff populated global cache");
    memento_heap_release_caches(heap);
    check_heap(heap);
}

int main(void) {
    alarm(60);
    check(memento_init(), "init");
    memento_thread_heap_t *heap = memento_thread_heap_get();
    check(heap, "recipient heap");
#if MEMENTO_PLATFORM_POSIX && defined(__linux__) && !MEMENTO_PLATFORM_WASM
    /* The test uses sub-THP spans. Skip the unrelated kernel collapse hint. */
    memento_collapse_supported = 0;
#endif
    pthread_t producer, batch;
    check(pthread_create(&producer, NULL, donor, NULL) == 0, "donor create");
    while (!atomic_load_explicit(&published, memory_order_acquire)) sched_yield();
    unsigned char *p = memento_malloc(64);
    check(p && memento_span_of(p) == first_published, "recipient claims while donor paused");
    check(memento_span_of(p)->owner == heap, "recipient owns span");
    memset(p, 0x42, 64);
    atomic_store_explicit(&adopted, true, memory_order_release);
    check(pthread_join(producer, NULL) == 0, "donor join");
    check(memento_span_of(p)->owner == heap && p[0] == 0x42 && p[63] == 0x42,
          "donor cannot mutate recipient span after publication");
    check_heap(heap);
    check(pthread_create(&batch, NULL, batch_recipient, NULL) == 0, "batch create");
    check(pthread_join(batch, NULL) == 0, "batch join");
    memento_free(p);
    memento_heap_release_caches(heap);
    check_heap(heap);
    memento_malloc_trim();
    check(global_count() == 0, "trim drained global cache");
    test_cursor(heap);
    check(global_count() != 0, "global cache populated before shutdown");
    memento_shutdown();
    check(global_count() == 0, "shutdown drained global cache");
    check(memento_init(), "re-init after global drain");
    void *again = memento_malloc(128);
    check(again, "allocation after global drain");
    memento_free(again);
    memento_shutdown();
    alarm(0);
    puts("span handoff PASS: concurrent adoption, complete flush traversal, "
         "full-cache fallback, batch surplus, repeat flush, trim, carve cursor, shutdown/re-init");
    return 0;
}
