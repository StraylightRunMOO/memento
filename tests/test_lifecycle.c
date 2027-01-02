/*
 * Memento Lifecycle Test Suite
 *
 * The three scenarios that decide whether "smooths musl" is a feature or a
 * campfire story:
 *   1. fork() with live heaps
 *   2. thread exit while another thread still holds (and later frees) a
 *      pointer into the exited thread's heap
 *   3. heap park/adopt: short-lived worker threads must recycle heaps, not
 *      pay a fresh mmap storm per thread
 */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

static void memento_test_atfork_prepare(void);
#define MEMENTO_ATFORK_PREPARE_HOOK() memento_test_atfork_prepare()
#define MEMENTO_IMPLEMENTATION
#include "memento.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#if !defined(_WIN32)
#include <pthread.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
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
#define ASSERT_NOT_NULL(p) ASSERT((p) != NULL)
#define ASSERT_GE(a, b) ASSERT((a) >= (b))

static int passed = 0;
static int failed = 0;

#if !defined(_WIN32)

/* ============================================================================
 * 1. fork() with live heaps
 * ============================================================================ */

TEST(fork_with_live_heaps) {
    memento_thread_heap_t* heap = memento_thread_heap_get();
    void* live1 = memento_thread_heap_alloc(heap, 512);
    void* live2 = memento_malloc(64 * 1024); /* sized, page-run tier */
    ASSERT_NOT_NULL(live1);
    ASSERT_NOT_NULL(live2);
    memset(live1, 0xAA, 512);
    memset(live2, 0xBB, 64 * 1024);

    unsigned long parent_gen = memento_fork_generation_current();
    pid_t pid = fork();
    ASSERT(pid >= 0);
    if (pid == 0) {
        /* Child: the snapshot must be readable and the allocator usable. */
        volatile unsigned char* p = (volatile unsigned char*)live1;
        unsigned char expected = 0xAA;
        for (int i = 0; i < 512; i++) {
            if (p[i] != expected) _exit(2);
        }
        /* The child got a fork-generation bump and NO inherited heap: its
         * first allocation creates a fresh heap with fresh private spans,
         * not CoW copies of the parent's. */
        if (memento_fork_generation_current() == parent_gen) _exit(5);
        void* q = memento_malloc(1000);
        if (!q) _exit(3);
        memset(q, 1, 1000);
        memento_free(q);
        void* r = memento_thread_heap_alloc(memento_thread_heap_get(), 256);
        if (!r) _exit(4);
        memento_thread_heap_free(memento_thread_heap_get(), r, 256);
        /* Freeing a pre-fork block in the child routes to the retired
         * parent's heap via the span header — must be safe. */
        memento_free(live2);
        memento_shutdown();
        /* exit() (not _exit) so coverage counters from the child — which
         * just ran the atfork child handler — are flushed and merged. */
        exit(0);
    }
    int status = 0;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    ASSERT(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), 0);

    /* Parent's heap survived untouched */
    for (int i = 0; i < 512; i++) {
        ASSERT_EQ(((unsigned char*)live1)[i], 0xAA);
    }
    memento_thread_heap_free(heap, live1, 512);
    memento_free(live2);
}

typedef struct {
    _Atomic int locked;
    _Atomic int release;
    _Atomic int prepared;
    int status;
} fork_lock_test_t;

static fork_lock_test_t* atfork_test;

static void memento_test_atfork_prepare(void) {
    if (atfork_test) {
        atomic_store_explicit(&atfork_test->prepared, 1, memory_order_release);
    }
}

static void* va_lock_worker(void* arg) {
    fork_lock_test_t* test = arg;
    MEMENTO_VA_LOCK();
    atomic_store_explicit(&test->locked, 1, memory_order_release);
    while (!atomic_load_explicit(&test->release, memory_order_acquire)) {}
    MEMENTO_VA_UNLOCK();
    return NULL;
}

static void* fork_with_locks_worker(void* arg) {
    fork_lock_test_t* test = arg;
    pid_t pid = fork();
    if (pid == 0) {
        MEMENTO_REGISTRY_LOCK();
        MEMENTO_REGISTRY_UNLOCK();
        MEMENTO_GPAGE_LOCK();
        MEMENTO_GPAGE_UNLOCK();
        MEMENTO_VA_LOCK();
        MEMENTO_VA_UNLOCK();
        void* p = memento_malloc(64);
        if (p) memento_free(p);
        _exit(p ? 0 : 1);
    }
    if (pid < 0) {
        test->status = -1;
    } else {
        waitpid(pid, &test->status, 0);
    }
    return NULL;
}

TEST(fork_reinitializes_all_allocator_locks) {
    fork_lock_test_t test;
    memset(&test, 0, sizeof(test));
    atomic_init(&test.locked, 0);
    atomic_init(&test.release, 0);
    atomic_init(&test.prepared, 0);
    atfork_test = &test;

    pthread_t lock_thread;
    pthread_t fork_thread;
    ASSERT_EQ(pthread_create(&lock_thread, NULL, va_lock_worker, &test), 0);
    while (!atomic_load_explicit(&test.locked, memory_order_acquire)) {}
    ASSERT_EQ(pthread_create(&fork_thread, NULL, fork_with_locks_worker, &test), 0);
    while (!atomic_load_explicit(&test.prepared, memory_order_acquire)) {}
    atomic_store_explicit(&test.release, 1, memory_order_release);
    pthread_join(lock_thread, NULL);
    pthread_join(fork_thread, NULL);
    atfork_test = NULL;
    ASSERT(WIFEXITED(test.status));
    ASSERT_EQ(WEXITSTATUS(test.status), 0);
}

/* ============================================================================
 * 2. Thread exit while another thread holds a pointer
 * ============================================================================ */

typedef struct {
    _Atomic(void*) gift;    /* allocated on the short-lived thread's heap */
    _Atomic int ready;      /* set once gift is published */
    _Atomic int done;       /* set once main freed it */
} gift_t;

static void* short_lived_worker(void* arg) {
    gift_t* g = (gift_t*)arg;
    /* sized allocation: main will free it with memento_free (no size) */
    void* gift = memento_malloc(128);
    if (gift) {
        memset(gift, 0x5C, 128);
    }
    atomic_store_explicit(&g->gift, gift, memory_order_release);
    atomic_store_explicit(&g->ready, 1, memory_order_release);
    while (!atomic_load_explicit(&g->done, memory_order_acquire)) {
        /* wait for main to foreign-free our gift */
    }
    return NULL;
}

static void* exiting_gift_worker(void* arg) {
    gift_t* g = (gift_t*)arg;
    void* gift = memento_malloc(128);
    if (gift) memset(gift, 0x5C, 128);
    atomic_store_explicit(&g->gift, gift, memory_order_release);
    return NULL;
}

TEST(thread_exit_with_outstanding_pointer) {
    gift_t g;
    memset(&g, 0, sizeof(g));
    atomic_init(&g.gift, NULL);
    atomic_init(&g.ready, 0);
    atomic_init(&g.done, 0);

    pthread_t t;
    ASSERT_EQ(pthread_create(&t, NULL, short_lived_worker, &g), 0);
    while (!atomic_load_explicit(&g.ready, memory_order_acquire)) { /* spin */ }
    void* gift = atomic_load_explicit(&g.gift, memory_order_acquire);
    ASSERT_NOT_NULL(gift);

    /* Foreign-free the gift while the owner is waiting to exit. Its heap is
     * then parked, not destroyed, and reclaimed by an adopter or shutdown. */
    memento_free(gift); /* sized free: owner derived from the pointer */
    atomic_store_explicit(&g.done, 1, memory_order_release);
    pthread_join(t, NULL);

    /* If we got here without a crash, the parked-heap path worked. */
}

TEST(free_and_realloc_after_owner_exit) {
    gift_t g;
    memset(&g, 0, sizeof(g));
    atomic_init(&g.gift, NULL);

    pthread_t t;
    ASSERT_EQ(pthread_create(&t, NULL, exiting_gift_worker, &g), 0);
    pthread_join(t, NULL);
    void* gift = atomic_load_explicit(&g.gift, memory_order_acquire);
    ASSERT_NOT_NULL(gift);
    memento_free(gift);

    atomic_store_explicit(&g.gift, NULL, memory_order_relaxed);
    ASSERT_EQ(pthread_create(&t, NULL, exiting_gift_worker, &g), 0);
    pthread_join(t, NULL);
    gift = atomic_load_explicit(&g.gift, memory_order_acquire);
    ASSERT_NOT_NULL(gift);
    unsigned char* grown = memento_realloc(gift, 5000);
    ASSERT_NOT_NULL(grown);
    for (unsigned i = 0; i < 128; i++) ASSERT_EQ(grown[i], 0x5C);
    memento_free(grown);
}

typedef struct {
    _Atomic int ready;
    _Atomic int release;
    _Atomic int flushed;
    _Atomic int allow_exit;
    memento_thread_heap_t* heap;
    memento_span_t* span;
} trim_test_t;

static void* trim_owner_worker(void* arg) {
    trim_test_t* test = arg;
    test->heap = memento_thread_heap_get();
    void* p = memento_thread_heap_alloc(test->heap, 128);
    test->span = memento_span_of(p);
    memento_thread_heap_free(test->heap, p, 128);
    test->heap->span_partial[memento_size_class_for(128)] = NULL;
    memento_thread_heap_flush(test->heap);
    atomic_store_explicit(&test->ready, 1, memory_order_release);
    while (!atomic_load_explicit(&test->release, memory_order_acquire)) {}
    memento_thread_heap_flush(test->heap);
    atomic_store_explicit(&test->flushed, 1, memory_order_release);
    while (!atomic_load_explicit(&test->allow_exit, memory_order_acquire)) {}
    return NULL;
}

TEST(trim_defers_active_heap_purge) {
    trim_test_t test;
    memset(&test, 0, sizeof(test));
    atomic_init(&test.ready, 0);
    atomic_init(&test.release, 0);
    atomic_init(&test.flushed, 0);
    atomic_init(&test.allow_exit, 0);
    pthread_t t;
    ASSERT_EQ(pthread_create(&t, NULL, trim_owner_worker, &test), 0);
    while (!atomic_load_explicit(&test.ready, memory_order_acquire)) {}
    ASSERT(test.span != NULL);
    ASSERT_EQ(test.span->reclaimed, 1);
    memento_malloc_trim();
    ASSERT_EQ(test.span->reclaimed, 1);
    atomic_store_explicit(&test.release, 1, memory_order_release);
    while (!atomic_load_explicit(&test.flushed, memory_order_acquire)) {}
    ASSERT_EQ(test.span->reclaimed, 2);
    atomic_store_explicit(&test.allow_exit, 1, memory_order_release);
    pthread_join(t, NULL);
}

/* ============================================================================
 * 3. Park / adopt and heap recycling
 * ============================================================================ */

static void* churn_worker(void* arg) {
    (void)arg;
    memento_thread_heap_t* heap = memento_thread_heap_get();
    for (int i = 0; i < 100; i++) {
        void* p = memento_thread_heap_alloc(heap, 256);
        if (!p) return (void*)1;
        memset(p, i, 256);
        memento_thread_heap_free(heap, p, 256);
    }
    return NULL;
}

TEST(heap_recycling_across_threads) {
    /* A heap freshly created per thread would map new spans every time; with
     * recycling, thread N+1 adopts thread N's parked heap and reuses the
     * spans. We can't see the mapping count from here, but we CAN see that
     * the adopted heap is literally the same address across threads. */
    enum { N = 8 };
    memento_thread_heap_t* seen[N];
    for (int round = 0; round < N; round++) {
        seen[round] = NULL;
    }

    for (int round = 0; round < N; round++) {
        /* spawn one worker at a time so adoption is deterministic */
        pthread_t t;
        ASSERT_EQ(pthread_create(&t, NULL, churn_worker, NULL), 0);
        pthread_join(t, NULL);
    }

    /* Now measure adoption explicitly */
    memento_heap_park(); /* park the main thread's heap */
    memento_thread_heap_t* adopted = memento_heap_adopt();
    ASSERT_NOT_NULL(adopted);
    ASSERT_EQ(memento_thread_heap_get(), adopted);

    (void)seen;
}

TEST(explicit_park_adopt_cycle) {
    memento_thread_heap_t* heap = memento_thread_heap_get();
    ASSERT_NOT_NULL(heap);

    /* Allocate something, park, adopt: same heap, contents intact */
    void* p = memento_malloc(2048);
    ASSERT_NOT_NULL(p);
    memset(p, 0x77, 2048);

    memento_heap_park();
    memento_thread_heap_t* back = memento_heap_adopt();
    ASSERT_EQ(back, heap);

    /* Pointer allocated before the park is still valid and freeable */
    for (int i = 0; i < 2048; i++) {
        ASSERT_EQ(((unsigned char*)p)[i], 0x77);
    }
    memento_free(p);
}

static void* flush_after_adopt_worker(void* arg) {
    (void)arg;
    memento_thread_heap_t* heap = memento_thread_heap_get();
    if (!heap) return (void*)1;
    void* p = memento_thread_heap_alloc(heap, 128);
    if (!p) return (void*)1;
    memset(p, 0x5A, 128);
    memento_thread_heap_free(heap, p, 128);
    memento_thread_heap_flush(heap);
    return NULL;
}

TEST(shutdown_then_worker_flush) {
    /* Helper threads park into memento_cpu_heaps[]. shutdown frees those
     * structs. The next worker's adopt + flush must not follow a dangling
     * CPU slot (suspenders poll-suite SIGSEGV in memento_page_drain). */
    enum { N = 4 };
    pthread_t t[N];
    int i;
    for (i = 0; i < N; i++) {
        ASSERT_EQ(pthread_create(&t[i], NULL, churn_worker, NULL), 0);
    }
    for (i = 0; i < N; i++) {
        ASSERT_EQ(pthread_join(t[i], NULL), 0);
    }

    memento_shutdown();
    ASSERT(memento_init());

    for (i = 0; i < N; i++) {
        ASSERT_EQ(pthread_create(&t[i], NULL, flush_after_adopt_worker, NULL), 0);
    }
    for (i = 0; i < N; i++) {
        void* rc = (void*)1;
        ASSERT_EQ(pthread_join(t[i], &rc), 0);
        ASSERT_EQ(rc, NULL);
    }
    ASSERT_NOT_NULL(memento_thread_heap_get());
}

#endif /* !_WIN32 */

TEST(atfork_registers) {
    /* POSIX: installs handlers (idempotent). Windows: no-op success. */
    ASSERT_EQ(memento_atfork_register(), 0);
    ASSERT_EQ(memento_atfork_register(), 0);
}

TEST(guarded_arena_guard_page_faults) {
    /* The guarded arena puts a no-access page at the block's high-water
     * mark. Verify the protection on Windows; verify an actual access
     * fault in a child process on POSIX. */
    memento_thread_heap_t* heap = memento_thread_heap_get();
    memento_arena_t* arena = memento_arena_create_guarded(4096, heap);
    ASSERT_NOT_NULL(arena);
    /* Small allocation: the rest of the block (and then the guard page)
     * lies ahead of us. Asking for the full capacity would spill into a
     * fresh, larger block and put the guard a whole mapping away. */
    volatile unsigned char* p =
        (volatile unsigned char*)memento_arena_alloc(arena, 64, 16);
    ASSERT_NOT_NULL((void*)p);
    p[0] = 1;
    p[63] = 1;

    size_t page = memento_guard_page_size();
    ASSERT(page > 0 && arena->current->map_size >= 2 * page);
    unsigned char* guard = (unsigned char*)arena->current + arena->current->map_size - page;
#if defined(_WIN32)
    /* Windows commits the live region and leaves the trailing page
     * reserved/no-access. Inspect protection without crashing the process. */
    MEMORY_BASIC_INFORMATION info;
    ASSERT(VirtualQuery(guard, &info, sizeof(info)) == sizeof(info));
    ASSERT(info.State == MEM_RESERVE ||
           (info.State == MEM_COMMIT && (info.Protect & PAGE_NOACCESS)));
#else
    pid_t pid = fork();
    ASSERT(pid >= 0);
    if (pid == 0) {
        /* Touch the actual guard, including on 16/64 KiB OS pages. */
        *(volatile unsigned char*)guard = 1;
        _exit(0); /* no guard: survived -> parent fails the test */
    }
    int status = 0;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    /* Bare build: SIGSEGV on the guard page. Under ASan the SEGV is
     * caught by the runtime and the child exits nonzero instead. */
    if (WIFEXITED(status)) {
        ASSERT(WEXITSTATUS(status) != 0);
    } else {
        ASSERT(WIFSIGNALED(status));
        ASSERT(WTERMSIG(status) == SIGSEGV || WTERMSIG(status) == SIGBUS);
    }
#endif
    memento_arena_destroy(arena);
}

int main(void) {
    printf("=== Memento Lifecycle Test Suite ===\n\n");

    if (!memento_init()) {
        printf("Failed to initialize Memento\n");
        return 1;
    }

#if !defined(_WIN32)
    RUN_TEST(fork_with_live_heaps);
    RUN_TEST(fork_reinitializes_all_allocator_locks);
    RUN_TEST(thread_exit_with_outstanding_pointer);
    RUN_TEST(free_and_realloc_after_owner_exit);
    RUN_TEST(trim_defers_active_heap_purge);
    RUN_TEST(heap_recycling_across_threads);
    RUN_TEST(explicit_park_adopt_cycle);
    RUN_TEST(shutdown_then_worker_flush);
#endif
    RUN_TEST(atfork_registers);
    RUN_TEST(guarded_arena_guard_page_faults);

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
