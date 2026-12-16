// HLE of the PS3 system libraries the game imports (sysPrxForUser, cellSysutil, cellGame, cellFs, pads, audio...).
// Each imported function gets a fake code address; ppu_call() falls through to hle_call() for those.
#include "rt.h"
#include "osk.h"
#include "input.h"
#include <stdarg.h>
#include <stdlib.h>
#include <time.h>

// ------------------------------------------------------------------ dispatch
#define MAX_HLE 2048
static HleFn hle_fn[MAX_HLE];
static const char *hle_names[MAX_HLE];
static u8 hle_seen[MAX_HLE];
static int hle_count;

typedef struct { const char *name; HleFn fn; } HleDef;
static HleDef *defs;
static int ndefs, capdefs;
void hle_def(const char *name, HleFn fn) {
    if (ndefs == capdefs) { capdefs = capdefs ? capdefs * 2 : 256; defs = realloc(defs, capdefs * sizeof *defs); }
    defs[ndefs].name = name;
    defs[ndefs++].fn = fn;
}

u32 hle_internal(const char *name, HleFn fn) {
    int i = hle_count++;
    if (i >= MAX_HLE) rt_fatal("too many HLE functions");
    hle_fn[i] = fn;
    hle_names[i] = name;
    return hle_make_opd(HLE_CODE_BASE + 4 * i, 0);
}

int hle_call(PPUContext *c, u32 addr) {
    if (addr < HLE_CODE_BASE || addr >= HLE_CODE_BASE + 4 * MAX_HLE) return 0;
    u32 i = (addr - HLE_CODE_BASE) / 4;
    if ((int)i >= hle_count) return 0;
    if (!hle_seen[i]) {
        hle_seen[i] = 1;
        if (hle_fn[i]) LOGI("[hle] %s(0x%llx, 0x%llx, 0x%llx, 0x%llx, 0x%llx, 0x%llx)", hle_names[i], (unsigned long long)ARG(0),
                            (unsigned long long)ARG(1), (unsigned long long)ARG(2), (unsigned long long)ARG(3),
                            (unsigned long long)ARG(4), (unsigned long long)ARG(5));
        else LOGW("[hle] UNIMPLEMENTED %s(0x%llx, 0x%llx, 0x%llx, 0x%llx, 0x%llx, 0x%llx) -> 0", hle_names[i], (unsigned long long)ARG(0),
                  (unsigned long long)ARG(1), (unsigned long long)ARG(2), (unsigned long long)ARG(3), (unsigned long long)ARG(4),
                  (unsigned long long)ARG(5));
    } else {
        LOGD("[hle] %s(0x%llx, 0x%llx, 0x%llx)", hle_names[i], (unsigned long long)ARG(0), (unsigned long long)ARG(1), (unsigned long long)ARG(2));
    }
    if (hle_fn[i]) hle_fn[i](c);
    else c->r[3] = 0;
    return 1;
}

u64 hle_call_guest(PPUContext *c, u32 opd, int n, ...) {
    u64 r1 = c->r[1], r2 = c->r[2], lr = c->lr, ctr = c->ctr;
    va_list ap;
    va_start(ap, n);
    for (int i = 0; i < n; i++) c->r[3 + i] = va_arg(ap, u64);
    va_end(ap);
    c->r[1] = ((r1 ? r1 : 0) - 0x200) & ~0xFull;
    c->r[2] = rd32(opd + 4);
    c->lr = 0;
    ppu_call(c, rd32(opd));
    u64 r = c->r[3];
    c->r[1] = r1; c->r[2] = r2; c->lr = lr; c->ctr = ctr;
    return r;
}

// ------------------------------------------------------------------ guest heap (first fit over 1 MB chunks)
typedef struct { u32 addr, size; u8 used; } Blk;
static Blk *blks;
static int nblk, capblk;
static plat_mutex heap_lock;
static int heap_init;

static void blk_insert(int at, u32 addr, u32 size, u8 used) {
    if (nblk == capblk) { capblk = capblk ? capblk * 2 : 1024; blks = realloc(blks, capblk * sizeof *blks); }
    memmove(blks + at + 1, blks + at, (nblk - at) * sizeof *blks);
    blks[at].addr = addr; blks[at].size = size; blks[at].used = used;
    nblk++;
}
u32 gmalloc(u32 size, u32 align) {
    if (!heap_init) { plat_mutex_init(&heap_lock); heap_init = 1; }
    if (align < 16) align = 16;
    size = (size + 15) & ~15u;
    if (!size) size = 16;
    plat_mutex_lock(&heap_lock);
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < nblk; i++) {
            Blk *b = &blks[i];
            if (b->used) continue;
            u32 a = (b->addr + align - 1) & ~(align - 1);
            if (a + size > b->addr + b->size) continue;
            u32 end = b->addr + b->size, pre = a - b->addr;
            if (pre) { b->size = pre; blk_insert(++i, a, end - a, 0); b = &blks[i]; }
            if (b->size > size) blk_insert(i + 1, a + size, b->size - size, 0);
            blks[i].size = size;
            blks[i].used = 1;
            plat_mutex_unlock(&heap_lock);
            memset(G + a, 0, size);
            return a;
        }
        u32 csize = (size + align + 0xFFFFF) & ~0xFFFFFu;
        u32 c = mem_alloc(0, csize, 0x100000);
        if (!c) break;
        int at = 0;
        while (at < nblk && blks[at].addr < c) at++;
        blk_insert(at, c, csize, 0);
    }
    plat_mutex_unlock(&heap_lock);
    LOGE("[heap] out of memory (0x%x)", size);
    return 0;
}
void gfree(u32 addr) {
    if (!addr) return;
    plat_mutex_lock(&heap_lock);
    for (int i = 0; i < nblk; i++) {
        if (blks[i].addr == addr && blks[i].used) {
            blks[i].used = 0;
            if (i + 1 < nblk && !blks[i + 1].used && blks[i + 1].addr == addr + blks[i].size) {
                blks[i].size += blks[i + 1].size;
                memmove(blks + i + 1, blks + i + 2, (nblk - i - 2) * sizeof *blks);
                nblk--;
            }
            if (i > 0 && !blks[i - 1].used && blks[i - 1].addr + blks[i - 1].size == addr) {
                blks[i - 1].size += blks[i].size;
                memmove(blks + i, blks + i + 1, (nblk - i - 1) * sizeof *blks);
                nblk--;
            }
            break;
        }
    }
    plat_mutex_unlock(&heap_lock);
}

// ------------------------------------------------------------------ sysPrxForUser
#define H(name) static void name(PPUContext *c)
#define OK() RET(CELL_OK)

H(sys_initialize_tls) {
    if (c->r[13]) return;
    u32 t = tls_alloc_for_thread();
    c->r[13] = t + 0x7030;
}
H(sys_lwmutex_create) { RET(lwmutex_create(ARG32(0), ARG32(1))); }
H(sys_lwmutex_destroy) { RET(lwmutex_destroy(ARG32(0))); }
H(sys_lwmutex_lock) { RET(lwmutex_lock(ARG32(0), ARG(1))); }
H(sys_lwmutex_trylock) { RET(lwmutex_trylock(ARG32(0))); }
H(sys_lwmutex_unlock) { RET(lwmutex_unlock(ARG32(0))); }
H(sys_lwcond_create) { RET(lwcond_create(ARG32(0), ARG32(1), ARG32(2))); }
H(sys_lwcond_destroy) { RET(lwcond_destroy(ARG32(0))); }
H(sys_lwcond_wait) { RET(lwcond_wait(ARG32(0), ARG(1))); }
H(sys_lwcond_signal) { RET(lwcond_signal(ARG32(0), 0)); }
H(sys_lwcond_signal_all) { RET(lwcond_signal(ARG32(0), 1)); }
H(sys_ppu_thread_create) {
    u64 id = 0;
    const char *name = ARG32(6) ? rdstr(ARG32(6)) : "";
    s32 r = (s32)thread_create(c, ARG32(1), ARG(2), (s32)ARG(3), ARG32(4), ARG(5), name, &id);
    if (r == CELL_OK) wr64(ARG32(0), id);
    RET(r);
}
H(sys_ppu_thread_get_id) { wr64(ARG32(0), thread_id(thread_current())); OK(); }
H(sys_ppu_thread_exit) { thread_exit(c, ARG(0)); }
H(sys_process_exit) { LOGW("[hle] sys_process_exit(%d)", (int)ARG(0)); exit((int)ARG(0)); }
H(sys_process_is_stack) { RET(ARG32(0) >= AREA_STACK_BASE && ARG32(0) < AREA_STACK_BASE + AREA_STACK_SIZE); }
H(sys_time_get_system_time) { RET(plat_usec()); }
H(sys_get_random_number) { for (u32 i = 0; i < ARG32(1); i++) wr8(ARG32(0) + i, (u8)rand()); OK(); }
H(sys_spinlock_initialize) { wr32(ARG32(0), 0); }
H(sys_spinlock_lock) {
    u32 *p = (u32 *)(G + ARG32(0)), z;
    for (;;) { z = 0; if (__atomic_compare_exchange_n(p, &z, 0x01000000u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) break; plat_yield(); }
    OK();
}
H(sys_spinlock_trylock) { u32 z = 0; RET(__atomic_compare_exchange_n((u32 *)(G + ARG32(0)), &z, 0x01000000u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED) ? CELL_OK : CELL_EBUSY); }
H(sys_spinlock_unlock) { __atomic_store_n((u32 *)(G + ARG32(0)), 0, __ATOMIC_RELEASE); OK(); }
H(_sys_heap_create_heap) { RET(0x7E000001); }
H(_sys_heap_delete_heap) { OK(); }
H(_sys_heap_malloc) { RET(gmalloc(ARG32(1), 16)); }
H(_sys_heap_memalign) { RET(gmalloc(ARG32(2), ARG32(1))); }
H(_sys_heap_free) { gfree(ARG32(1)); OK(); }
H(sys_mmapper_allocate_memory) { wr32(ARG32(2), lv2_mem_create(ARG32(0))); OK(); }
H(sys_mmapper_free_memory) { OK(); }
H(sys_mmapper_unmap_memory) { if (ARG32(1)) wr32(ARG32(1), 0); OK(); }
static u32 next_prx = 0x23000001;
H(sys_prx_load_module) { LOGW("[hle] sys_prx_load_module(%s) -> fake", rdstr(ARG32(0))); RET(next_prx++); }
H(sys_prx_load_module_by_fd) { RET(next_prx++); }
H(sys_spu_image_import) {
    // sys_spu_image: u32 type, u32 entry_point, u32 segs, s32 nsegs. The SPU side is not implemented yet.
    u32 img = ARG32(0), src = ARG32(1);
    wr32(img, 1);
    wr32(img + 4, rd32(src) == 0x7F454C46 ? rd32(src + 0x18) : 0);
    wr32(img + 8, src);
    wr32(img + 12, 0);
    OK();
}

// ------------------------------------------------------------------ cellSysutil
static u32 sysutil_cb[4], sysutil_ud[4];
H(cellSysutilRegisterCallback) { if (ARG32(0) < 4) { sysutil_cb[ARG32(0)] = ARG32(1); sysutil_ud[ARG32(0)] = ARG32(2); } OK(); }
H(cellSysutilUnregisterCallback) { if (ARG32(0) < 4) sysutil_cb[ARG32(0)] = 0; OK(); }
// System events are queued and delivered to every registered callback from the game's cellSysutilCheckCallback.
#define SYSUTIL_EVENTS 32
static struct { u32 status, param; } su_ev[SYSUTIL_EVENTS];
static u32 su_head, su_tail;
static plat_mutex su_lock;   // initialised in hle_init
static void sysutil_post(u32 status, u32 param) {
    plat_mutex_lock(&su_lock);
    if (su_tail - su_head < SYSUTIL_EVENTS) {
        su_ev[su_tail % SYSUTIL_EVENTS].status = status;
        su_ev[su_tail++ % SYSUTIL_EVENTS].param = param;
    } else LOGE("[sysutil] event queue full, 0x%x dropped", status);
    plat_mutex_unlock(&su_lock);
}
H(cellSysutilCheckCallback) {
    for (;;) {
        plat_mutex_lock(&su_lock);
        if (su_head == su_tail) { plat_mutex_unlock(&su_lock); break; }
        u32 st = su_ev[su_head % SYSUTIL_EVENTS].status, pa = su_ev[su_head % SYSUTIL_EVENTS].param;
        su_head++;
        plat_mutex_unlock(&su_lock);
        LOGI("[sysutil] event 0x%x param 0x%x", st, pa);
        for (int i = 0; i < 4; i++)
            if (sysutil_cb[i]) hle_call_guest(c, sysutil_cb[i], 3, (u64)st, (u64)pa, (u64)sysutil_ud[i]);
    }
    OK();
}
H(cellVideoOutGetState) {
    u32 s = ARG32(2);
    memset(G + s, 0, 16);
    wr8(s, 0);        // CELL_VIDEO_OUT_OUTPUT_STATE_ENABLED (2 would be PREPARING)
    wr8(s + 1, 1);    // colorSpace RGB
    wr8(s + 8, 2);    // resolutionId 720p
    wr8(s + 9, 1);    // CELL_VIDEO_OUT_SCAN_MODE_PROGRESSIVE (0 = interlace)
    wr8(s + 11, 2);   // 16:9
    wr16(s + 14, 1);  // 59.94 Hz
    OK();
}
H(cellVideoOutGetResolution) {
    static const u16 res[][2] = {{0, 0}, {1920, 1080}, {1280, 720}, {0, 0}, {720, 480}, {720, 576}};
    u32 id = ARG32(0);
    if (id >= 6 || !res[id][0]) { RET(0x8002b222); return; }
    wr16(ARG32(1), res[id][0]);
    wr16(ARG32(1) + 2, res[id][1]);
    OK();
}
H(cellVideoOutGetResolutionAvailability) { RET(ARG32(1) == 1 || ARG32(1) == 2); }
H(cellVideoOutGetNumberOfDevice) { RET(1); }
H(cellAudioOutGetSoundAvailability) { RET(ARG32(1) == 0 ? 2 : 0); }  // LPCM stereo only
H(cellSysutilGetSystemParamInt) {
    u32 id = ARG32(0), v = 0;
    switch (id) {
    case 0x111: v = 1; break;   // language: English (US)
    case 0x112: v = 1; break;   // enter button: cross
    case 0x114: v = 1; break;   // date format DDMMYYYY
    case 0x115: v = 1; break;   // 24h
    case 0x121: v = 9; break;   // parental level
    case 0x151: v = 0; break;
    }
    wr32(ARG32(1), v);
    OK();
}
H(cellSysutilGetSystemParamString) { const char *s = "Pilot"; memset(G + ARG32(1), 0, ARG32(2)); memcpy(G + ARG32(1), s, strlen(s)); OK(); }
H(cellSysutilGetBgmPlaybackStatus) { memset(G + ARG32(0), 0, 0x20); OK(); }
void fs_mkdirs_host(const char *h);
H(cellSysCacheMount) {
    u32 p = ARG32(0);
    char g[1100], h[1200];
    snprintf(g, sizeof g, "/dev_hdd1/caches/%.32s", rdstr(p));
    wrstr(p + 32, g);
    path_to_host(g, h, sizeof h);
    fs_mkdirs_host(h);
    RET(1);  // CELL_SYSCACHE_RET_OK_RELAYED
}

// ------------------------------------------------------------------ cellGame (PARAM.SFO from the disc)
static char sfo_title[128] = "ARMORED CORE VERDICT DAY", sfo_id[16] = "BLES01898", sfo_ver[16] = "01.00", sfo_app[16] = "01.00";
static void sfo_load(void) {
    char h[700];
    snprintf(h, sizeof h, "%s/PS3_GAME/PARAM.SFO", g_disc_root);
    FILE *f = fopen(h, "rb");
    if (!f) return;
    u8 b[8192];
    size_t n = fread(b, 1, sizeof b, f);
    fclose(f);
    if (n < 20 || memcmp(b, "\0PSF", 4)) return;
    u32 kt = b[8] | b[9] << 8 | b[10] << 16 | (u32)b[11] << 24, dt = b[12] | b[13] << 8 | b[14] << 16 | (u32)b[15] << 24;
    u32 cnt = b[16] | b[17] << 8;
    for (u32 i = 0; i < cnt && 20 + i * 16 + 16 <= n; i++) {
        u8 *e = b + 20 + i * 16;
        const char *key = (const char *)b + kt + (e[0] | e[1] << 8);
        u32 len = e[4] | e[5] << 8, off = e[12] | e[13] << 8 | e[14] << 16;
        const char *val = (const char *)b + dt + off;
        char *dst = !strcmp(key, "TITLE") ? sfo_title : !strcmp(key, "TITLE_ID") ? sfo_id : !strcmp(key, "VERSION") ? sfo_ver : !strcmp(key, "APP_VER") ? sfo_app : NULL;
        size_t cap = dst == sfo_title ? sizeof sfo_title : 16;
        if (dst && dt + off + len <= n) { snprintf(dst, cap, "%.*s", (int)len, val); }
    }
    LOGW("[game] %s (%s) version %s", sfo_title, sfo_id, sfo_app);
}
// What the next cellGameContentPermit refers to: the disc (after BootCheck) or a game-data directory (after DataCheck).
// Game data counts as installed once its PARAM.SFO exists; ContentPermit writes it for data created this session.
static char gd_dir[64];
static int gd_exists, gd_created;
static void gd_sfo_host(char *out, size_t n) {
    char g[300];
    snprintf(g, sizeof g, "/dev_hdd0/game/%s/PARAM.SFO", gd_dir);
    path_to_host(g, out, n);
}
static int gd_write_sfo(void) {   // stand-in: the disc's PARAM.SFO (only its presence is checked)
    char src[700], dst[700];
    u8 b[8192];
    snprintf(src, sizeof src, "%s/PS3_GAME/PARAM.SFO", g_disc_root);
    gd_sfo_host(dst, sizeof dst);
    FILE *f = fopen(src, "rb");
    size_t n = 0;
    if (f) { n = fread(b, 1, sizeof b, f); fclose(f); }
    f = fopen(dst, "wb");
    if (!f) { LOGE("[game] cannot write %s", dst); return -1; }
    int ok = fwrite(b, 1, n, f) == n;
    if (fclose(f)) ok = 0;
    return ok ? 0 : -1;
}
H(cellGameBootCheck) {
    gd_dir[0] = 0; gd_exists = gd_created = 0;
    wr32(ARG32(0), 1);  // CELL_GAME_GAMETYPE_DISC
    wr32(ARG32(1), 0);
    if (ARG32(2)) { wr32(ARG32(2), 40 << 20); wr32(ARG32(2) + 4, -1); wr32(ARG32(2) + 8, 0); }
    OK();
}
H(cellGamePatchCheck) { RET(0x8002cb27); }  // CELL_GAME_ERROR_NOTPATCH
H(cellGameDataCheck) {
    if (ARG32(2)) { wr32(ARG32(2), 40 << 20); wr32(ARG32(2) + 4, -1); wr32(ARG32(2) + 8, 0); }
    if (ARG32(0) == 1) { gd_dir[0] = 0; OK(); return; }  // disc
    snprintf(gd_dir, sizeof gd_dir, "%s", rdstr(ARG32(1)));
    gd_created = 0;
    char h[700];
    gd_sfo_host(h, sizeof h);
    FILE *f = fopen(h, "rb");
    gd_exists = f != NULL;
    if (f) fclose(f);
    LOGI("[game] game data %s: %s", gd_dir, gd_exists ? "installed" : "not installed");
    RET(gd_exists ? 0 : 2);  // CELL_GAME_RET_OK / CELL_GAME_RET_NONE
}
H(cellGameContentPermit) {
    char g[300];
    if (!gd_dir[0]) {
        wrstr(ARG32(0), "/dev_bdvd/PS3_GAME");
        wrstr(ARG32(1), "/dev_bdvd/PS3_GAME/USRDIR");
        OK(); return;
    }
    if (gd_created && gd_write_sfo() == 0) gd_exists = 1;
    if (gd_exists) {
        snprintf(g, sizeof g, "/dev_hdd0/game/%s", gd_dir);
        wrstr(ARG32(0), g);
        snprintf(g, sizeof g, "/dev_hdd0/game/%s/USRDIR", gd_dir);
        wrstr(ARG32(1), g);
    } else { wrstr(ARG32(0), ""); wrstr(ARG32(1), ""); }
    gd_dir[0] = 0; gd_exists = gd_created = 0;
    OK();
}
H(cellGameSetParamString) { OK(); }
H(cellGameCreateGameData) {
    // (init*, tmp_contentInfoPath, tmp_usrdirPath) - create directly under dev_hdd0/game/<dir>
    if (!gd_dir[0]) { RET(0x8002cb22); return; }   // CELL_GAME_ERROR_FAILURE: no DataCheck before
    char g[300], h[700];
    snprintf(g, sizeof g, "/dev_hdd0/game/%s", gd_dir);
    path_to_host(g, h, sizeof h);
    char u[720];
    snprintf(u, sizeof u, "%s/USRDIR", h);
    fs_mkdirs_host(u);
    wrstr(ARG32(1), g);
    snprintf(g, sizeof g, "/dev_hdd0/game/%s/USRDIR", gd_dir);
    wrstr(ARG32(2), g);
    gd_created = 1;
    OK();
}
H(cellGameGetParamInt) {
    u32 v = 0;
    switch (ARG32(0)) { case 102: v = 5; break; case 103: v = 0x3F; break; case 104: v = 0x17; break; }
    wr32(ARG32(1), v);
    OK();
}
H(cellGameGetParamString) {
    u32 id = ARG32(0), buf = ARG32(1), sz = ARG32(2);
    const char *s = id < 100 ? sfo_title : id == 100 ? sfo_id : id == 101 ? sfo_ver : id == 106 ? sfo_app : "";
    if (!sz) { OK(); return; }
    memset(G + buf, 0, sz);
    size_t l = strlen(s);
    memcpy(G + buf, s, l < sz - 1 ? l : sz - 1);
    OK();
}
H(cellGameGetSizeKB) { wr32(ARG32(0), 0); OK(); }

// ------------------------------------------------------------------ cellFs
s32 fs_open(const char *path, s32 flags, s32 *fd);
s32 fs_read(s32 fd, u32 buf, u64 n, u64 *done);
s32 fs_write(s32 fd, u32 buf, u64 n, u64 *done);
s32 fs_close(s32 fd);
s32 fs_lseek(s32 fd, s64 off, s32 whence, u64 *pos);
s32 fs_rename(const char *a, const char *b);
s32 fs_unlink(const char *p);
s32 fs_mkdir(const char *p);
s32 fs_rmdir(const char *p);
s32 fs_stat(const char *p, u32 sb);
s32 fs_fstat(s32 fd, u32 sb);
s32 fs_opendir(const char *p, s32 *fd);
s32 fs_readdir(s32 fd, u32 ent, u64 *nread);
s32 fs_ftruncate(s32 fd, u64 size);
u64 fs_free_kb(void);
H(cellFsOpen) { s32 fd = -1; s32 r = fs_open(rdstr(ARG32(0)), (s32)ARG(1), &fd); if (r == CELL_OK) wr32(ARG32(2), fd); RET(r); }
H(cellFsRead) { u64 d = 0; s32 r = fs_read((s32)ARG(0), ARG32(1), ARG(2), &d); if (ARG32(3)) wr64(ARG32(3), d); RET(r); }
H(cellFsWrite) { u64 d = 0; s32 r = fs_write((s32)ARG(0), ARG32(1), ARG(2), &d); if (ARG32(3)) wr64(ARG32(3), d); RET(r); }
H(cellFsClose) { RET(fs_close((s32)ARG(0))); }
H(cellFsLseek) { u64 p = 0; s32 r = fs_lseek((s32)ARG(0), (s64)ARG(1), (s32)ARG(2), &p); if (ARG32(3)) wr64(ARG32(3), p); RET(r); }
H(cellFsStat) { RET(fs_stat(rdstr(ARG32(0)), ARG32(1))); }
H(cellFsFstat) { RET(fs_fstat((s32)ARG(0), ARG32(1))); }
H(cellFsOpendir) { s32 fd = -1; s32 r = fs_opendir(rdstr(ARG32(0)), &fd); if (r == CELL_OK) wr32(ARG32(1), fd); RET(r); }
H(cellFsReaddir) { u64 n = 0; s32 r = fs_readdir((s32)ARG(0), ARG32(1), &n); if (ARG32(2)) wr64(ARG32(2), n); RET(r); }
H(cellFsClosedir) { RET(fs_close((s32)ARG(0))); }
H(cellFsMkdir) { RET(fs_mkdir(rdstr(ARG32(0)))); }
H(cellFsRmdir) { RET(fs_rmdir(rdstr(ARG32(0)))); }
H(cellFsUnlink) { RET(fs_unlink(rdstr(ARG32(0)))); }
H(cellFsRename) { RET(fs_rename(rdstr(ARG32(0)), rdstr(ARG32(1)))); }
H(cellFsFtruncate) { RET(fs_ftruncate((s32)ARG(0), ARG(1))); }
H(cellFsGetFreeSize) { wr32(ARG32(1), 4096); wr64(ARG32(2), fs_free_kb() / 4); OK(); }
H(cellFsSdataOpen) { s32 fd = -1; s32 r = fs_open(rdstr(ARG32(0)), (s32)ARG(1), &fd); if (r == CELL_OK) wr32(ARG32(2), fd); RET(r); }

// async reads: done on a worker thread that owns a guest context for the callback
typedef struct AioReq { u32 aio, id, func; int write; struct AioReq *next; } AioReq;
static AioReq *aio_head, *aio_tail;
static plat_mutex aio_lock;
static plat_cond aio_cv;
static int aio_started;
static u32 aio_next_id = 1;
static void *aio_thread(void *arg) {
    (void)arg;
    PPUContext *c = thread_attach("fs_aio");
    for (;;) {
        plat_mutex_lock(&aio_lock);
        while (!aio_head) plat_cond_wait(&aio_cv, &aio_lock);
        AioReq *r = aio_head;
        aio_head = r->next;
        if (!aio_head) aio_tail = NULL;
        plat_mutex_unlock(&aio_lock);
        // CellFsAio: u32 fd; pad; u64 offset @8; u32 buf @16; pad; u64 size @24; u64 user_data @32
        s32 fd = (s32)rd32(r->aio);
        u64 pos, done = 0;
        s32 e = fs_lseek(fd, (s64)rd64(r->aio + 8), 0, &pos);
        if (e == CELL_OK) e = (r->write ? fs_write : fs_read)(fd, rd32(r->aio + 16), rd64(r->aio + 24), &done);
        if (r->func) hle_call_guest(c, r->func, 4, (u64)r->aio, (u64)(s64)e, (u64)r->id, done);
        free(r);
    }
    return NULL;
}
static void aio_submit(PPUContext *c, int write) {
    if (!aio_started) {
        aio_started = 1;
        plat_mutex_init(&aio_lock);
        plat_cond_init(&aio_cv);
        plat_thread t;
        plat_thread_create(&t, aio_thread, NULL, 16 << 20);
    }
    AioReq *r = calloc(1, sizeof *r);
    r->aio = ARG32(0); r->func = ARG32(2); r->write = write;
    plat_mutex_lock(&aio_lock);
    r->id = aio_next_id++;
    if (aio_tail) aio_tail->next = r; else aio_head = r;
    aio_tail = r;
    plat_cond_signal(&aio_cv);
    plat_mutex_unlock(&aio_lock);
    wr32(ARG32(1), r->id);
    OK();
}
H(cellFsAioRead) { aio_submit(c, 0); }
H(cellFsAioWrite) { aio_submit(c, 1); }

// ------------------------------------------------------------------ sys_io: pad port 0 from host input (input.c)
static u32 pad_setting[7];
H(cellPadSetPortSetting) {
    if (ARG32(0) < 7) pad_setting[ARG32(0)] = ARG32(1);
    OK();
}
H(cellPadGetInfo2) {
    u32 p = ARG32(0);
    memset(G + p, 0, 4 * 3 + 4 * 7 * 4);
    wr32(p, 7);      // max_connect
    wr32(p + 4, 1);  // now_connect
    wr32(p + 8, 0);  // system_info
    wr32(p + 12, 1); // port_status[0] CONNECTED
    wr32(p + 12 + 28, pad_setting[0]);   // port_setting[0]
    wr32(p + 12 + 28 * 2, 1);  // device_capability[0] PS3 conformity
    wr32(p + 12 + 28 * 3, 0);  // device_type[0] standard
    OK();
}
H(cellPadGetData) {
    // CellPadData { s32 len; u16 button[64]; }: [2] digital 1, [3] digital 2, [4..7] right x/y, left x/y,
    // [8..19] pressure (right, left, up, down, triangle, circle, cross, square, L1, R1, L2, R2)
    u32 port = ARG32(0), d = ARG32(1);
    memset(G + d, 0, 4 + 64 * 2);
    PadState s;
    input_poll(port, &s);
    if (!s.connected) RET(0x80121107);   // CELL_PAD_ERROR_NO_DEVICE
    u32 set = port < 7 ? pad_setting[port] : 0;
    u32 len = (set & 4) ? 24 : (set & 2) ? 20 : 8;
    wr32(d, len);
    wr16(d + 4 + 2 * 1, 0x70 | (len / 2));
    wr16(d + 4 + 2 * 2, s.buttons & 0xFF);
    wr16(d + 4 + 2 * 3, s.buttons >> 8);
    wr16(d + 4 + 2 * 4, s.rx); wr16(d + 4 + 2 * 5, s.ry);
    wr16(d + 4 + 2 * 6, s.lx); wr16(d + 4 + 2 * 7, s.ly);
    static const u16 pbit[12] = {PAD_RIGHT, PAD_LEFT, PAD_UP, PAD_DOWN, PAD_TRIANGLE, PAD_CIRCLE, PAD_CROSS, PAD_SQUARE,
                                 PAD_L1, PAD_R1, PAD_L2, PAD_R2};
    for (int k = 0; k < 12; k++) {
        u32 v = (s.buttons & pbit[k]) ? 255 : 0;
        if (k == 10 && s.l2) v = s.l2;
        if (k == 11 && s.r2) v = s.r2;
        wr16(d + 4 + 2 * (8 + k), v);
    }
    if (len == 24) for (int k = 20; k < 23; k++) wr16(d + 4 + 2 * k, 512);   // sensors at rest
    if (len == 24) wr16(d + 4 + 2 * 23, 399);
    static u16 last;
    if (s.buttons != last) { LOGI("[pad] buttons 0x%04x", s.buttons); last = s.buttons; }
    OK();
}
H(cellKbGetInfo) { memset(G + ARG32(0), 0, 0x30); OK(); }
H(cellMouseGetInfo) { memset(G + ARG32(0), 0, 0x30); OK(); }
H(cellKbRead) { memset(G + ARG32(1), 0, 8); OK(); }
H(cellMouseGetDataList) { memset(G + ARG32(1), 0, 8); OK(); }

// ------------------------------------------------------------------ cellAudio (clock only, no sound yet)
#define AUDIO_PORTS 8
static struct { int open, started; u32 nch, nblk, addr, size, tags[16]; u64 stamps[16]; } aport[AUDIO_PORTS];
static u32 audio_index_area;  // u64 read index per port
static u64 audio_keys[8];
static int audio_running;
static void *audio_thread(void *arg) {
    (void)arg;
    u64 next = plat_usec(), tag = 1;
    for (;;) {
        next += 5333;  // 256 samples at 48 kHz
        u64 now = plat_usec();
        if (next > now) plat_usleep(next - now);
        for (int p = 0; p < AUDIO_PORTS; p++) {
            if (!aport[p].started) continue;
            u64 idx = (rd64(audio_index_area + 8 * p) + 1) % aport[p].nblk;
            wr64(audio_index_area + 8 * p, idx);
            aport[p].tags[idx] = (u32)tag;
            aport[p].stamps[idx] = now;
        }
        tag++;
        for (int k = 0; k < 8; k++) if (audio_keys[k]) {
            u32 q = equeue_find_key(audio_keys[k]);
            if (q) equeue_send(q, 0, 0, 0, 0);
        }
    }
    return NULL;
}
H(cellAudioInit) {
    if (!audio_index_area) audio_index_area = gmalloc(8 * AUDIO_PORTS, 128);
    if (!audio_running) { audio_running = 1; plat_thread t; plat_thread_create(&t, audio_thread, NULL, 1 << 20); }
    OK();
}
H(cellAudioPortOpen) {
    u32 prm = ARG32(0);
    for (int p = 0; p < AUDIO_PORTS; p++) {
        if (aport[p].open) continue;
        aport[p].open = 1;
        aport[p].nch = (u32)rd64(prm);
        aport[p].nblk = (u32)rd64(prm + 8);
        aport[p].size = aport[p].nch * aport[p].nblk * 256 * 4;
        aport[p].addr = gmalloc(aport[p].size, 0x100);
        wr32(ARG32(1), p);
        OK();
        return;
    }
    RET(0x80310705);  // CELL_AUDIO_ERROR_PORT_FULL
}
H(cellAudioGetPortConfig) {
    u32 p = ARG32(0), cfg = ARG32(1);
    if (p >= AUDIO_PORTS || !aport[p].open) { RET(0x80310704); return; }
    wr32(cfg, audio_index_area + 8 * p);
    wr32(cfg + 4, aport[p].started ? 2 : 1);
    wr64(cfg + 8, aport[p].nch);
    wr64(cfg + 16, aport[p].nblk);
    wr32(cfg + 24, aport[p].size);
    wr32(cfg + 28, aport[p].addr);
    OK();
}
H(cellAudioPortStart) { if (ARG32(0) < AUDIO_PORTS) aport[ARG32(0)].started = 1; OK(); }
H(cellAudioPortStop) { if (ARG32(0) < AUDIO_PORTS) aport[ARG32(0)].started = 0; OK(); }
H(cellAudioPortClose) { if (ARG32(0) < AUDIO_PORTS) aport[ARG32(0)].open = aport[ARG32(0)].started = 0; OK(); }
H(cellAudioCreateNotifyEventQueue) {
    static u64 k = 0x8000CA0000000000ull;
    u64 key = k++;
    u32 q = equeue_create_host(32, key);
    wr32(ARG32(0), q);
    wr64(ARG32(1), key);
    OK();
}
H(cellAudioSetNotifyEventQueue) { for (int i = 0; i < 8; i++) if (!audio_keys[i]) { audio_keys[i] = ARG(0); break; } OK(); }
H(cellAudioRemoveNotifyEventQueue) { for (int i = 0; i < 8; i++) if (audio_keys[i] == ARG(0)) audio_keys[i] = 0; OK(); }
H(cellAudioGetPortTimestamp) { u32 p = ARG32(0); wr64(ARG32(2), p < AUDIO_PORTS ? aport[p].stamps[ARG(1) % 16] : 0); OK(); }
H(cellAudioGetPortBlockTag) { u32 p = ARG32(0); wr64(ARG32(2), p < AUDIO_PORTS ? aport[p].tags[ARG(1) % 16] : 0); OK(); }

// ------------------------------------------------------------------ cellRtc (ticks = microseconds since 0001-01-01)
static s64 days_from_civil(s64 y, unsigned m, unsigned d) {
    y -= m <= 2;
    s64 era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (s64)doe - 719468;  // days since 1970-01-01
}
#define EPOCH_TICK 62135596800000000ull  // 0001-01-01 -> 1970-01-01 in usec
static void put_datetime(u32 p, u64 tick) {
    u64 us = tick - EPOCH_TICK;
    s64 days = (s64)(us / 86400000000ull);
    u64 rem = us % 86400000000ull;
    s64 z = days + 719468, era = z / 146097;
    unsigned doe = (unsigned)(z - era * 146097), yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    unsigned d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
    s64 y = (s64)yoe + era * 400 + (m <= 2);
    wr16(p, (u16)y); wr16(p + 2, (u16)m); wr16(p + 4, (u16)d);
    wr16(p + 6, (u16)(rem / 3600000000ull)); wr16(p + 8, (u16)(rem / 60000000 % 60)); wr16(p + 10, (u16)(rem / 1000000 % 60));
    wr32(p + 12, (u32)(rem % 1000000));
}
static u64 get_tick(u32 p) {
    s64 days = days_from_civil(rd16(p), rd16(p + 2), rd16(p + 4));
    return EPOCH_TICK + (u64)days * 86400000000ull + (u64)rd16(p + 6) * 3600000000ull + (u64)rd16(p + 8) * 60000000ull +
           (u64)rd16(p + 10) * 1000000ull + rd32(p + 12);
}
H(cellRtcGetCurrentClockLocalTime) { put_datetime(ARG32(0), EPOCH_TICK + plat_unix_usec()); OK(); }
H(cellRtcGetTick) { wr64(ARG32(1), get_tick(ARG32(0))); OK(); }
H(cellRtcSetTick) { put_datetime(ARG32(0), rd64(ARG32(1))); OK(); }
H(cellRtcConvertLocalTimeToUtc) { wr64(ARG32(1), rd64(ARG32(0))); OK(); }
H(cellRtcConvertUtcToLocalTime) { wr64(ARG32(1), rd64(ARG32(0))); OK(); }
H(cellRtcGetDayOfWeek) { s64 d = days_from_civil((s64)ARG(0), ARG32(1), ARG32(2)); RET((d + 4) % 7 < 0 ? (d + 4) % 7 + 7 : (d + 4) % 7); }

// ------------------------------------------------------------------ network / NP: offline
H(cellNetCtlGetState) { wr32(ARG32(0), 0); OK(); }
// ---------------------------------------------------------------- on-screen keyboard
static u16 osk_text[OSK_MAX];
static int osk_result;           // CellOskDialogInputFieldResult: 0 ok, 1 cancelled, 2 abort, 3 empty
static volatile int osk_state;   // 0 unloaded, 1 open, 2 closed
static void osk_finish(int result, const u16 *text, int len) {
    plat_mutex_lock(&su_lock);
    int was = osk_state;
    if (was == 1) {
        if (len > OSK_MAX - 1) len = OSK_MAX - 1;
        for (int k = 0; k < len; k++) osk_text[k] = text[k];
        osk_text[len] = 0;
        osk_result = result;
        osk_state = 2;
    }
    plat_mutex_unlock(&su_lock);
    if (was == 1) sysutil_post(0x0503, 0);   // CELL_SYSUTIL_OSKDIALOG_FINISHED
}
void osk_done(int cancelled, const u16 *text, int len) { osk_finish(cancelled ? 1 : len ? 0 : 3, text, cancelled ? 0 : len); }
static void osk_str(u32 p, u16 *o) {
    int k = 0;
    if (p) for (; k < OSK_MAX - 1 && (o[k] = rd16(p + 2 * k)); k++) {}
    o[k] = 0;
}
H(cellOskDialogLoadAsync) {   // (container, param*, inputFieldInfo* {message*, init_text*, limit})
    u32 in = ARG32(2);
    if (!ARG32(1) || !in) { RET(0x8002b504); return; }
    if (osk_state) { RET(0x8002b501); return; }
    u16 title[OSK_MAX], init[OSK_MAX];
    osk_str(rd32(in), title);
    osk_str(rd32(in + 4), init);
    u32 lim = rd32(in + 8);
    if (lim > OSK_MAX - 1) lim = OSK_MAX - 1;
    LOGW("[osk] open, limit %u", lim);
    osk_text[0] = 0;
    osk_state = 1;
    sysutil_post(0x0502, 0);   // ..._LOADED
    osk_open(title, init, lim);
    OK();
}
static void osk_copy(u32 out) {   // {result, numCharsResultString, pResultString*}
    wr32(out, osk_result);
    s32 n = (s32)rd32(out + 4);
    u32 p = rd32(out + 8);
    if (!p || osk_result == 1 || osk_result == 2) return;
    int k = 0;
    for (; k < n && k < OSK_MAX - 1 && osk_text[k]; k++) wr16(p + 2 * k, osk_text[k]);
    if (k < n || osk_text[k] == 0) wr16(p + 2 * k, 0);
}
H(cellOskDialogGetInputText) {
    if (!ARG32(0)) { RET(0x8002b504); return; }
    osk_copy(ARG32(0));
    OK();
}
H(cellOskDialogUnloadAsync) {
    if (!ARG32(0)) { RET(0x8002b504); return; }
    osk_copy(ARG32(0));
    LOGW("[osk] unload, result %d", osk_result);
    osk_state = 0;
    sysutil_post(0x0504, 0);   // ..._UNLOADED
    OK();
}
H(cellOskDialogAbort) {
    osk_finish(2, NULL, 0);
    osk_close();
    OK();
}

// PSN sign-in dialog: we are always offline, so it opens and closes at once as if the player had cancelled it
H(cellNetCtlNetStartDialogLoadAsync) {
    sysutil_post(0x0801, 0);   // CELL_SYSUTIL_NET_CTL_NETSTART_LOADED
    sysutil_post(0x0802, 0);   // ..._FINISHED
    OK();
}
H(cellNetCtlNetStartDialogUnloadAsync) {
    if (ARG32(0)) wr32(ARG32(0) + 4, 0x80130190);   // result: CELL_NET_CTL_ERROR_DIALOG_CANCELED
    sysutil_post(0x0803, 0);   // ..._UNLOADED
    OK();
}
H(cellNetCtlGetInfo) { RET(0x80130106); }
H(cellNetCtlGetNatInfo) { RET(0x80130106); }
H(sceNpManagerGetStatus) { wr32(ARG32(0), (u32)-1); OK(); }
H(np_offline) { RET(0x8002aa0b); }  // SCE_NP_ERROR_OFFLINE
H(sceNpManagerGetNetworkTime) { RET(0x8002aa0b); }
H(sceNpDrmIsAvailable) { OK(); }
H(sys_net_fail) { RET(-1); }
// trophies: context/handle are dummies; registration reports "installed"
H(sceNpTrophyCreateContext) { wr32(ARG32(0), 1); OK(); }
H(sceNpTrophyCreateHandle) { wr32(ARG32(0), 1); OK(); }
H(sceNpTrophyRegisterContext) {
    u32 ctx = ARG32(0), cb = ARG32(2), arg = ARG32(3);
    if (cb) {
        hle_call_guest(c, cb, 5, (u64)ctx, (u64)3, (u64)0, (u64)0, (u64)arg);
        hle_call_guest(c, cb, 5, (u64)ctx, (u64)8, (u64)100, (u64)100, (u64)arg);
    }
    OK();
}
H(sceNpTrophyGetRequiredDiskSpace) { wr64(ARG32(2), 0); OK(); }
H(sceNpTrophyUnlockTrophy) { if (ARG32(3)) wr32(ARG32(3), (u32)-1); OK(); }
// CellUserInfoUserList = u32 userId[16] (CELL_USERINFO_USER_MAX); CellUserInfoUserStat = { u32 id; char name[65]; } (0x48)
H(cellUserInfoGetList) { if (ARG32(0)) wr32(ARG32(0), 1); if (ARG32(1)) { memset(G + ARG32(1), 0, 16 * 4); wr32(ARG32(1), 1); } if (ARG32(2)) wr32(ARG32(2), 1); OK(); }
H(cellUserInfoGetStat) { u32 s = ARG32(1); memset(G + s, 0, 0x48); wr32(s, 1); memcpy(G + s + 4, "Pilot", 5); OK(); }

// ------------------------------------------------------------------ init
void hle_init(void) {
    plat_mutex_init(&su_lock);
#define D(n) hle_def(#n, n)
    D(sys_initialize_tls); D(sys_lwmutex_create); D(sys_lwmutex_destroy); D(sys_lwmutex_lock); D(sys_lwmutex_trylock);
    D(sys_lwmutex_unlock); D(sys_lwcond_create); D(sys_lwcond_destroy); D(sys_lwcond_wait); D(sys_lwcond_signal);
    D(sys_lwcond_signal_all); D(sys_ppu_thread_create); D(sys_ppu_thread_get_id); D(sys_ppu_thread_exit); D(sys_process_exit);
    D(sys_process_is_stack); D(sys_time_get_system_time); D(sys_get_random_number); D(sys_spinlock_initialize);
    D(sys_spinlock_lock); D(sys_spinlock_trylock); D(sys_spinlock_unlock); D(_sys_heap_create_heap); D(_sys_heap_delete_heap);
    D(_sys_heap_malloc); D(_sys_heap_memalign); D(_sys_heap_free); D(sys_mmapper_allocate_memory); D(sys_mmapper_free_memory);
    D(sys_mmapper_unmap_memory); D(sys_prx_load_module); D(sys_prx_load_module_by_fd); D(sys_spu_image_import);
    hle_def("sys_prx_load_module_on_memcontainer", sys_prx_load_module);
    hle_def("sys_prx_load_module_on_memcontainer_by_fd", sys_prx_load_module_by_fd);
    D(cellSysutilRegisterCallback); D(cellSysutilUnregisterCallback); D(cellSysutilCheckCallback); D(cellVideoOutGetState);
    D(cellVideoOutGetResolution); D(cellVideoOutGetResolutionAvailability); D(cellVideoOutGetNumberOfDevice);
    D(cellAudioOutGetSoundAvailability); D(cellSysutilGetSystemParamInt); D(cellSysutilGetSystemParamString);
    D(cellSysutilGetBgmPlaybackStatus); D(cellSysCacheMount);
    D(cellGameBootCheck); D(cellGamePatchCheck); D(cellGameDataCheck); D(cellGameContentPermit); D(cellGameCreateGameData);
    D(cellGameGetParamInt); D(cellGameGetParamString); D(cellGameGetSizeKB); D(cellGameSetParamString);
    D(cellFsOpen); D(cellFsRead); D(cellFsWrite); D(cellFsClose); D(cellFsLseek); D(cellFsStat); D(cellFsFstat);
    D(cellFsOpendir); D(cellFsReaddir); D(cellFsClosedir); D(cellFsMkdir); D(cellFsRmdir); D(cellFsUnlink); D(cellFsRename);
    D(cellFsFtruncate); D(cellFsGetFreeSize); D(cellFsSdataOpen); D(cellFsAioRead); D(cellFsAioWrite);
    D(cellPadGetInfo2); D(cellPadGetData); D(cellPadSetPortSetting); D(cellKbGetInfo); D(cellMouseGetInfo); D(cellKbRead); D(cellMouseGetDataList);
    D(cellAudioInit); D(cellAudioPortOpen); D(cellAudioGetPortConfig); D(cellAudioPortStart); D(cellAudioPortStop);
    D(cellAudioPortClose); D(cellAudioCreateNotifyEventQueue); D(cellAudioSetNotifyEventQueue); D(cellAudioRemoveNotifyEventQueue);
    D(cellAudioGetPortTimestamp); D(cellAudioGetPortBlockTag);
    D(cellRtcGetCurrentClockLocalTime); D(cellRtcGetTick); D(cellRtcSetTick); D(cellRtcConvertLocalTimeToUtc);
    D(cellRtcConvertUtcToLocalTime); D(cellRtcGetDayOfWeek);
    D(cellNetCtlGetState); D(cellOskDialogLoadAsync); D(cellOskDialogGetInputText); D(cellOskDialogUnloadAsync); D(cellOskDialogAbort);
    D(cellNetCtlNetStartDialogLoadAsync); D(cellNetCtlNetStartDialogUnloadAsync); D(cellNetCtlGetInfo); D(cellNetCtlGetNatInfo); D(sceNpManagerGetStatus); D(sceNpManagerGetNetworkTime);
    D(sceNpDrmIsAvailable); hle_def("sceNpDrmIsAvailable2", sceNpDrmIsAvailable);
    hle_def("sceNpManagerGetNpId", np_offline); hle_def("sceNpManagerGetOnlineName", np_offline);
    hle_def("sceNpManagerGetTicket", np_offline); hle_def("sceNpManagerRequestTicket2", np_offline);
    hle_def("sceNpManagerGetAvatarUrl", np_offline); hle_def("sceNpManagerGetContentRatingFlag", np_offline);
    hle_def("sceNpManagerGetChatRestrictionFlag", np_offline);
    D(sceNpTrophyCreateContext); D(sceNpTrophyCreateHandle); D(sceNpTrophyRegisterContext); D(sceNpTrophyGetRequiredDiskSpace);
    D(sceNpTrophyUnlockTrophy); D(cellUserInfoGetList); D(cellUserInfoGetStat);
    gcm_register();
    spurs_register();
    savedata_register();
    sfo_load();
    // imports first, in table order, so import i has code address HLE_CODE_BASE + 4*i
    for (int i = 0; i < g_import_count; i++) {
        hle_names[i] = g_import_name[i];
        for (int k = 0; k < ndefs; k++) if (!strcmp(defs[k].name, g_import_name[i])) hle_fn[i] = defs[k].fn;
        if (!hle_fn[i] && !strncmp(g_import_name[i], "sys_net_", 8) && strcmp(g_import_name[i], "sys_net_initialize_network_ex"))
            hle_fn[i] = sys_net_fail;
    }
    hle_count = g_import_count;
    int impl = 0;
    for (int i = 0; i < hle_count; i++) impl += hle_fn[i] != NULL;
    LOGW("[hle] %d of %d imported functions implemented (the rest return 0)", impl, hle_count);
    if (getenv("ACVD_IMPORTS"))
        for (int i = 0; i < hle_count; i++) LOGE("import %s%s", hle_names[i], hle_fn[i] ? "" : "  (unimplemented)");
}
