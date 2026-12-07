#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdlib.h>

static int fail_metadata;

static void* test_metadata_malloc(size_t size) {
    if (fail_metadata) return NULL;
    return malloc(size);
}

#define MEMENTO_MALLOC(size) test_metadata_malloc(size)
#define MEMENTO_IMPLEMENTATION
#include "memento.h"

#include <stdio.h>

#define ASSERT(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "Assertion failed at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        return 1; \
    } \
} while (0)

int main(void) {
    memento_thread_heap_t heap = {0};
    fail_metadata = 1;
    ASSERT(memento_thread_heap_alloc(&heap, 128) == NULL);
    memento_span_t* span = heap.span_list;
    memento_span_t* partial = heap.span_partial[memento_size_class_for(128)];
    ASSERT(span != NULL);
    ASSERT(span == partial);
    ASSERT(heap.stats.span_count == 1);
    ASSERT(memento_pagemap_lookup(memento_span_page_at(span, 1)) == NULL);
    for (unsigned i = 0; i < 3; i++) {
        ASSERT(memento_thread_heap_alloc(&heap, 128) == NULL);
        ASSERT(heap.span_list == span);
        ASSERT(heap.span_partial[memento_size_class_for(128)] == partial);
        ASSERT(heap.stats.span_count == 1);
    }

    fail_metadata = 0;
    void* p = memento_thread_heap_alloc(&heap, 128);
    ASSERT(p != NULL);
    ASSERT(memento_span_of(p) == span);
    ASSERT(heap.span_list == span);
    ASSERT(heap.stats.span_count == 1);
    ASSERT(memento_pagemap_lookup(p) == memento_page_of(p));
    memento_thread_heap_free(&heap, p, 128);
    memento_thread_heap_flush(&heap);
    memento_heap_release_caches(&heap);
    memento_malloc_trim();
    return 0;
}
