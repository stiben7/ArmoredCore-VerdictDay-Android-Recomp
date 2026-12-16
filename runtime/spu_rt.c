// SPU runtime: local store, MFC DMA (synchronous), atomic lock-line commands, mailboxes and event ports.
// Recompiled SPU images (gen/spu/*.c) call spu_rdch/spu_wrch/spu_stop; everything else is host C.
#include "rt.h"
#include "spu_rt.h"
#include <stdlib.h>

#define LS_SIZE 0x40000

enum {
    SPU_RdEventStat = 0, SPU_WrEventMask = 1, SPU_WrEventAck = 2, SPU_RdSigNotify1 = 3, SPU_RdSigNotify2 = 4,
    SPU_WrDec = 7, SPU_RdDec = 8, MFC_WrMSSyncReq = 9, SPU_RdEventMask = 11, MFC_RdTagMask = 12, SPU_RdMachStat = 13,
    SPU_WrSRR0 = 14, SPU_RdSRR0 = 15, MFC_LSA = 16, MFC_EAH = 17, MFC_EAL = 18, MFC_Size = 19, MFC_TagID = 20,
    MFC_Cmd = 21, MFC_WrTagMask = 22, MFC_WrTagUpdate = 23, MFC_RdTagStat = 24, MFC_RdListStallStat = 25,
    MFC_WrListStallAck = 26, MFC_RdAtomicStat = 27, SPU_WrOutMbox = 28, SPU_RdInMbox = 29, SPU_WrOutIntrMbox = 30,
};
#define EV_LR 0x400

static plat_mutex rsv_lock;   // serialises lock-line commands against each other
static u32 port_queue[64];    // SPU thread event port -> lv2 event queue id
static int rt_inited;

void spu_rt_init(void) {
    if (rt_inited) return;
    plat_mutex_init(&rsv_lock);
    rt_inited = 1;
}

void spu_port_connect(u32 port, u32 queue) { if (port < 64) port_queue[port] = queue; }
void spu_port_disconnect(u32 port) { if (port < 64) port_queue[port] = 0; }
int  spu_port_free(u32 port) { return port < 64 && !port_queue[port]; }

#ifdef _WIN32
static __declspec(thread) SPUThread *cur;
#else
static __thread SPUThread *cur;
#endif
static SPUThread *T(SPUContext *s) { return (SPUThread *)s->thread; }

static SPUThread *live[256];
SPUThread *spu_thread_new(const char *name) {
    spu_rt_init();
    SPUThread *t = calloc(1, sizeof *t);
#ifdef _WIN32
    t->ctx.ls = _aligned_malloc(LS_SIZE + 16, 128);
#else
    t->ctx.ls = aligned_alloc(128, LS_SIZE + 128);
#endif
    memset(t->ctx.ls, 0, LS_SIZE);
    t->ctx.thread = t;
    snprintf(t->name, sizeof t->name, "%s", name);
    plat_mutex_lock(&rsv_lock);
    for (int i = 0; i < 256; i++) if (!live[i]) { live[i] = t; break; }
    plat_mutex_unlock(&rsv_lock);
    return t;
}

// Debugging: what every running SPU thread is doing (call chain, last DMA), and its local store in dir/ls_<name>.bin
void spu_dump_all(const char *dir) {
    plat_mutex_lock(&rsv_lock);
    for (int i = 0; i < 256; i++) {
        SPUThread *t = live[i];
        if (!t || t->done) continue;
        char b[400], path[256];
        int n = 0;
        u32 sp = t->ctx.r[1].u32[3] & 0x3FFF0;
        b[0] = 0;
        for (int k = 0; k < 24 && n < 380 && sp >= 0x1000; k++) {
            u32 next = ls_rd32(&t->ctx, sp) & 0x3FFF0;
            if (next <= sp) break;
            n += snprintf(b + n, sizeof b - n, " %x", ls_rd32(&t->ctx, next + 16));
            sp = next;
        }
        LOGW("[spudump] %s (%s) lr 0x%x sp 0x%x, %u DMA commands, last 0x%x lsa 0x%x ea 0x%x size 0x%x; calls:%s", t->name, t->img->name,
             t->ctx.r[0].u32[3], t->ctx.r[1].u32[3], t->mfc_count, t->mfc_last, t->mfc_lsa, t->mfc_eal, t->mfc_size, b);
        snprintf(path, sizeof path, "%s/ls_%s.bin", dir, t->name);
        FILE *f = fopen(path, "wb");
        if (f) { fwrite(t->ctx.ls, 1, LS_SIZE, f); fwrite(t->ctx.r, 16, 128, f); fclose(f); }   // then r0..r127, host order
    }
    plat_mutex_unlock(&rsv_lock);
}

void spu_thread_free(SPUThread *t) {
    plat_mutex_lock(&rsv_lock);
    for (int i = 0; i < 256; i++) if (live[i] == t) live[i] = NULL;
    plat_mutex_unlock(&rsv_lock);
#ifdef _WIN32
    _aligned_free(t->ctx.ls);
#else
    free(t->ctx.ls);
#endif
    free(t);
}

// ---------------------------------------------------------------- ELF / images
int spu_load_elf(SPUThread *t, u32 ea, u32 *entry) {
    if (rd32(ea) != 0x7F454C46) { LOGE("[spu] %s: no ELF at 0x%x", t->name, ea); return -1; }
    u32 phoff = rd32(ea + 0x1C);
    u16 phnum = rd16(ea + 0x2C);
    *entry = rd32(ea + 0x18);
    for (int i = 0; i < phnum; i++) {
        u32 ph = ea + phoff + 32 * i;
        if (rd32(ph) != 1) continue;
        u32 off = rd32(ph + 4), va = rd32(ph + 8), fsz = rd32(ph + 16), msz = rd32(ph + 20);
        if (va + msz > LS_SIZE) { LOGE("[spu] %s: segment 0x%x+0x%x outside LS", t->name, va, msz); return -1; }
        memcpy(t->ctx.ls + va, G + ea + off, fsz);
        memset(t->ctx.ls + va + fsz, 0, msz - fsz);
    }
    t->img = NULL;
    for (int i = 0; i < spu_image_count; i++) {
        const SPUImage *im = &spu_images[i];
        if (im->entry == *entry && !memcmp(t->ctx.ls + im->lo, im->text, im->hi - im->lo)) { t->img = &spu_images[i]; break; }
    }
    if (!t->img) { LOGE("[spu] %s: ELF at 0x%x (entry 0x%x) matches no compiled image", t->name, ea, *entry); return -1; }
    LOGI("[spu] %s: loaded image %s from 0x%x, entry 0x%x", t->name, t->img->name, ea, *entry);
    return 0;
}

int spu_find_image(SPUThread *t, u32 ls) {
    for (int i = 0; i < spu_image_count; i++) {
        const SPUImage *im = &spu_images[i];
        if (im->lo == ls && im->hi - im->lo >= 256 && !memcmp(t->ctx.ls + ls, im->text, 256)) { t->img = im; return 0; }
    }
    return -1;
}

_Noreturn void spu_thread_exit(SPUThread *t) {
    t->done = 1;
    longjmp(t->exit_jb, 1);
}

// Position-independent modules (FMOD's effect plug-ins, the firmware's MP3 decoder) that a program copied into its local
// store: find the one containing LS address `to` by its text, and report the offset it runs at.
static const SPUImage *find_module(SPUThread *t, u32 to, u32 *base) {
    enum { SIG = 256 };
    for (int k = 0; k < 8; k++) {
        const SPUImage *im = t->mod[k].img;
        u32 b = t->mod[k].base;
        if (im && to - b >= im->lo && to - b < im->hi && !memcmp(t->ctx.ls + b + im->lo, im->text, SIG)) { *base = b; return im; }
    }
    const SPUImage *best = NULL;   // the closest start below `to`
    u32 at = 0;
    for (int i = 0; i < spu_image_count; i++) {
        const SPUImage *im = &spu_images[i];
        u32 size = im->hi - im->lo;
        if (im == t->img || size < SIG) continue;
        for (u32 a = to & ~15u; to - a < size; a -= 16) {
            if (best && a <= at) break;
            if (a + SIG <= LS_SIZE && !memcmp(t->ctx.ls + a, im->text, SIG)) { best = im; at = a; break; }
            if (a < 16) break;
        }
    }
    if (!best) return NULL;
    *base = at - best->lo;
    t->mod[t->mod_next % 8].img = best;
    t->mod[t->mod_next++ % 8].base = *base;
    LOGI("[spu] %s: module %s at LS 0x%05x", t->name, best->name, at);
    return best;
}

void spu_run(SPUThread *t, u32 pc) {
    cur = t;
    t->ctx.pc = pc;
    t->ctx.base = 0;
    const SPUImage *volatile im = t->img;
    if (setjmp(t->exit_jb)) return;
    while (!t->done) {
        im->fn(&t->ctx);
        if (t->done) break;
        u32 to = t->ctx.pc & 0x3FFFC;
        if (t->on_syscall && (t->kernel ? to < 0xA00 : to == t->syscall_addr)) {
            if (t->on_syscall(t)) break;
            t->ctx.pc = t->ctx.r[0].u32[3] & 0x3FFFC;
            continue;
        }
        if (t->ctx.status) break;   // stop-and-signal asked to leave
        u32 mb;
        const SPUImage *m;
        if (im != t->img && to >= t->img->lo && to < t->img->hi) { im = t->img; t->ctx.base = 0; t->ctx.pc = to; continue; }   // back from a module
        if ((m = find_module(t, to, &mb)) && (m != im || mb != t->ctx.base)) { im = m; t->ctx.base = mb; t->ctx.pc = to; continue; }
        LOGE("[spu] %s (%s): branch to 0x%05x, which is not a known entry point (lr 0x%x)", t->name, im->name, to,
             t->ctx.r[0].u32[3]);
        const char *dump = getenv("ACVD_SPU_DUMP");
        FILE *f = dump ? fopen(dump, "wb") : NULL;
        if (f) { fwrite(t->ctx.ls, 1, LS_SIZE, f); fwrite(t->ctx.r, 16, 128, f); fclose(f); }
        rt_fatal("SPU control flow left the compiled image");
    }
}

// ---------------------------------------------------------------- MFC
static void dma(SPUThread *t, int get, u32 lsa, u32 ea, u32 size) {
    if (!size) return;
    if ((u64)ea + size > 0x100000000ull) { LOGE("[spu] %s: DMA ea 0x%x size 0x%x wraps the address space", t->name, ea, size); return; }
    lsa &= 0x3FFFF;
    if (lsa + size > LS_SIZE) { LOGE("[spu] %s: DMA past LS end (lsa 0x%x size 0x%x)", t->name, lsa, size); size = LS_SIZE - lsa; }
    if (ea < 0x10000) {   // nothing is mapped there: a null pointer in a job's input
        static volatile int n;
        if (n < 20) {
            int k = __sync_fetch_and_add(&n, 1);
            LOGE("[spu] %s: DMA %s at null: ls 0x%x ea 0x%x size 0x%x, image base 0x%x pc 0x%x lr 0x%x sp 0x%x", t->name, get ? "get" : "put",
                 lsa, ea, size, t->ctx.base, t->ctx.pc, t->ctx.r[0].u32[3], t->ctx.r[1].u32[3]);
            const char *d = getenv("ACVD_NULL_DUMP");   // ACVD_NULL_DUMP=file: local store and registers of the first one
            FILE *f = d && !k ? fopen(d, "wb") : NULL;
            if (f) { fwrite(t->ctx.ls, 1, LS_SIZE, f); fwrite(t->ctx.r, 16, 128, f); fclose(f); }
        }
        if (get) memset(t->ctx.ls + lsa, 0, size);
        return;
    }
    if (get) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        memcpy(t->ctx.ls + lsa, G + ea, size);
    } else {
        int small = size <= 128 && (ea & 127) + size <= 128;   // may hit a line somebody has reserved
        if (small) line_take(ea);
        memcpy(G + ea, t->ctx.ls + lsa, size);
        if (small) line_done(ea);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
    extern volatile int gfx_list;   // control word "draws": also list what the jobs transfer during that frame
    if (gfx_list == 2)
        LOGW("[dma] %s %s ls 0x%05x ea 0x%08x size 0x%x: %08x %08x %08x %08x | pc %x", t->name, get ? "get" : "PUT", lsa, ea, size,
             rd32(ea), rd32(ea + 4), rd32(ea + 8), rd32(ea + 12), t->ctx.pc);
}

static void dma_list(SPUThread *t, int get) {
    u32 lsa = t->mfc_lsa & 0x3FFF0;
    u32 list = t->mfc_eal & 0x3FFF8, n = (t->mfc_size & 0x7FFF) / 8;
    for (u32 i = 0; i < n; i++) {
        u32 e0 = ls_rd32(&t->ctx, list + 8 * i), ea = ls_rd32(&t->ctx, list + 8 * i + 4);
        u32 sz = e0 & 0x7FFF;
        dma(t, get, sz < 16 ? lsa | (ea & 15) : lsa, ea, sz);
        lsa = (lsa + ((sz + 15) & ~15u)) & 0x3FFF0;
        if (e0 & 0x80000000u) LOGW("[spu] %s: DMA list stall-and-notify not supported (ignored)", t->name);
    }
}

void spu_line_lock(void) { plat_mutex_lock(&rsv_lock); }
void spu_line_unlock(void) { plat_mutex_unlock(&rsv_lock); }

u32 spu_watch_line;
void (*spu_watch_cb)(void);

static int spu_trace = -1;
static void getllar(SPUThread *t) {
    u32 ea = t->mfc_eal & ~127u, lsa = t->mfc_lsa & 0x3FF80;
    plat_mutex_lock(&rsv_lock);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    do {
        t->rsv_ver = line_begin(ea);
        for (int i = 0; i < 16; i++) {
            u64 v = __atomic_load_n((u64 *)(G + ea + 8 * i), __ATOMIC_RELAXED);
            memcpy(t->rsv_data + 8 * i, &v, 8);
        }
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    } while (__atomic_load_n(LINE_VER(ea), __ATOMIC_ACQUIRE) != t->rsv_ver);
    plat_mutex_unlock(&rsv_lock);
    memcpy(t->ctx.ls + lsa, t->rsv_data, 128);
    t->rsv_addr = ea | 1;   // bit 0 marks "valid" (ea is 128-aligned)
    t->atomic_stat = 4;     // MFC_GETLLAR_SUCCESS
}

// Writes the line with per-doubleword CAS against the expected old contents, so PPU stwcx/stdcx racing on the
// same words make it fail instead of being overwritten.
static int line_store(u32 ea, const u8 *old, const u8 *nw) {
    u64 *m = (u64 *)(G + ea);
    int i;
    for (i = 0; i < 16; i++) {
        u64 o, n;
        memcpy(&o, old + 8 * i, 8);
        memcpy(&n, nw + 8 * i, 8);
        if (o == n) { if (__atomic_load_n(&m[i], __ATOMIC_SEQ_CST) != o) break; continue; }
        if (!__atomic_compare_exchange_n(&m[i], &o, n, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) break;
    }
    if (i == 16) return 1;
    for (int k = 0; k < i; k++) {   // roll back what was written
        u64 o, n;
        memcpy(&o, old + 8 * k, 8);
        memcpy(&n, nw + 8 * k, 8);
        if (o != n) __atomic_compare_exchange_n(&m[k], &n, o, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
    return 0;
}

static void putllc(SPUThread *t) {
    u32 ea = t->mfc_eal & ~127u, lsa = t->mfc_lsa & 0x3FF80;
    int ok = 0;
    if (t->rsv_addr == (ea | 1)) {
        plat_mutex_lock(&rsv_lock);
        if (line_try(ea, t->rsv_ver)) {
            ok = line_store(ea, t->rsv_data, t->ctx.ls + lsa);
            line_done(ea);
        }
        plat_mutex_unlock(&rsv_lock);
    }
    t->rsv_addr = 0;
    t->atomic_stat = ok ? 0 : 1;   // MFC_PUTLLC_SUCCESS / FAILURE
    if (ok && ea == spu_watch_line && spu_watch_cb) spu_watch_cb();
    if (spu_trace) {
        const u8 *o = t->rsv_data, *n = t->ctx.ls + lsa;
        char buf[1024]; int k = 0;
        for (int i = 0; i < 128 && k < 900; i++)
            if (o[i] != n[i]) k += snprintf(buf + k, sizeof buf - k, " %02x:%02x>%02x", i, o[i], n[i]);
        buf[k] = 0;
        LOGE("[mfc]   %s putllc %s ea 0x%x lr 0x%x%s", t->name, ok ? "ok  " : "FAIL", ea, t->ctx.r[0].u32[3], k ? buf : " (no change)");
    }
}

static void putlluc(SPUThread *t, int q) {
    u32 ea = t->mfc_eal & ~127u, lsa = t->mfc_lsa & 0x3FF80;
    plat_mutex_lock(&rsv_lock);
    line_take(ea);
    for (int i = 0; i < 16; i++) {
        u64 n;
        memcpy(&n, t->ctx.ls + lsa + 8 * i, 8);
        __atomic_store_n((u64 *)(G + ea + 8 * i), n, __ATOMIC_SEQ_CST);
    }
    line_done(ea);
    plat_mutex_unlock(&rsv_lock);
    if (t->rsv_addr == (ea | 1)) t->rsv_addr = 0;
    if (!q) t->atomic_stat = 2;    // MFC_PUTLLUC_SUCCESS
}

static void mfc_cmd(SPUThread *t, u32 cmd) {
    u32 ea = t->mfc_eal;
    t->mfc_count++;
    t->mfc_last = cmd;
    if (spu_trace < 0) spu_trace = getenv("ACVD_SPU_TRACE") != NULL;
    if (spu_trace) LOGE("[mfc] %s cmd 0x%02x lsa 0x%05x ea 0x%08x size 0x%x tag %u (pc 0x%x)", t->name, cmd, t->mfc_lsa, ea,
                        t->mfc_size, t->mfc_tag, t->ctx.pc);
    if (t->mfc_eah) LOGW("[spu] %s: MFC EA high word 0x%x ignored", t->name, t->mfc_eah);
    switch (cmd) {
    case 0xD0: getllar(t); return;
    case 0xB4: putllc(t); return;
    case 0xB0: putlluc(t, 0); return;
    case 0xB8: putlluc(t, 1); return;
    case 0xC0: case 0xC8: case 0xCC: __atomic_thread_fence(__ATOMIC_SEQ_CST); return;  // barrier / eieio / sync
    }
    u32 c = cmd & ~0x3u & ~0x08u & ~0x10u;  // strip barrier/fence, start and result bits
    switch (c) {
    case 0x20: dma(t, 0, t->mfc_lsa, ea, t->mfc_size); return;           // PUT
    case 0x40: dma(t, 1, t->mfc_lsa, ea, t->mfc_size); return;           // GET
    case 0x24: dma_list(t, 0); return;                                    // PUTL
    case 0x44: dma_list(t, 1); return;                                    // GETL
    case 0xA0: wr32(ea, ls_rd32(&t->ctx, t->mfc_lsa)); return;            // SNDSIG: plain store
    }
    LOGE("[spu] %s: unsupported MFC command 0x%x (lsa 0x%x ea 0x%x size 0x%x)", t->name, cmd, t->mfc_lsa, ea, t->mfc_size);
}

// ---------------------------------------------------------------- channels
static void send_event(SPUThread *t, u32 v) {
    if (v >> 24 == 128 || v >> 24 == 192) {   // sys_event_flag_set_bit (192: without an answer); the mailbox holds the id
        s32 er = evflag_set(t->out_mbox, 1ull << (v & 63));
        if (er) LOGW("[spu] %s: set bit %u of unknown event flag 0x%x", t->name, v & 0xFFFFFF, t->out_mbox);
        if (v >> 24 == 128 && t->in_mbox_n < 4) t->in_mbox[t->in_mbox_n++] = (u32)er;
        return;
    }
    u32 port = v >> 24, q = port < 64 ? port_queue[port] : 0;
    u32 rc;
    if (!q) {
        LOGW("[spu] %s: event on unconnected port %u (data 0x%x, 0x%x)", t->name, port, v & 0xFFFFFF, t->out_mbox);
        rc = 0x80010013;   // CELL_ENOTCONN
    } else {
        rc = (u32)equeue_send(q, 0xFFFFFFFF53505501ull, (u64)(uintptr_t)t & 0xFFFFFFFF, ((u64)port << 32) | (v & 0xFFFFFF), t->out_mbox);
    }
    if (spu_trace > 0) LOGE("[spu] %s: event port %u data 0x%06x mbox 0x%08x -> queue 0x%x rc 0x%x", t->name, port, v & 0xFFFFFF, t->out_mbox, q, rc);
    if (t->in_mbox_n < 4) t->in_mbox[t->in_mbox_n++] = rc;
}

u32 spu_rdch(SPUContext *s, u32 ch) {
    SPUThread *t = T(s);
    switch (ch) {
    case MFC_RdTagStat: return t->tag_mask;   // every DMA finishes synchronously
    case MFC_RdAtomicStat: return t->atomic_stat;
    case MFC_RdTagMask: return t->tag_mask;
    case SPU_RdEventMask: return t->event_mask;
    case MFC_RdListStallStat: return 0;
    case SPU_RdSRR0: return s->srr0;
    case SPU_RdMachStat: return 0;
    case SPU_RdDec: return (u32)(-(s64)plat_usec() * 80);
    case SPU_RdInMbox:
        while (!t->in_mbox_n) plat_usleep(10);
        {
            u32 v = t->in_mbox[0];
            memmove(t->in_mbox, t->in_mbox + 1, --t->in_mbox_n * 4);
            return v;
        }
    case SPU_RdEventStat:
        if (t->event_mask & EV_LR) {
            // wait until the reserved line changes (lock-line reservation lost)
            if (t->rsv_addr & 1) {
                u32 ea = t->rsv_addr & ~127u;
                for (;;) {
                    __atomic_thread_fence(__ATOMIC_SEQ_CST);
                    if (memcmp(G + ea, t->rsv_data, 128)) break;
                    plat_usleep(20);
                }
                t->rsv_addr = 0;
            }
            return EV_LR;
        }
        LOGW("[spu] %s: read of event status with mask 0x%x", t->name, t->event_mask);
        plat_usleep(100);
        return 0;
    case SPU_RdSigNotify1: case SPU_RdSigNotify2:
        LOGE("[spu] %s: signal notification read not supported", t->name);
        plat_usleep(1000);
        return 0;
    }
    LOGE("[spu] %s: rdch %u not supported", t->name, ch);
    return 0;
}

u32 spu_rchcnt(SPUContext *s, u32 ch) {
    SPUThread *t = T(s);
    switch (ch) {
    case SPU_RdInMbox: return t->in_mbox_n;
    case SPU_WrOutMbox: case SPU_WrOutIntrMbox: return 1;
    case SPU_RdEventStat:
        if ((t->event_mask & EV_LR) && (t->rsv_addr & 1) && memcmp(G + (t->rsv_addr & ~127u), t->rsv_data, 128)) return 1;
        return 0;
    case SPU_RdSigNotify1: case SPU_RdSigNotify2: return 0;
    }
    return 1;
}

void spu_wrch(SPUContext *s, u32 ch, u32 v) {
    SPUThread *t = T(s);
    switch (ch) {
    case MFC_LSA: t->mfc_lsa = v; return;
    case MFC_EAH: t->mfc_eah = v; return;
    case MFC_EAL: t->mfc_eal = v; return;
    case MFC_Size: t->mfc_size = v & 0xFFFF; return;
    case MFC_TagID: t->mfc_tag = v & 31; return;
    case MFC_Cmd: mfc_cmd(t, v & 0xFF); return;
    case MFC_WrTagMask: t->tag_mask = v; return;
    case MFC_WrTagUpdate: return;
    case MFC_WrListStallAck: return;
    case SPU_WrEventMask: t->event_mask = v; return;
    case SPU_WrEventAck: return;
    case SPU_WrOutMbox: t->out_mbox = v; return;
    case SPU_WrOutIntrMbox: send_event(t, v); return;
    case SPU_WrSRR0: s->srr0 = v; return;
    case SPU_WrDec: case MFC_WrMSSyncReq: case 69: case 70: return;   // 69/70: profiler bookmarks
    }
    LOGE("[spu] %s: wrch %u <- 0x%x not supported", t->name, ch, v);
}

int spu_stop(SPUContext *s, u32 code, u32 next_pc) {
    SPUThread *t = T(s);
    s->pc = next_pc;
    if (t->on_stop && !t->on_stop(t, code)) return 0;
    LOGW("[spu] %s (%s): stop 0x%x at 0x%x", t->name, t->img ? t->img->name : "?", code, next_pc - 4);
    s->status = code ? code : 0x10000;
    spu_thread_exit(t);
}

void spu_halt(SPUContext *s, u32 pc) {
    SPUThread *t = T(s);
    LOGE("[spu] %s (%s): halt at 0x%x", t->name, t->img ? t->img->name : "?", pc);
    for (int i = 0; i < 128; i += 4)   // an assertion in the SPU program failed: show what it saw
        LOGE("[spu]   r%-3d %08x %08x %08x %08x", i, s->r[i].u32[3], s->r[i + 1].u32[3], s->r[i + 2].u32[3], s->r[i + 3].u32[3]);
    const char *dump = getenv("ACVD_SPU_DUMP");
    FILE *f = dump ? fopen(dump, "wb") : NULL;
    if (f) { fwrite(s->ls, 1, LS_SIZE, f); fclose(f); LOGE("[spu]   local store written to %s", dump); }
    s->status = 0x20000;
    spu_thread_exit(t);
}

void spu_bad(SPUContext *s, u32 pc, u32 insn) {
    SPUThread *t = T(s);
    LOGE("[spu] %s (%s): undecodable instruction 0x%08x at 0x%x", t->name, t->img ? t->img->name : "?", insn, pc);
    s->status = 0x30000;
    spu_thread_exit(t);
}
