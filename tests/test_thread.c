/*
 * Memento Thread Safety Test Suite
 *
 * Tests multi-threaded allocation patterns and foreign deallocation.
 * Portable across POSIX (pthread) and Windows (CreateThread).
 */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

struct memento_span_s;
static void memento_test_gspan_published(struct memento_span_s* span);
#define MEMENTO_GSPAN_PUBLISHED_HOOK(s) memento_test_gspan_published(s)
#define MEMENTO_IMPLEMENTATION
#include "memento.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
    #ifdef _MSC_VER
    #include <dbghelp.h>
    /* Retain the crashing source location in otherwise terse Windows CTest
     * logs. This is test-only and does not recover from access violations. */
    static LONG WINAPI report_crash(EXCEPTION_POINTERS* ep) {
        static LONG reporting;
        if (InterlockedExchange(&reporting, 1) == 0) {
            DWORD64 addr = (DWORD64)(uintptr_t)ep->ExceptionRecord->ExceptionAddress;
            HANDLE proc = GetCurrentProcess();
            union {
                SYMBOL_INFO symbol;
                unsigned char storage[sizeof(SYMBOL_INFO) + MAX_SYM_NAME];
            } sym = {0};
            IMAGEHLP_LINE64 line = {0};
            DWORD64 off = 0;
            DWORD disp = 0;
            sym.symbol.SizeOfStruct = sizeof(SYMBOL_INFO);
            sym.symbol.MaxNameLen = MAX_SYM_NAME;
            line.SizeOfStruct = sizeof(line);
            fprintf(stderr, "\nWindows exception 0x%08lx at %p\n",
                    (unsigned long)ep->ExceptionRecord->ExceptionCode,
                    ep->ExceptionRecord->ExceptionAddress);
            if (ep->ExceptionRecord->NumberParameters >= 2)
                fprintf(stderr, "access: %llu address %p\n",
                        (unsigned long long)ep->ExceptionRecord->ExceptionInformation[0],
                        (void*)ep->ExceptionRecord->ExceptionInformation[1]);
            if (SymFromAddr(proc, addr, &off, &sym.symbol))
                fprintf(stderr, "function: %s+%llu\n",
                        sym.symbol.Name, (unsigned long long)off);
            if (SymGetLineFromAddr64(proc, addr, &disp, &line))
                fprintf(stderr, "%s:%lu\n", line.FileName, (unsigned long)line.LineNumber);
            fflush(stderr);
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
    #endif
    typedef HANDLE memento_test_thread_t;
    typedef DWORD (WINAPI *memento_test_start_fn)(void*);

    static int memento_test_thread_create(memento_test_thread_t* t,
                                          memento_test_start_fn fn, void* arg) {
        *t = CreateThread(NULL, 0, fn, arg, 0, NULL);
        return *t != NULL ? 0 : -1;
    }

    static int memento_test_thread_join(memento_test_thread_t t, void** result) {
        DWORD code = 0;
        WaitForSingleObject(t, INFINITE);
        GetExitCodeThread(t, &code);
        CloseHandle(t);
        if (result) *result = (void*)(uintptr_t)code;
        return 0;
    }

    static void memento_test_sleep_us(unsigned us) {
        if (us == 0) {
            Sleep(0);
        } else {
            Sleep((us + 999) / 1000);
        }
    }

    #define MEMENTO_TEST_THREAD_RET     DWORD WINAPI
    #define MEMENTO_TEST_THREAD_RETURN(x) return (DWORD)(uintptr_t)(x)
#else
    #include <pthread.h>
    #include <unistd.h>
    #include <time.h>
    typedef pthread_t memento_test_thread_t;
    typedef void* (*memento_test_start_fn)(void*);

    static int memento_test_thread_create(memento_test_thread_t* t,
                                          memento_test_start_fn fn, void* arg) {
        return pthread_create(t, NULL, fn, arg);
    }

    static int memento_test_thread_join(memento_test_thread_t t, void** result) {
        return pthread_join(t, result);
    }

    static void memento_test_sleep_us(unsigned us) {
        struct timespec ts;
        ts.tv_sec = (time_t)(us / 1000000u);
        ts.tv_nsec = (long)(us % 1000000u) * 1000L;
        nanosleep(&ts, NULL);
    }

    #define MEMENTO_TEST_THREAD_RET     void*
    #define MEMENTO_TEST_THREAD_RETURN(x) return (void*)(x)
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

#define ASSERT_NOT_NULL(p) ASSERT((p) != NULL)
#define ASSERT_EQ(a, b) ASSERT((a) == (b))
#define ASSERT_GE(a, b) ASSERT((a) >= (b))

static int passed = 0;
static int failed = 0;

static memento_atomic_ptr_t handoff_published = NULL;
static memento_atomic_ptr_t handoff_release = NULL;
static int handoff_active = 0;

static void memento_test_gspan_published(struct memento_span_s* span) {
    (void)span;
    if (!handoff_active) return;
    memento_atomic_ptr_store_relaxed(&handoff_published, &handoff_published);
    while (memento_atomic_ptr_load_relaxed(&handoff_release) == NULL) {
        memento_test_sleep_us(100);
    }
}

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

/* ============================================================================
 * Thread Test Helpers
 * ============================================================================ */

typedef struct {
    int thread_id;
    int iterations;
    size_t alloc_size;
    int* success;
} thread_args_t;

static MEMENTO_TEST_THREAD_RET thread_alloc_free(void* arg) {
    thread_args_t* args = (thread_args_t*)arg;
    memento_thread_heap_t* heap = memento_thread_heap_get();

    for (int i = 0; i < args->iterations; i++) {
        void* ptr = memento_thread_heap_alloc(heap, args->alloc_size);
        if (!ptr) {
            *args->success = 0;
            MEMENTO_TEST_THREAD_RETURN(0);
        }
        memset(ptr, args->thread_id, args->alloc_size);

        unsigned char* p = (unsigned char*)ptr;
        for (size_t j = 0; j < args->alloc_size; j++) {
            if (p[j] != (unsigned char)args->thread_id) {
                *args->success = 0;
                MEMENTO_TEST_THREAD_RETURN(0);
            }
        }

        memento_thread_heap_free(heap, ptr, args->alloc_size);
    }

    *args->success = 1;
    MEMENTO_TEST_THREAD_RETURN(0);
}

/* ============================================================================
 * Thread Safety Tests
 * ============================================================================ */

TEST(thread_basic) {
    #define NUM_THREADS 4
    #define ITERATIONS 1000

    memento_test_thread_t threads[NUM_THREADS];
    thread_args_t args[NUM_THREADS];
    int successes[NUM_THREADS];

    for (int i = 0; i < NUM_THREADS; i++) {
        args[i].thread_id = i;
        args[i].iterations = ITERATIONS;
        args[i].alloc_size = 256;
        args[i].success = &successes[i];
        successes[i] = 0;

        ASSERT(memento_test_thread_create(&threads[i], thread_alloc_free, &args[i]) == 0);
    }

    for (int i = 0; i < NUM_THREADS; i++) {
        memento_test_thread_join(threads[i], NULL);
        ASSERT(successes[i]);
    }

    #undef NUM_THREADS
    #undef ITERATIONS
}

TEST(thread_different_sizes) {
    #define NUM_THREADS 8

    memento_test_thread_t threads[NUM_THREADS];
    thread_args_t args[NUM_THREADS];
    int successes[NUM_THREADS];
    size_t sizes[NUM_THREADS] = {16, 32, 64, 128, 256, 512, 1024, 2048};

    for (int i = 0; i < NUM_THREADS; i++) {
        args[i].thread_id = i;
        args[i].iterations = 500;
        args[i].alloc_size = sizes[i];
        args[i].success = &successes[i];
        successes[i] = 0;

        ASSERT(memento_test_thread_create(&threads[i], thread_alloc_free, &args[i]) == 0);
    }

    for (int i = 0; i < NUM_THREADS; i++) {
        memento_test_thread_join(threads[i], NULL);
        ASSERT(successes[i]);
    }

    #undef NUM_THREADS
}

static MEMENTO_TEST_THREAD_RET thread_get_heap(void* arg) {
    (void)arg;
    (void)memento_thread_heap_get();
    MEMENTO_TEST_THREAD_RETURN(0);
}

TEST(thread_heaps_independent) {
    #define NUM_THREADS 4

    memento_test_thread_t threads[NUM_THREADS];

    for (int i = 0; i < NUM_THREADS; i++) {
        ASSERT(memento_test_thread_create(&threads[i], thread_get_heap, NULL) == 0);
    }

    for (int i = 0; i < NUM_THREADS; i++) {
        memento_test_thread_join(threads[i], NULL);
    }

    #undef NUM_THREADS
}

/* ============================================================================
 * Foreign Deallocation Tests
 * ============================================================================ */

TEST(foreign_free_basic) {
    memento_thread_heap_t* heap1 = memento_thread_heap_get();

    #define COUNT 100
    void* ptrs[COUNT];
    size_t sizes[COUNT];

    for (int i = 0; i < COUNT; i++) {
        sizes[i] = 256;
        ptrs[i] = memento_thread_heap_alloc(heap1, sizes[i]);
        ASSERT_NOT_NULL(ptrs[i]);
        memset(ptrs[i], 0xAB, sizes[i]);
    }

    for (int i = 0; i < COUNT; i++) {
        memento_thread_heap_free(heap1, ptrs[i], sizes[i]);
    }
    memento_thread_heap_flush(heap1);

    #undef COUNT
}

TEST(foreign_free_flush) {
    memento_thread_heap_t* heap = memento_thread_heap_get();
    memento_heap_stats_t stats_before, stats_after;

    memento_thread_heap_stats(heap, &stats_before);
    memento_thread_heap_flush(heap);
    memento_thread_heap_stats(heap, &stats_after);
    (void)stats_before;
    (void)stats_after;
}

typedef struct {
    void* ptr;
    size_t size;
} foreign_gift_t;

static MEMENTO_TEST_THREAD_RET thread_free_owned(void* arg) {
    foreign_gift_t* g = (foreign_gift_t*)arg;
    (void)memento_thread_heap_get();
    memento_thread_heap_free_owned(g->ptr, g->size);
    MEMENTO_TEST_THREAD_RETURN(0);
}

static int foreign_free_one(void* ptr, size_t size) {
    foreign_gift_t g;
    memento_test_thread_t t;
    g.ptr = ptr;
    g.size = size;
    if (memento_test_thread_create(&t, thread_free_owned, &g) != 0) {
        return -1;
    }
    return memento_test_thread_join(t, NULL);
}

TEST(foreign_free_owned_bytes_live) {
    memento_thread_heap_t* owner = memento_thread_heap_get();
    const size_t sz = 224;
    memento_heap_stats_t before, after_alloc, after_reuse, after_flush;
    void* p;
    void* q;

    memento_thread_heap_flush(owner);
    memento_thread_heap_stats(owner, &before);

    p = memento_thread_heap_alloc(owner, sz);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(memento_thread_heap_of(p, sz), owner);

    /* Dump tcache so the next alloc misses and drains the page. */
    memento_thread_heap_flush(owner);
    memento_thread_heap_stats(owner, &after_alloc);
#if MEMENTO_STATS
    ASSERT_EQ(after_alloc.bytes_live, before.bytes_live + sz);
#endif

    ASSERT_EQ(foreign_free_one(p, sz), 0);

    q = memento_thread_heap_alloc(owner, sz);
    ASSERT_NOT_NULL(q);
    memento_thread_heap_stats(owner, &after_reuse);
#if MEMENTO_STATS
    /* One live block: the foreign free was subtracted on drain, then this
     * alloc added the class size back. No 224-byte drift. */
    ASSERT_EQ(after_reuse.bytes_live, after_alloc.bytes_live);
    ASSERT_GE(after_reuse.foreign_free_count, before.foreign_free_count + 1);
#endif

    memento_thread_heap_free_owned(q, sz);
    memento_thread_heap_flush(owner);
    memento_thread_heap_stats(owner, &after_flush);
#if MEMENTO_STATS
    ASSERT_EQ(after_flush.bytes_live, before.bytes_live);
#endif
}

TEST(foreign_free_owned_batch_and_large) {
    memento_thread_heap_t* owner = memento_thread_heap_get();
    const size_t small = 224;
    const size_t large = 100 * 1024;
    const int n = 32;
    void* ptrs[32];
    void* big;
    int i;
    memento_heap_stats_t before, after;

    memento_thread_heap_flush(owner);
    memento_thread_heap_stats(owner, &before);

    for (i = 0; i < n; i++) {
        ptrs[i] = memento_thread_heap_alloc(owner, small);
        ASSERT_NOT_NULL(ptrs[i]);
    }
    big = memento_thread_heap_alloc(owner, large);
    ASSERT_NOT_NULL(big);
    ASSERT_EQ(memento_thread_heap_of(big, large), owner);

    for (i = 0; i < n; i++) {
        ASSERT_EQ(foreign_free_one(ptrs[i], small), 0);
    }
    ASSERT_EQ(foreign_free_one(big, large), 0);

    memento_thread_heap_flush(owner);
    memento_thread_heap_stats(owner, &after);
#if MEMENTO_STATS
    ASSERT_EQ(after.bytes_live, before.bytes_live);
    ASSERT_GE(after.foreign_free_count, before.foreign_free_count + (size_t)n + 1);
#endif
}

TEST(foreign_free_no_double_handout) {
    /* Foreign drain sets the bit and links. Refill pop used to leave the
     * bit set, so a later bitmap refill handed the live block out twice. */
    memento_thread_heap_t* owner = memento_thread_heap_get();
    size_t sz = memento_size_class_to_size(0);
    enum { N = 4096 };
    void* live[4096];
    int n = 0, i, j, gifted = 0;
    memento_page_t* first_page;

    memento_thread_heap_flush(owner);
    live[n++] = memento_thread_heap_alloc(owner, sz);
    ASSERT_NOT_NULL(live[0]);
    first_page = memento_page_of(live[0]);

    while (n < N) {
        live[n] = memento_thread_heap_alloc(owner, sz);
        ASSERT_NOT_NULL(live[n]);
        n++;
        if (memento_page_of(live[n - 1]) != first_page) break;
    }
    for (i = 0; i < 64 && n < N; i++) {
        live[n] = memento_thread_heap_alloc(owner, sz);
        ASSERT_NOT_NULL(live[n]);
        n++;
    }

    for (i = 0; i < n && gifted < 8; ) {
        if (memento_page_of(live[i]) == first_page) {
            ASSERT_EQ(foreign_free_one(live[i], sz), 0);
            live[i] = live[--n];
            gifted++;
        } else {
            i++;
        }
    }
    ASSERT(gifted > 0);

    while (n < N) {
        void* p = memento_thread_heap_alloc(owner, sz);
        ASSERT_NOT_NULL(p);
        for (j = 0; j < n; j++) {
            ASSERT(p != live[j]);
        }
        live[n++] = p;
    }

    for (i = 0; i < n; i++) {
        memento_thread_heap_free(owner, live[i], sz);
    }
}

/* ============================================================================
 * Concurrent Allocator Tests
 * ============================================================================ */

typedef struct {
    int thread_id;
    int iterations;
} pool_thread_args_t;

static MEMENTO_TEST_THREAD_RET thread_pool_ops(void* arg) {
    pool_thread_args_t* args = (pool_thread_args_t*)arg;
    memento_thread_heap_t* heap = memento_thread_heap_get();

    memento_pool_t* pool = memento_pool_create(64, 100, heap);
    if (!pool) {
        MEMENTO_TEST_THREAD_RETURN(1);
    }

    for (int i = 0; i < args->iterations; i++) {
        void* ptr = memento_pool_alloc(pool);
        if (!ptr) {
            memento_pool_destroy(pool);
            MEMENTO_TEST_THREAD_RETURN(1);
        }

        memset(ptr, args->thread_id, 64);

        if (i % 10 == 0) {
            memento_test_sleep_us(1);
        }

        memento_pool_free(pool, ptr);
    }

    memento_pool_destroy(pool);
    MEMENTO_TEST_THREAD_RETURN(0);
}

TEST(pool_concurrent) {
    #define NUM_THREADS 4

    memento_test_thread_t threads[NUM_THREADS];
    pool_thread_args_t args[NUM_THREADS];

    for (int i = 0; i < NUM_THREADS; i++) {
        args[i].thread_id = i;
        args[i].iterations = 100;
        ASSERT(memento_test_thread_create(&threads[i], thread_pool_ops, &args[i]) == 0);
    }

    int failures = 0;
    for (int i = 0; i < NUM_THREADS; i++) {
        void* result = NULL;
        memento_test_thread_join(threads[i], &result);
        if (result != (void*)0) failures++;
    }

    ASSERT_EQ(failures, 0);

    #undef NUM_THREADS
}

static MEMENTO_TEST_THREAD_RET thread_arena_ops(void* arg) {
    pool_thread_args_t* args = (pool_thread_args_t*)arg;
    memento_thread_heap_t* heap = memento_thread_heap_get();

    memento_arena_t* arena = memento_arena_create(4096, heap);
    if (!arena) {
        MEMENTO_TEST_THREAD_RETURN(1);
    }

    for (int i = 0; i < args->iterations; i++) {
        void* ptr = memento_arena_alloc(arena, 256, 8);
        if (!ptr) {
            memento_arena_reset(arena);
            ptr = memento_arena_alloc(arena, 256, 8);
            if (!ptr) {
                memento_arena_destroy(arena);
                MEMENTO_TEST_THREAD_RETURN(1);
            }
        }
        memset(ptr, args->thread_id, 256);
    }

    memento_arena_destroy(arena);
    MEMENTO_TEST_THREAD_RETURN(0);
}

TEST(arena_concurrent) {
    #define NUM_THREADS 4

    memento_test_thread_t threads[NUM_THREADS];
    pool_thread_args_t args[NUM_THREADS];

    for (int i = 0; i < NUM_THREADS; i++) {
        args[i].thread_id = i;
        args[i].iterations = 100;
        ASSERT(memento_test_thread_create(&threads[i], thread_arena_ops, &args[i]) == 0);
    }

    int failures = 0;
    for (int i = 0; i < NUM_THREADS; i++) {
        void* result = NULL;
        memento_test_thread_join(threads[i], &result);
        if (result != (void*)0) failures++;
    }

    ASSERT_EQ(failures, 0);

    #undef NUM_THREADS
}

/* ============================================================================
 * Stress Tests
 * ============================================================================ */

typedef struct {
    int thread_id;
    int duration_ms;
    int* ops_count;
    int* success;
} stress_args_t;

static MEMENTO_TEST_THREAD_RET thread_stress(void* arg) {
    stress_args_t* args = (stress_args_t*)arg;
    memento_thread_heap_t* heap = memento_thread_heap_get();

    /* Keep a small working set so free patterns exercise the cache without
     * leaking under ASan. */
    enum { LIVE = 32 };
    void* live[LIVE];
    size_t live_sz[LIVE];
    int live_n = 0;

    int ops = 0;
    time_t start = time(NULL);

    while ((time(NULL) - start) * 1000 < args->duration_ms) {
        size_t size = 16 + (size_t)(rand() % 4096);

        void* ptr = memento_thread_heap_alloc(heap, size);
        if (!ptr) {
            *args->success = 0;
            for (int i = 0; i < live_n; i++) {
                memento_thread_heap_free(heap, live[i], live_sz[i]);
            }
            MEMENTO_TEST_THREAD_RETURN(0);
        }

        memset(ptr, args->thread_id, size);

        if (live_n < LIVE && (rand() % 3) != 0) {
            live[live_n] = ptr;
            live_sz[live_n] = size;
            live_n++;
        } else if (live_n > 0 && (rand() % 2) == 0) {
            int idx = rand() % live_n;
            memento_thread_heap_free(heap, live[idx], live_sz[idx]);
            live[idx] = live[live_n - 1];
            live_sz[idx] = live_sz[live_n - 1];
            live_n--;
            memento_thread_heap_free(heap, ptr, size);
        } else {
            memento_thread_heap_free(heap, ptr, size);
        }

        ops++;
    }

    for (int i = 0; i < live_n; i++) {
        memento_thread_heap_free(heap, live[i], live_sz[i]);
    }

    *args->ops_count = ops;
    *args->success = 1;
    MEMENTO_TEST_THREAD_RETURN(0);
}

TEST(stress_threads) {
    #define NUM_THREADS 8
    #define DURATION_MS 100

    memento_test_thread_t threads[NUM_THREADS];
    stress_args_t args[NUM_THREADS];
    int ops_counts[NUM_THREADS];
    int successes[NUM_THREADS];

    srand((unsigned)time(NULL));

    for (int i = 0; i < NUM_THREADS; i++) {
        args[i].thread_id = i;
        args[i].duration_ms = DURATION_MS;
        args[i].ops_count = &ops_counts[i];
        args[i].success = &successes[i];
        successes[i] = 0;

        ASSERT(memento_test_thread_create(&threads[i], thread_stress, &args[i]) == 0);
    }

    int total_ops = 0;
    for (int i = 0; i < NUM_THREADS; i++) {
        memento_test_thread_join(threads[i], NULL);
        ASSERT(successes[i]);
        total_ops += ops_counts[i];
    }

    printf("(%d ops) ", total_ops);

    #undef NUM_THREADS
    #undef DURATION_MS
}

typedef struct {
    memento_thread_heap_t* heap;
    memento_span_t* span;
} handoff_args_t;

static MEMENTO_TEST_THREAD_RET thread_publish_span(void* arg) {
    handoff_args_t* args = (handoff_args_t*)arg;
    memento_span_reclaim(args->heap, args->span, (size_t)args->span->sc);
    MEMENTO_TEST_THREAD_RETURN(0);
}

TEST(global_span_concurrent_handoff) {
    memento_thread_heap_t old_heap = {0};
    memento_thread_heap_t new_heap = {0};
    memento_test_thread_t thread;
    handoff_args_t args;
    memento_span_t* adopted;
    void* blocks[2] = {NULL, NULL};
    size_t block_size = memento_size_class_to_size(0);

    memento_atomic_ptr_store_relaxed(&handoff_published, NULL);
    memento_atomic_ptr_store_relaxed(&handoff_release, NULL);
    memento_malloc_trim();
    for (unsigned i = 0; i < MEMENTO_SPAN_CACHE_MAX; i++) {
        ASSERT_NOT_NULL(test_span_attach(&old_heap, -1, 1));
    }
    args.heap = &old_heap;
    args.span = test_span_attach(&old_heap, 0, 0);
    ASSERT_NOT_NULL(args.span);

    handoff_active = 1;
    {
        int rc = memento_test_thread_create(&thread, thread_publish_span, &args);
        if (rc != 0) handoff_active = 0;
        ASSERT(rc == 0);
    }
    int signaled = 0;
    for (unsigned i = 0; i < 100000; i++) {
        if (memento_atomic_ptr_load_relaxed(&handoff_published) != NULL) {
            signaled = 1;
            break;
        }
        memento_test_sleep_us(100);
    }
    if (!signaled) {
        memento_atomic_ptr_store_relaxed(&handoff_release, &handoff_release);
        memento_test_thread_join(thread, NULL);
        handoff_active = 0;
        ASSERT(signaled);
    }

    adopted = memento_span_for_class(&new_heap, 0);
    for (unsigned i = 0; i < 2; i++) {
        blocks[i] = memento_thread_heap_alloc(&new_heap, block_size);
        if (blocks[i]) memset(blocks[i], 0x11 * (i + 1), block_size);
    }
    memento_atomic_ptr_store_relaxed(&handoff_release, &handoff_release);
    memento_test_thread_join(thread, NULL);
    handoff_active = 0;

    ASSERT(adopted == args.span);
    ASSERT(adopted->owner == &new_heap);
    ASSERT(new_heap.span_list == adopted);
    ASSERT(old_heap.span_list != adopted);
    ASSERT(memento_gspan_head != adopted);
    for (unsigned i = 0; i < 2; i++) {
        ASSERT_NOT_NULL(blocks[i]);
        ASSERT(memento_span_of(blocks[i]) == adopted);
        ASSERT(((unsigned char*)blocks[i])[0] == 0x11 * (i + 1));
        ASSERT(((unsigned char*)blocks[i])[block_size - 1] == 0x11 * (i + 1));
        memento_thread_heap_free(&new_heap, blocks[i], block_size);
    }
    memento_thread_heap_flush(&new_heap);
    blocks[0] = memento_thread_heap_alloc(&new_heap, block_size);
    ASSERT_NOT_NULL(blocks[0]);
    memento_thread_heap_free(&new_heap, blocks[0], block_size);
    memento_thread_heap_flush(&new_heap);

    memento_heap_release_caches(&new_heap);
    memento_heap_release_caches(&old_heap);
    memento_malloc_trim();
}

/* ============================================================================
 * Main
 * ============================================================================ */

int main(void) {
#if defined(_WIN32) && defined(_MSC_VER)
    SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_DEFERRED_LOADS);
    (void)SymInitialize(GetCurrentProcess(), NULL, TRUE);
    SetUnhandledExceptionFilter(report_crash);
#endif
    printf("=== Memento Thread Safety Test Suite ===\n\n");

    if (!memento_init()) {
        printf("Failed to initialize Memento\n");
        return 1;
    }

    printf("Thread Tests:\n");
    RUN_TEST(thread_basic);
    RUN_TEST(thread_different_sizes);
    RUN_TEST(thread_heaps_independent);

    printf("\nForeign Deallocation Tests:\n");
    RUN_TEST(foreign_free_basic);
    RUN_TEST(foreign_free_flush);
    RUN_TEST(foreign_free_owned_bytes_live);
    RUN_TEST(foreign_free_owned_batch_and_large);
    RUN_TEST(foreign_free_no_double_handout);

    printf("\nConcurrent Allocator Tests:\n");
    RUN_TEST(pool_concurrent);
    RUN_TEST(arena_concurrent);
    RUN_TEST(global_span_concurrent_handoff);

    printf("\nStress Tests:\n");
    RUN_TEST(stress_threads);

    memento_shutdown();

    printf("\n=== Results ===\n");
    printf("  Passed: %d\n", passed);
    printf("  Failed: %d\n", failed);

    if (failed == 0) {
        printf("\nAll tests passed!\n");
        return 0;
    } else {
        printf("\nSome tests failed!\n");
        return 1;
    }
}
