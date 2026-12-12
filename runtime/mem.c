// Guest address space: 4 GB host reservation, committed on demand; page allocators per area.
#include "rt.h"
#include <stdarg.h>
#include <stdlib.h>

int g_log_level = 1;
static plat_mutex log_lock;
static int log_init;

void rt_log(int lvl, const char *fmt, ...) {
    if (lvl > g_log_level) return;
    if (!log_init) { plat_mutex_init(&log_lock); log_init = 1; }
    va_list ap;
    va_start(ap, fmt);
    plat_mutex_lock(&log_lock);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    fflush(stderr);
    plat_mutex_unlock(&log_lock);
    va_end(ap);
}

_Noreturn void rt_fatal(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "FATAL: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    fflush(stderr);
    va_end(ap);
    abort();
}

typedef struct {
    u32 base, pages;
    u8 *used;      // 1 per page
    u32 *len;      // allocation length in pages, at the first page
    plat_mutex lock;
} Area;

static Area areas[3];
static plat_mutex commit_lock;

void mem_commit(u32 va, u32 size) {
    u32 lo = va & ~0xFFFu, hi = (u32)(((u64)va + size + 0xFFF) & ~0xFFFull);
    if (plat_commit(G + lo, hi - lo)) rt_fatal("commit 0x%x+0x%x failed", lo, hi - lo);
}

static void area_init(Area *a, u32 base, u32 size) {
    a->base = base;
    a->pages = size >> 12;
    a->used = calloc(a->pages, 1);
    a->len = calloc(a->pages, 4);
    plat_mutex_init(&a->lock);
}

void mem_init(void) {
    G = plat_reserve(0x100000000ull);
    { extern void plat_watch_init(void); plat_watch_init(); }
    if (!G) rt_fatal("cannot reserve 4 GB guest space");
    plat_mutex_init(&commit_lock);
    area_init(&areas[0], AREA_MAIN_BASE, AREA_MAIN_SIZE);
    area_init(&areas[1], AREA_MMAP_BASE, AREA_MMAP_SIZE);
    area_init(&areas[2], AREA_STACK_BASE, AREA_STACK_SIZE);
}

u32 mem_alloc(int area, u32 size, u32 align) {
    Area *a = &areas[area];
    u32 n = (size + 0xFFF) >> 12;
    u32 al = align > 0x1000 ? align >> 12 : 1;
    if (!n) n = 1;
    plat_mutex_lock(&a->lock);
    for (u32 i = 0; i + n <= a->pages;) {
        u32 k = 0;
        while (k < n && !a->used[i + k]) k++;
        if (k == n) {
            memset(a->used + i, 1, n);
            a->len[i] = n;
            plat_mutex_unlock(&a->lock);
            u32 va = a->base + (i << 12);
            mem_commit(va, n << 12);
            memset(G + va, 0, (size_t)n << 12);
            return va;
        }
        i = (i + k + 1 + al - 1) / al * al;  // next aligned start after the used page
    }
    plat_mutex_unlock(&a->lock);
    return 0;
}

int mem_free(int area, u32 va) {
    Area *a = &areas[area];
    if (va < a->base || ((va - a->base) & 0xFFF)) return -1;
    u32 i = (va - a->base) >> 12;
    plat_mutex_lock(&a->lock);
    u32 n = i < a->pages ? a->len[i] : 0;
    if (n) { memset(a->used + i, 0, n); a->len[i] = 0; }
    plat_mutex_unlock(&a->lock);
    return n ? 0 : -1;
}

u32 mem_free_bytes(int area) {
    Area *a = &areas[area];
    u32 f = 0;
    for (u32 i = 0; i < a->pages; i++) f += !a->used[i];
    return f << 12;
}
