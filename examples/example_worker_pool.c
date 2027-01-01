/*
 * Worker pool with park/adopt: thread heaps as a renewable resource.
 *
 * Every thread gets its own heap (no locks, no atomics on the hot path).
 * When a worker is done it PARKS its heap instead of destroying it; the
 * next worker ADOPTS a parked heap — warm caches, warm spans, no fresh
 * mmap storm. On a NUMA box, adopt prefers a heap from the caller's own
 * node when one is parked.
 *
 * Build: cc -O2 -I../include example_worker_pool.c -o worker_pool -lpthread
 */

#define MEMENTO_IMPLEMENTATION
#include "memento.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <process.h>
#else
#include <pthread.h>
#endif

#define WORK_ITEMS 20000

static int worker_body(void* arg) {
    int id = *(int*)arg;

    /* Take a parked heap if one is waiting, else create a fresh one. */
    memento_thread_heap_t* heap = memento_heap_adopt();
    int reused = (heap != NULL);
    if (!heap) heap = memento_thread_heap_get();
    if (!heap) return 1;

    /* Do some bursty work: allocate a batch, chew on it, free it. */
    for (int round = 0; round < 4; round++) {
        /* Exact-mode frees need the true size, so each batch picks one
         * size and sticks to it — the classic batch pattern. */
        size_t n = 32u + ((unsigned)id * 37u + (unsigned)round * 53u) % 224u;
        char* batch[WORK_ITEMS / 4];
        for (int i = 0; i < WORK_ITEMS / 4; i++) {
            batch[i] = (char*)memento_thread_heap_alloc(heap, n);
            if (!batch[i]) {
                while (i > 0) memento_thread_heap_free(heap, batch[--i], n);
                memento_heap_park();
                return 1;
            }
            memset(batch[i], id, n);
        }
        for (int i = 0; i < WORK_ITEMS / 4; i++) {
            memento_thread_heap_free(heap, batch[i], n);
        }
    }

    memento_heap_stats_t st;
    memento_thread_heap_stats(heap, &st);
    printf("worker %d: %s heap, %zu allocs, peak %zu KiB, spans %zu\n",
           id, reused ? "adopted" : "fresh",
           st.alloc_count, st.bytes_peak / 1024, st.span_count);

    /* Park, don't destroy: the heap keeps its spans warm for the next worker. */
    memento_heap_park();
    return 0;
}

#ifdef _WIN32
typedef HANDLE worker_thread_t;
static unsigned __stdcall worker(void* arg) {
    return (unsigned)worker_body(arg);
}

static int start_worker(worker_thread_t* thread, int* id) {
    uintptr_t handle = _beginthreadex(NULL, 0, worker, id, 0, NULL);
    *thread = (HANDLE)handle;
    return handle == 0;
}

static int join_worker(worker_thread_t thread) {
    DWORD result = 1;
    /* A failed wait does not prove that the worker stopped; avoid
     * shutting the allocator down while it might still be running. */
    if (WaitForSingleObject(thread, INFINITE) != WAIT_OBJECT_0) exit(EXIT_FAILURE);
    if (!GetExitCodeThread(thread, &result)) result = 1;
    CloseHandle(thread);
    return result != 0;
}
#else
typedef pthread_t worker_thread_t;
static void* worker(void* arg) {
    return (void*)(uintptr_t)worker_body(arg);
}

static int start_worker(worker_thread_t* thread, int* id) {
    return pthread_create(thread, NULL, worker, id) != 0;
}

static int join_worker(worker_thread_t thread) {
    void* result = NULL;
    if (pthread_join(thread, &result) != 0) exit(EXIT_FAILURE);
    return result != NULL;
}
#endif

int main(void) {
    if (!memento_init()) return EXIT_FAILURE;
    int failed = 0;

    /* Two waves of workers — the second wave inherits the first's heaps. */
    worker_thread_t threads[3];
    int ids[3] = {0, 1, 2};
    for (int wave = 0; wave < 2; wave++) {
        printf("-- wave %d --\n", wave + 1);
        int started = 0;
        for (; started < 3; started++) {
            if (start_worker(&threads[started], &ids[started])) {
                failed = 1;
                break;
            }
        }
        for (int i = 0; i < started; i++) {
            if (join_worker(threads[i])) failed = 1;
        }
        if (failed) break;
    }

    memento_shutdown();
    return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
