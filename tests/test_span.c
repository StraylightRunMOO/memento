#include <stddef.h>

static int test_discard_fail;
static int test_discard(const void* ptr, size_t len);
#define MEMENTO_TEST_DISCARD(ptr, len) test_discard((ptr), (len))
#define MEMENTO_SPAN_CACHE_MAX 2
#define MEMENTO_SPAN_PREFETCH 2
#define MEMENTO_GLOBAL_PAGE_CACHE 8
#define MEMENTO_IMPLEMENTATION
#include "memento.h"

#include <stdio.h>
#include <string.h>

static int test_discard(const void* ptr, size_t len) {
    (void)ptr;
    (void)len;
    return !test_discard_fail;
}

#define TEST(name) static void test_##name(void)
#define RUN_TEST(name) do { \
    int failures_before = failed; \
    printf("  %-40s ", #name); \
    fflush(stdout); \
    test_##name(); \
    if (failed == failures_before) { \
        passed++; \
        printf("PASS\n"); \
    } \
} while (0)
#define ASSERT(cond) do { \
    if (!(cond)) { \
        printf("FAIL\n    Assertion: %s\n    File: %s:%d\n", \
               #cond, __FILE__, __LINE__); \
        failed++; \
        return; \
    } \
} while (0)
#define ASSERT_NOT_NULL(p) ASSERT((p) != NULL)
#define ASSERT_EQ(a, b) ASSERT((a) == (b))

static int passed;
static int failed;

static memento_span_t* test_span_attach(memento_thread_heap_t* heap, int sc, int parked) {
    memento_span_t* span = memento_os_alloc_aligned(MEMENTO_SPAN_SIZE, MEMENTO_SPAN_SIZE);
    if (!span) return NULL;
    memento_span_init_header(span, heap);
    span->next = heap->span_list;
    heap->span_list = span;
    span->sc = sc;
    if (parked) {
        span->reclaimed = 1;
        span->free_next = heap->span_free;
        heap->span_free = span;
        heap->span_free_count++;
    }
    return span;
}

static void test_fill_local_cache(memento_thread_heap_t* heap) {
    for (unsigned i = 0; i < MEMENTO_SPAN_CACHE_MAX; i++) {
        memento_span_t* span = test_span_attach(heap, -1, 1);
        ASSERT_NOT_NULL(span);
    }
}

static int test_next_list_cyclic(memento_span_t* head) {
    memento_span_t* slow = head;
    memento_span_t* fast = head;
    while (fast && fast->next) {
        slow = slow->next;
        fast = fast->next->next;
        if (slow == fast) return 1;
    }
    return 0;
}

static int test_free_list_cyclic(memento_span_t* head) {
    memento_span_t* slow = head;
    memento_span_t* fast = head;
    while (fast && fast->free_next) {
        slow = slow->free_next;
        fast = fast->free_next->free_next;
        if (slow == fast) return 1;
    }
    return 0;
}

static int test_heap_valid(const memento_thread_heap_t* heap) {
    size_t count = 0;
    uint32_t free_count = 0;
    if (test_next_list_cyclic(heap->span_list) || test_free_list_cyclic(heap->span_free)) {
        return 0;
    }
    for (memento_span_t* s = heap->span_list; s; s = s->next) {
        if (s->owner != heap) return 0;
        count++;
    }
    if (count != heap->stats.span_count) return 0;
    for (memento_span_t* s = heap->span_free; s; s = s->free_next) {
        memento_span_t* listed = heap->span_list;
        if (s->owner != heap) return 0;
        free_count++;
        while (listed && listed != s) listed = listed->next;
        if (!listed) return 0;
    }
    return free_count == heap->span_free_count;
}

static int test_global_valid(void) {
    uint32_t count = 0;
    if (test_free_list_cyclic(memento_gspan_head)) return 0;
    for (memento_span_t* s = memento_gspan_head; s; s = s->free_next) {
        if (s->owner != NULL || s->next != NULL) return 0;
        count++;
    }
    return count == memento_gspan_count;
}

static void test_cleanup(memento_thread_heap_t* heap) {
    memento_heap_release_caches(heap);
    memento_malloc_trim();
}

TEST(validators_detect_cycles) {
    memento_span_t a = {0};
    memento_span_t b = {0};
    a.next = &b;
    b.next = &a;
    ASSERT(test_next_list_cyclic(&a));
    a.free_next = &b;
    b.free_next = &a;
    ASSERT(test_free_list_cyclic(&a));
}

TEST(public_api_flush_and_class_reuse) {
    memento_thread_heap_t heap = {0};
    unsigned char* live = memento_thread_heap_alloc(&heap, 128);
    ASSERT_NOT_NULL(live);
    for (unsigned i = 0; i < 128; i++) live[i] = (unsigned char)(i ^ 0x5a);
    memento_thread_heap_flush(&heap);
    for (unsigned i = 0; i < 128; i++) ASSERT_EQ(live[i], (unsigned char)(i ^ 0x5a));

    memento_thread_heap_free(&heap, live, 128);
    heap.span_partial[memento_size_class_for(128)] = NULL;
    memento_thread_heap_flush(&heap);

    void* blocks[32];
    for (unsigned i = 0; i < 32; i++) {
        blocks[i] = memento_thread_heap_alloc(&heap, 512);
        ASSERT_NOT_NULL(blocks[i]);
        memset(blocks[i], (int)i + 1, 512);
    }
    memento_thread_heap_flush(&heap);
    for (unsigned i = 0; i < 32; i++) {
        ASSERT(((unsigned char*)blocks[i])[0] == (unsigned char)i + 1);
        ASSERT(((unsigned char*)blocks[i])[511] == (unsigned char)i + 1);
        memento_thread_heap_free(&heap, blocks[i], 512);
    }
    heap.span_partial[memento_size_class_for(512)] = NULL;
    memento_thread_heap_flush(&heap);
    memento_thread_heap_flush(&heap);
    ASSERT(test_heap_valid(&heap));
    test_cleanup(&heap);
}

TEST(flush_reclaims_multiple_spans) {
    memento_thread_heap_t heap = {0};
    test_fill_local_cache(&heap);
    for (unsigned i = 0; i < 3; i++) ASSERT_NOT_NULL(test_span_attach(&heap, 0, 0));
    memento_thread_heap_flush(&heap);
    ASSERT(memento_gspan_count == 3);
    ASSERT(heap.span_free_count == MEMENTO_SPAN_CACHE_MAX);
    ASSERT(test_heap_valid(&heap));
    ASSERT(test_global_valid());
    test_cleanup(&heap);
}

TEST(flush_preserves_live_spans) {
    memento_thread_heap_t heap = {0};
    memento_span_t* span = test_span_attach(&heap, 0, 0);
    memento_page_t* page;
    ASSERT_NOT_NULL(span);
    span->carved = 1;
    page = memento_span_page_at(span, 1);
    page->nused = 1;
    memento_thread_heap_flush(&heap);
    ASSERT(heap.span_list == span);
    ASSERT(span->owner == &heap);
    ASSERT(span->reclaimed == 0);
    ASSERT(memento_gspan_count == 0);
    page->nused = 0;
    test_cleanup(&heap);
}

TEST(flush_preserves_partial_span) {
    memento_thread_heap_t heap = {0};
    memento_span_t* span = test_span_attach(&heap, 0, 0);
    ASSERT_NOT_NULL(span);
    span->carved = 1;
    heap.span_partial[0] = span;
    memento_thread_heap_flush(&heap);
    ASSERT(heap.span_list == span);
    ASSERT(heap.span_partial[0] == span);
    ASSERT(span->reclaimed == 0);
    ASSERT(test_heap_valid(&heap));
    test_cleanup(&heap);
}

TEST(flush_after_global_prefetch) {
    memento_thread_heap_t old_heap = {0};
    memento_thread_heap_t new_heap = {0};
    test_fill_local_cache(&old_heap);
    for (unsigned i = 0; i < 2; i++) {
        memento_span_t* span = test_span_attach(&old_heap, 0, 0);
        ASSERT_NOT_NULL(span);
        span->carved = 1;
        span->live = 7;
    }
    memento_thread_heap_flush(&old_heap);
    ASSERT(memento_gspan_count == 2);
    memento_heap_fill_span_cache(&new_heap);
    ASSERT(new_heap.span_free_count == 2);
    for (memento_span_t* s = new_heap.span_free; s; s = s->free_next) {
        ASSERT(s->owner == &new_heap);
        ASSERT(s->sc == -1);
        ASSERT(s->carved == 0);
        ASSERT(s->live == 0);
        ASSERT(s->reclaimed == 1 || s->reclaimed == 2);
    }
    memento_thread_heap_flush(&new_heap);
    ASSERT(new_heap.span_free_count == 2);
    ASSERT(memento_gspan_count == 0);
    ASSERT(test_heap_valid(&new_heap));
    test_cleanup(&new_heap);
    test_cleanup(&old_heap);
}

TEST(flush_idempotence) {
    memento_thread_heap_t heap = {0};
    memento_span_t* span = test_span_attach(&heap, 0, 0);
    ASSERT_NOT_NULL(span);
    memento_thread_heap_flush(&heap);
    memento_thread_heap_flush(&heap);
    ASSERT(heap.span_free == span);
    ASSERT(span->free_next == NULL);
    ASSERT(heap.span_free_count == 1);
    ASSERT(test_heap_valid(&heap));
    test_cleanup(&heap);
}

TEST(span_reuse_different_class) {
    memento_thread_heap_t old_heap = {0};
    memento_thread_heap_t new_heap = {0};
    memento_span_t* adopted;
    test_fill_local_cache(&old_heap);
    ASSERT_NOT_NULL(test_span_attach(&old_heap, 0, 0));
    memento_thread_heap_flush(&old_heap);
    adopted = memento_span_for_class(&new_heap, 3);
    ASSERT_NOT_NULL(adopted);
    ASSERT(adopted->owner == &new_heap);
    ASSERT(adopted->sc == 3);
    ASSERT(adopted->carved == 0);
    ASSERT(adopted->live == 0);
    ASSERT(test_heap_valid(&new_heap));
    test_cleanup(&new_heap);
    test_cleanup(&old_heap);
}

TEST(span_reuse_calloc_zeroing) {
    memento_thread_heap_t old_heap = {0};
    memento_thread_heap_t new_heap = {0};
    unsigned char* p = memento_thread_heap_alloc(&old_heap, 128);
    unsigned char* q;
    ASSERT_NOT_NULL(p);
    memset(p, 0xa5, 128);
    test_fill_local_cache(&old_heap);
    memento_thread_heap_free(&old_heap, p, 128);
    old_heap.span_partial[memento_size_class_for(128)] = NULL;
    memento_thread_heap_flush(&old_heap);
    ASSERT(memento_gspan_count == 1);
    q = memento_heap_calloc(&new_heap, 1, 128);
    ASSERT_NOT_NULL(q);
    ASSERT(memento_span_of(q) == memento_span_of(p));
    for (unsigned i = 0; i < 128; i++) ASSERT(q[i] == 0);
    memento_heap_mfree(&new_heap, q);
    test_cleanup(&new_heap);
    test_cleanup(&old_heap);
}

TEST(discard_failure_preserves_calloc_zeroing) {
    memento_thread_heap_t heap = {0};
    unsigned char* p = memento_heap_malloc(&heap, 256);
    ASSERT_NOT_NULL(p);
    memset(p, 0xa5, 256);
    memento_span_t* span = memento_span_of(p);
    size_t sc = memento_size_class_for(256 + MEMENTO_SIZED_HEADER_SIZE);
    memento_heap_mfree(&heap, p);
    heap.span_partial[sc] = NULL;
    memento_thread_heap_flush(&heap);
    ASSERT(span->reclaimed == 1);

    test_discard_fail = 1;
    memento_span_purge_stale(&heap, ~(uint64_t)0);
    ASSERT(span->reclaimed == 1);
    unsigned char* q = memento_heap_calloc(&heap, 1, 256);
    ASSERT_NOT_NULL(q);
    ASSERT(memento_span_of(q) == span);
    for (unsigned i = 0; i < 256; i++) ASSERT(q[i] == 0);
    memento_heap_mfree(&heap, q);
    heap.span_partial[sc] = NULL;
    memento_thread_heap_flush(&heap);
    test_discard_fail = 0;
    test_cleanup(&heap);
}

TEST(global_cache_full_fallback) {
    memento_thread_heap_t old_heap = {0};
    memento_thread_heap_t heap = {0};
    memento_span_t* retained;
    for (unsigned i = 0; i < MEMENTO_GLOBAL_PAGE_CACHE; i++) {
        memento_span_t* span = test_span_attach(&old_heap, 0, 0);
        ASSERT_NOT_NULL(span);
        ASSERT(memento_gspan_transfer(&old_heap, span, NULL));
    }
    ASSERT(memento_gspan_count == MEMENTO_GLOBAL_PAGE_CACHE);
    test_fill_local_cache(&heap);
    retained = test_span_attach(&heap, 0, 0);
    ASSERT_NOT_NULL(retained);
    memento_span_reclaim(&heap, retained, 0);
    ASSERT(retained->owner == &heap);
    ASSERT(retained->reclaimed != 0);
    ASSERT(heap.span_free == retained);
    ASSERT(heap.span_free_count == MEMENTO_SPAN_CACHE_MAX + 1);
    ASSERT(memento_gspan_count == MEMENTO_GLOBAL_PAGE_CACHE);
    ASSERT(test_heap_valid(&heap));
    ASSERT(test_global_valid());
    test_cleanup(&heap);
    test_cleanup(&old_heap);
}

TEST(foreign_free_then_flush) {
    memento_thread_heap_t heap = {0};
    void* p = memento_thread_heap_alloc(&heap, 256);
    void* q;
    ASSERT_NOT_NULL(p);
    memento_thread_heap_free(&heap, p, 256);
    ASSERT(memento_atomic_ptr_load_relaxed(&memento_page_of(p)->thread_free) == p);
    memento_thread_heap_flush(&heap);
    ASSERT(memento_atomic_ptr_load_relaxed(&memento_page_of(p)->thread_free) == NULL);
    q = memento_heap_calloc(&heap, 1, 256);
    ASSERT_NOT_NULL(q);
    for (unsigned i = 0; i < 256; i++) ASSERT(((unsigned char*)q)[i] == 0);
    memento_heap_mfree(&heap, q);
    test_cleanup(&heap);
}

int main(void) {
    printf("=== Memento Span Lifecycle Test Suite ===\n");
    RUN_TEST(validators_detect_cycles);
    RUN_TEST(public_api_flush_and_class_reuse);
    RUN_TEST(flush_reclaims_multiple_spans);
    RUN_TEST(flush_preserves_live_spans);
    RUN_TEST(flush_preserves_partial_span);
    RUN_TEST(flush_after_global_prefetch);
    RUN_TEST(flush_idempotence);
    RUN_TEST(span_reuse_different_class);
    RUN_TEST(span_reuse_calloc_zeroing);
    RUN_TEST(discard_failure_preserves_calloc_zeroing);
    RUN_TEST(global_cache_full_fallback);
    RUN_TEST(foreign_free_then_flush);
    printf("=== Results ===\n  Passed: %d\n  Failed: %d\n", passed, failed);
    return failed == 0 ? 0 : 1;
}
