// Shared runtime declarations: logging, guest memory areas, threads, HLE helpers.
#pragma once
#include "ppu.h"
#include "platform.h"
#include <stdio.h>

// ---- logging (ACVD_LOG=0..3, default 1)
extern int g_log_level;
void rt_log(int lvl, const char *fmt, ...);
#define LOGE(...) rt_log(0, __VA_ARGS__)
#define LOGW(...) rt_log(1, __VA_ARGS__)
#define LOGI(...) rt_log(2, __VA_ARGS__)
#define LOGD(...) rt_log(3, __VA_ARGS__)
_Noreturn void rt_fatal(const char *fmt, ...);

// ---- guest memory layout
#define AREA_MAIN_BASE   0x10000000u  // sys_memory / heaps / TLS (256 MB)
#define AREA_MAIN_SIZE   0x10000000u
#define AREA_MMAP_BASE   0x30000000u  // sys_mmapper
#define AREA_MMAP_SIZE   0x10000000u
#define AREA_RSX_BASE    0xC0000000u  // RSX local memory (cellGcm)
#define AREA_RSX_SIZE    0x10000000u
#define AREA_STACK_BASE  0xD0000000u  // thread stacks
#define AREA_STACK_SIZE  0x10000000u
#define HLE_OPD_BASE     0xFE000000u  // function descriptors for imported functions
#define HLE_CODE_BASE    0xFF000000u  // fake code addresses -> hle_call

void mem_init(void);
void mem_commit(u32 va, u32 size);
u32  mem_alloc(int area, u32 size, u32 align);  // area: 0 main, 1 mmap, 2 stack; returns 0 on failure
int  mem_free(int area, u32 va);
u32  mem_free_bytes(int area);
static inline void *P(u32 va) { return G + va; }

// ---- guest strings / structs
static inline void wrstr(u32 va, const char *s) { size_t n = strlen(s) + 1; memcpy(G + va, s, n); }
static inline const char *rdstr(u32 va) { return (const char *)(G + va); }

// ---- PPU threads
typedef struct PPUThread PPUThread;
PPUThread *thread_current(void);
u64  thread_id(PPUThread *t);
u32  thread_create(PPUContext *parent, u32 entry_opd, u64 arg, s32 prio, u32 stack, u64 flags, const char *name, u64 *id_out);
_Noreturn void thread_exit(PPUContext *c, u64 status);
void thread_dump_all(void);
void thread_trace_main(u32 ms, const char *path);
int  thread_join(u64 id, u64 *status);
void thread_run_main(u32 entry_opd, u32 toc_from_opd, u64 *args, int nargs);
u32  tls_alloc_for_thread(void);
PPUContext *thread_attach(const char *name);
extern u32 g_tls_image, g_tls_filesz, g_tls_memsz;

// ---- kernel objects shared with HLE (lv2.c)
s32 lwmutex_create(u32 lw, u32 attr);
s32 lwmutex_destroy(u32 lw);
s32 lwmutex_lock(u32 lw, u64 timeout);
s32 lwmutex_trylock(u32 lw);
s32 lwmutex_unlock(u32 lw);
s32 lwcond_create(u32 lc, u32 lw, u32 attr);
s32 lwcond_destroy(u32 lc);
s32 lwcond_wait(u32 lc, u64 timeout);
s32 lwcond_signal(u32 lc, int all);
u32 equeue_create_host(u32 size, u64 key);
u32 equeue_find_key(u64 key);
s32 evflag_set(u32 id, u64 bits);
s32 equeue_send(u32 qid, u64 src, u64 d1, u64 d2, u64 d3);
u32 lv2_mem_create(u32 size);

// ---- guest heap (hle.c)
u32  gmalloc(u32 size, u32 align);
void gfree(u32 addr);

// ---- HLE / loader
void hle_init(void);
void spurs_register(void);   // spurs.c
void audio_register(void);      // audio.c
void movie_register(void);      // movie.c
void savedata_register(void);   // savedata.c
void spu_rt_init(void);      // spu_rt.c
int  hle_resolve_imports(void);
u32  hle_make_opd(u32 code, u32 toc);
typedef void (*HleFn)(PPUContext *c);
void hle_def(const char *name, HleFn fn);                // register an HLE implementation by import name
u32  hle_internal(const char *name, HleFn fn);           // returns an OPD address for a host function
u64  hle_call_guest(PPUContext *c, u32 opd, int n, ...);  // call a guest function descriptor
void load_elf(const char *path);
extern u32 g_entry_opd;
extern int g_import_count;
extern const char *g_import_name[];
void gcm_register(void);
extern u32 g_proc_sdk_version, g_proc_stacksize, g_proc_malloc_pagesize;
extern char g_disc_root[512];     // host path of the disc (contains PS3_GAME)
extern char g_hdd_root[512];      // host path standing in for /dev_hdd0
extern char g_sdata_root[512];    // decrypted .sdat copies
int  path_to_host(const char *guest, char *out, size_t n);

// HLE call helpers: arguments in r3.., result in r3
#define ARG(i) (c->r[3 + (i)])
#define ARG32(i) ((u32)c->r[3 + (i)])
#define RET(v) (c->r[3] = (u64)(s64)(v))

#define CELL_OK 0
#define CELL_EAGAIN   0x80010001
#define CELL_EINVAL   0x80010002
#define CELL_ENOSYS   0x80010003
#define CELL_ENOMEM   0x80010004
#define CELL_ESRCH    0x80010005
#define CELL_ENOENT   0x80010006
#define CELL_EDEADLK  0x80010008
#define CELL_EPERM    0x80010009
#define CELL_EBUSY    0x8001000A
#define CELL_ETIMEDOUT 0x8001000B
#define CELL_EFAULT   0x8001000D
#define CELL_ESTAT    0x8001000F
#define CELL_EEXIST   0x80010014
#define CELL_EISDIR   0x80010012
#define CELL_ENOTDIR  0x80010013
#define CELL_EBADF    0x8001002A
#define CELL_ECANCELED 0x8001000C
#define CELL_EIO      0x8001002B
