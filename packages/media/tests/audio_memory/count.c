/* Counts every block of memory the program asks for, by standing in for the C library's `malloc` and
 * `realloc`, which is what a debug build's allocator calls for each one. */
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32) || defined(__linux__)
#include <malloc.h>
#else
#include <malloc/malloc.h>
#endif

static size_t asked;

size_t asked_for(void) { return asked; }

static size_t size_of(void* p) {
#if defined(_WIN32)
    return _msize(p);
#elif defined(__linux__)
    return malloc_usable_size(p);
#else
    return malloc_size(p);
#endif
}

void* malloc(size_t n) {
    __atomic_add_fetch(&asked, 1, __ATOMIC_RELAXED);
    return calloc(1, n ? n : 1);
}

void* realloc(void* p, size_t n) {
    void* q = malloc(n);
    if (p && q) {
        size_t old = size_of(p);
        memcpy(q, p, old < n ? old : n);
        free(p);
    }
    return q;
}
