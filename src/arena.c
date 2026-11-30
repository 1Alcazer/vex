#include "vex.h"
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

void vex_arena_init(VexArena *a, size_t cap_bytes) {
    memset(a, 0, sizeof(*a));
    if (cap_bytes < 65536) cap_bytes = 65536;
    /* Align to 4096 page */
    cap_bytes = (cap_bytes + 4095) & ~(size_t)4095;
    void *mem = mmap(NULL, cap_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem != MAP_FAILED) {
        a->base = (uint8_t *)mem;
        a->cap = cap_bytes;
        a->mmap_owned = true;
    } else {
        a->base = (uint8_t *)malloc(cap_bytes);
        a->cap = a->base ? cap_bytes : 0;
        a->mmap_owned = false;
    }
    a->used = 0;
    a->peak = 0;
}

void vex_arena_reset(VexArena *a) {
    a->used = 0;
}

void vex_arena_free(VexArena *a) {
    if (!a->base) return;
    if (a->mmap_owned) {
        munmap(a->base, a->cap);
    } else {
        free(a->base);
    }
    a->base = NULL;
    a->cap = 0;
    a->used = 0;
    a->peak = 0;
}

void *vex_arena_alloc(VexArena *a, size_t size, size_t align) {
    if (align == 0) align = 8;
    size_t mask = align - 1;
    size_t offset = (a->used + mask) & ~mask;
    if (size > a->cap || offset > a->cap - size) {
        return NULL;
    }
    void *ptr = a->base + offset;
    a->used = offset + size;
    if (a->used > a->peak) a->peak = a->used;
    memset(ptr, 0, size);
    return ptr;
}

char *vex_arena_strdup(VexArena *a, const char *s, size_t len) {
    char *p = (char *)vex_arena_alloc(a, len + 1, 1);
    if (!p) return NULL;
    if (len > 0 && s) memcpy(p, s, len);
    p[len] = '\0';
    return p;
}
