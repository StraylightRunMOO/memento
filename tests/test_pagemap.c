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

    fail_metadata = 0;
    void* p = memento_thread_heap_alloc(&heap, 128);
    ASSERT(p != NULL);
    ASSERT(memento_pagemap_lookup(p) == memento_page_of(p));
    memento_thread_heap_free(&heap, p, 128);
    memento_thread_heap_flush(&heap);
    memento_heap_release_caches(&heap);
    memento_malloc_trim();
    return 0;
}
