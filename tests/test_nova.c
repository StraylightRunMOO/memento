/* Span reservation independence when the process VA pool is unavailable.
 * Individual span retirement must not release a sibling's mapping. */
#define MEMENTO_VA_RESERVE 0
#define MEMENTO_SPAN_PREFETCH 3u
#define MEMENTO_IMPLEMENTATION
#include "memento.h"

int main(void) {
    if (!memento_init()) return 1;
    memento_thread_heap_t* heap = memento_thread_heap_get();
    if (!heap) return 2;
    unsigned char* a = memento_thread_heap_alloc(heap, 64);
    unsigned char* b = memento_thread_heap_alloc(heap, 128);
    unsigned char* c = memento_thread_heap_alloc(heap, 256);
    if (!a || !b || !c) return 3;
#if MEMENTO_PLATFORM_WINDOWS
    /* Outside the VA pool, each span must be a separate reservation. */
    MEMORY_BASIC_INFORMATION ai, bi, ci;
    if (!VirtualQuery(a, &ai, sizeof(ai)) ||
        !VirtualQuery(b, &bi, sizeof(bi)) ||
        !VirtualQuery(c, &ci, sizeof(ci))) return 4;
    if (ai.AllocationBase == bi.AllocationBase ||
        ai.AllocationBase == ci.AllocationBase ||
        bi.AllocationBase == ci.AllocationBase) return 5;
#endif
    memset(b, 0xb2, 128);
    memset(c, 0xc3, 256);
    memento_thread_heap_free(heap, a, 64);
    memento_heap_release_caches(heap);
    for (size_t n = 0; n < 128; n++) if (b[n] != 0xb2) return 6;
    for (size_t n = 0; n < 256; n++) if (c[n] != 0xc3) return 7;
    memento_thread_heap_free(heap, b, 128);
    memento_thread_heap_free(heap, c, 256);
    memento_shutdown();
    puts("independent span reservations: PASS");
    return 0;
}
