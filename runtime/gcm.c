// cellGcmSys HLE plus a "null RSX": a thread that consumes the command FIFO, follows jumps/calls,
// performs semaphore releases/acquires and flips, but does not draw anything yet.
#include "rt.h"
#include "rsx.h"
#include <stdlib.h>

void hle_def(const char *name, HleFn fn);

#define GCM_BASE      0xFD000000u   // HLE-owned page block
#define GCM_CTX       (GCM_BASE + 0x0000)   // CellGcmContextData {begin, end, current, callback}
#define GCM_CTRL      (GCM_BASE + 0x1040)   // CellGcmControl {put, get, ref}
#define GCM_DISPLAY   (GCM_BASE + 0x2000)   // CellGcmDisplayInfo[8] {offset, pitch, width, height}
#define GCM_TILES     (GCM_BASE + 0x3000)   // CellGcmTileInfo[15]
#define GCM_ZCULL     (GCM_BASE + 0x4000)
#define GCM_LABELS    (GCM_BASE + 0x10000)  // RsxReports: semaphore[1024] (16 B), notify[64], report[2048]
#define GCM_REPORTS   (GCM_LABELS + 0x4400)
#define LOCAL_SIZE    0x0F900000u

static u32 io_ea, io_size, cmd_begin, cmd_frags, ctx_ptr_va;
static u32 flip_handler, vblank_handler, secondv_handler, graphics_handler;
static volatile u64 last_flip_time, flips, vblanks;
static int rsx_running;

void rsx_method(u32 m, u32 a);
void rsx_flip(u32 id);
u32 gcm_io_ea(void) { return io_ea; }
u32 gcm_display_info(u32 id, u32 *pitch, u32 *w, u32 *h) {
    u32 d = GCM_DISPLAY + 16 * (id & 7);
    *pitch = rd32(d + 4); *w = rd32(d + 8); *h = rd32(d + 12);
    return rd32(d);
}
static u32 off_to_ea(u32 off) { return io_ea + off; }  // FIFO lives in mapped main memory
static u32 ea_to_off(u32 ea) {
    if (ea >= io_ea && ea < io_ea + io_size) return ea - io_ea;
    if (ea >= AREA_RSX_BASE && ea < AREA_RSX_BASE + LOCAL_SIZE) return ea - AREA_RSX_BASE;
    return 0xFFFFFFFF;
}

static void do_flip(PPUContext *c, u32 id) {
    last_flip_time = plat_usec();
    flips++;
    if (flips == 1 || flips % 300 == 0) {
        u32 d = GCM_DISPLAY + 16 * (id & 7);
        LOGW("[rsx] flip #%llu buffer %u (offset 0x%x %ux%u)", (unsigned long long)flips, id, rd32(d), rd32(d + 8), rd32(d + 12));
    }
    // real hardware clears the 16 bytes of label 1 (the flip semaphore) on every flip; engines wait for it to be 0
    // before reusing a display buffer (RPCS3 sys_rsx 0xFEC)
    memset(G + GCM_LABELS + 0x10, 0, 16);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (flip_handler) hle_call_guest(c, flip_handler, 1, (u64)1);
}

// ACVD_PROF=1: where the graphics thread spends its time, once per 60 flips
static u64 prof_wait[4], prof_n[4];   // 0 FIFO empty, 1 label, 2 jump to self (waiting for an SPU), 3 flip
static u32 prof_addr[4];
static int prof = -1;
static void prof_add(int k, u64 t0, u32 addr) { prof_wait[k] += plat_usec() - t0; prof_n[k]++; prof_addr[k] = addr; }
static void prof_report(void) {
    static u64 last, n;
    extern void gfx_prof(void);
    if (prof < 0) prof = getenv("ACVD_PROF") != NULL;
    if (!prof || ++n % 60) return;
    u64 now = plat_usec();
    LOGW("[prof] 60 flips in %llu ms; graphics thread waits: FIFO %llu ms (%llu), label %llu ms (%llu, 0x%x), SPU patch %llu ms (%llu, @0x%x), flip %llu ms",
         (unsigned long long)(now - last) / 1000, (unsigned long long)prof_wait[0] / 1000, (unsigned long long)prof_n[0],
         (unsigned long long)prof_wait[1] / 1000, (unsigned long long)prof_n[1], prof_addr[1], (unsigned long long)prof_wait[2] / 1000,
         (unsigned long long)prof_n[2], prof_addr[2], (unsigned long long)prof_wait[3] / 1000);
    gfx_prof();
    last = now;
    memset(prof_wait, 0, sizeof prof_wait); memset(prof_n, 0, sizeof prof_n);
}

// report memory: 2048 local reports next to the labels, or main memory mapped at IO offset 0x0E000000
u32 gcm_report_ea(u32 dma, u32 offset) {
    if (dma == 0xBAD68000) return 0x0E000000 + offset < io_size ? io_ea + 0x0E000000 + offset : 0;
    return offset < 2048 * 16 ? GCM_REPORTS + offset : 0;
}

static void *rsx_thread(void *arg) {
    (void)arg;
    PPUContext *c = thread_attach("rsx");
    u32 call_stack[8], csp = 0, sema_off = 0, sema4097 = 0;
    u64 idle = 0;
    while (rsx_running) {
        u32 put = rd32(GCM_CTRL), get = rd32(GCM_CTRL + 4);
        if (put == get) {
            u64 t0 = plat_usec();
            if (++idle > 64) plat_usleep(100); else plat_yield();
            prof_add(0, t0, get);
            continue;
        }
        idle = 0;
        u32 cmd = rd32(off_to_ea(get));
        extern volatile int gfx_list;   // control word "draws": also write that frame's commands to run/fifo.txt
        static FILE *ff;
        if (gfx_list == 2 && !ff) ff = fopen("run/fifo.txt", "w");
        if (gfx_list != 2 && ff) { fclose(ff); ff = NULL; }
        if (ff && cmd) {
            u32 cnt = (cmd & 0xA0000003) ? 0 : (cmd >> 18) & 0x7FF;
            fprintf(ff, "%08x %08x", get, cmd);
            if (cnt) fprintf(ff, " m%04x", cmd & 0xFFFC);
            for (u32 i = 0; i < cnt && i < (cmd == 0x40fc0100 || cmd == 0x407c0100 ? 63 : 12); i++) fprintf(ff, " %08x", rd32(off_to_ea(get + 4 + 4 * i)));
            fputc(10, ff);
            u32 to = cmd & 0x1FFFFFFC;
            if ((cmd & 0xE0000003) == 0x20000000 && to > get && to - get <= 0x200)   // a slot jumped over: show what is in it
                for (u32 o = 0; o < to - get; o += 32) {
                    fprintf(ff, "    +%03x", o);
                    for (u32 k = 0; k < 32; k += 4) fprintf(ff, " %08x", rd32(off_to_ea(get + o + k)));
                    fputc(10, ff);
                }
        }
        if (cmd == (0x20000000 | get) || cmd == (get | 1)) {   // jump to itself: an SPU replaces it when its data is ready
            u64 t0 = plat_usec();
            for (u32 n = 0; rd32(off_to_ea(get)) == cmd && rsx_running; n++) if (n > 200) plat_usleep(50); else plat_yield();
            prof_add(2, t0, get);
            continue;
        }
        if ((cmd & 0xE0000003) == 0x20000000) { wr32(GCM_CTRL + 4, cmd & 0x1FFFFFFC); continue; }  // old jump
        if ((cmd & 0x00000003) == 0x00000001) { wr32(GCM_CTRL + 4, cmd & 0xFFFFFFFC); continue; }  // new jump
        if ((cmd & 0x00000003) == 0x00000002) {                                                    // call
            if (csp < 8) call_stack[csp++] = get + 4;
            wr32(GCM_CTRL + 4, cmd & 0x1FFFFFFC);
            continue;
        }
        if ((cmd & 0xFFFF0003) == 0x00020000) { wr32(GCM_CTRL + 4, csp ? call_stack[--csp] : get + 4); continue; }  // return
        u32 count = (cmd >> 18) & 0x7FF, method = cmd & 0xFFFC, ninc = (cmd & 0xE0030003) == 0x40000000;
        static int trace = -1;
        if (trace < 0) trace = getenv("ACVD_RSX_TRACE") != NULL;
        if (trace && cmd) {
            char buf[256]; int k = 0;
            for (u32 i = 0; i < count && i < 8; i++) k += snprintf(buf + k, sizeof buf - k, " %08x", rd32(off_to_ea(get + 4 + 4 * i)));
            buf[k] = 0;
            LOGE("[rsx] @%08x %08x m %04x x%u%s:%s", get, cmd, method, count, ninc ? " ni" : "", buf);
        }
        if (!cmd || (cmd & 0xBFFF0003) == 0) { wr32(GCM_CTRL + 4, get + 4); continue; }  // nop
        for (u32 i = 0; i < count; i++) {
            u32 m = ninc ? method : method + 4 * i, a = rd32(off_to_ea(get + 4 + 4 * i));
            switch (m) {
            case 0x0050: rsx_sync(); wr32(GCM_CTRL + 8, a); break;            // SET_REFERENCE
            case 0x0064: sema_off = a; break;                       // SEMAPHORE_OFFSET
            case 0x0068: {                                          // SEMAPHORE_ACQUIRE
                // the real RSX blocks here until the PPU or an SPU releases the label; never skip ahead
                u64 t0 = plat_usec(), warned = 0;
                while (rd32(GCM_LABELS + sema_off) != a && rsx_running) {
                    u64 dt = plat_usec() - t0;
                    if (dt / 5000000 > warned) {
                        warned = dt / 5000000;
                        LOGW("[rsx] still waiting %llus for label 0x%x == 0x%x (is 0x%x)", (unsigned long long)(dt / 1000000), sema_off, a,
                             rd32(GCM_LABELS + sema_off));
                    }
                    if (dt > 200) plat_usleep(50); else plat_yield();
                }
                prof_add(1, t0, sema_off);
                break;
            }
            case 0x006C: rsx_sync(); wr32(GCM_LABELS + sema_off, a); break;    // SEMAPHORE_RELEASE
            case 0x1D6C: sema4097 = a; break;
            case 0x1D70: rsx_sync(); wr32(GCM_LABELS + sema4097, (a & 0xFF00FF00) | ((a & 0xFF) << 16) | ((a >> 16) & 0xFF)); break;
            case 0x1D74: rsx_sync(); wr32(GCM_LABELS + sema4097, a); break;
            case 0xFEAC: { u64 t0 = plat_usec(); rsx_flip(a); do_flip(c, a); prof_add(3, t0, a); prof_report(); break; }         // GCM_FLIP_COMMAND
            default: rsx_method(m, a); break;
            }
        }
        wr32(GCM_CTRL + 4, get + 4 + 4 * count);
    }
    return NULL;
}

static void *vblank_thread(void *arg) {
    (void)arg;
    PPUContext *c = thread_attach("vblank");
    u64 next = plat_usec();
    while (rsx_running) {
        next += 16683;
        u64 now = plat_usec();
        if (next > now) plat_usleep(next - now);
        vblanks++;
        if (vblank_handler) hle_call_guest(c, vblank_handler, 1, (u64)1);
    }
    return NULL;
}

#define H(name) static void name(PPUContext *c)
#define OK() RET(CELL_OK)

static void gcm_callback(PPUContext *c) {
    // cellGcmCallback(context, count): flush, jump to the next 32 KB fragment, wait until RSX left it
    u32 ctx = ARG32(0);
    u32 cur = rd32(ctx + 8);
    wr32(GCM_CTRL, ea_to_off(cur));
    u32 range = (cur - cmd_begin) / (32 * 1024), nb, ne;
    if (range >= cmd_frags - 1) { nb = cmd_begin + 4096; ne = cmd_begin + 32 * 1024 - 4; }
    else { nb = cmd_begin + (range + 1) * 32 * 1024; ne = cmd_begin + (range + 2) * 32 * 1024 - 4; }
    wr32(cur, 0x20000000 | ea_to_off(nb));
    wr32(ctx, nb); wr32(ctx + 8, nb); wr32(ctx + 4, ne);
    // the RSX thread must have consumed up to here; with the null RSX this is immediate
    u64 t0 = plat_usec();
    for (;;) {
        u32 g = rd32(GCM_CTRL + 4);
        if (!(g >= ea_to_off(nb) && g <= ea_to_off(ne))) break;
        if (plat_usec() - t0 > 1000000) break;
        plat_yield();
    }
    OK();
}

H(_cellGcmInitBody) {
    u32 ctxpp = ARG32(0), cmd_size = ARG32(1);
    io_size = ARG32(2);
    io_ea = ARG32(3);
    LOGW("[gcm] init cmdSize 0x%x io 0x%x+0x%x", cmd_size, io_ea, io_size);
    mem_commit(GCM_BASE, 0x20000);
    mem_commit(AREA_RSX_BASE, LOCAL_SIZE);
    for (u32 i = 0; i < 1024; i++) {
        static const u32 init[4] = {0x1337C0D3, 0x1337BABE, 0x1337BEEF, 0x1337F001};
        wr32(GCM_LABELS + 16 * i, init[i & 3]);
    }
    cmd_begin = io_ea;
    cmd_frags = cmd_size / (32 * 1024);
    if (!cmd_frags) cmd_frags = 1;
    wr32(GCM_CTX, cmd_begin + 4096);
    wr32(GCM_CTX + 4, cmd_begin + 32 * 1024 - 4);
    wr32(GCM_CTX + 8, cmd_begin + 4096);
    wr32(GCM_CTX + 12, hle_internal("cellGcmCallback", gcm_callback));
    wr32(GCM_CTRL, 0x1000);
    wr32(GCM_CTRL + 4, 0x1000);
    wr32(GCM_CTRL + 8, 0);
    ctx_ptr_va = ctxpp;
    wr32(ctxpp, GCM_CTX);
    if (!rsx_running) {
        rsx_running = 1;
        plat_thread t;
        plat_thread_create(&t, rsx_thread, NULL, 16 << 20);
        plat_thread_create(&t, vblank_thread, NULL, 16 << 20);
    }
    OK();
}
H(cellGcmGetConfiguration) {
    u32 p = ARG32(0);
    wr32(p, AREA_RSX_BASE); wr32(p + 4, io_ea); wr32(p + 8, LOCAL_SIZE); wr32(p + 12, io_size);
    wr32(p + 16, 650000000); wr32(p + 20, 500000000);
}
H(cellGcmAddressToOffset) {
    u32 o = ea_to_off(ARG32(0));
    if (o == 0xFFFFFFFF) { RET(0x802100FF); return; }  // CELL_GCM_ERROR_FAILURE
    wr32(ARG32(1), o);
    OK();
}
H(cellGcmGetControlRegister) { RET(GCM_CTRL); }
H(cellGcmGetLabelAddress) { RET(GCM_LABELS + 0x10 * (ARG32(0) & 0xFF)); }
H(cellGcmGetReport) { RET(rd32(GCM_REPORTS + 0x10 * ARG32(1) + 8)); }
H(cellGcmGetTimeStamp) { RET(plat_usec() * 1000); }
H(cellGcmGetLastFlipTime) { RET(last_flip_time); }
H(cellGcmSetDisplayBuffer) {
    u32 id = ARG32(0);
    if (id >= 8) { RET(0x80210002); return; }
    u32 d = GCM_DISPLAY + 16 * id;
    wr32(d, ARG32(1)); wr32(d + 4, ARG32(2)); wr32(d + 8, ARG32(3)); wr32(d + 12, ARG32(4));
    LOGI("[gcm] display buffer %u offset 0x%x pitch %u %ux%u", id, ARG32(1), ARG32(2), ARG32(3), ARG32(4));
    OK();
}
H(cellGcmSetFlipHandler) { flip_handler = ARG32(0); }
H(cellGcmSetVBlankHandler) { vblank_handler = ARG32(0); }
H(cellGcmSetSecondVHandler) { secondv_handler = ARG32(0); }
H(cellGcmSetGraphicsHandler) { graphics_handler = ARG32(0); }
static int prepare_flip(PPUContext *c, u32 ctx, u32 id, int old_api) {
    // libgcm: if the context is full, call the context's own callback (engines install their own for SPU-fed
    // ring buffers), then emit GCM_FLIP_COMMAND. For the default context the write is flushed to PUT right away.
    if (id > 7) return (int)0x802100FF;   // CELL_GCM_ERROR_FAILURE
    if (!old_api && rd32(ctx + 8) + 8 >= rd32(ctx + 4)) {
        u32 cb = rd32(ctx + 12);
        s32 res = cb ? (s32)hle_call_guest(c, cb, 2, (u64)ctx, (u64)8) : 0;
        if (res) { LOGE("[gcm] prepare flip: context callback failed 0x%x", res); return res; }
    }
    u32 cur = rd32(ctx + 8);
    wr32(cur, (1u << 18) | 0xFEAC);
    wr32(cur + 4, id);
    wr32(ctx + 8, cur + 8);
    if (!old_api && ctx == GCM_CTX) wr32(GCM_CTRL, rd32(GCM_CTRL) + 8);
    return (int)id;
}
H(cellGcmSetPrepareFlip) { RET(prepare_flip(c, ARG32(0), ARG32(1), 0)); }
H(_cellGcmSetFlipCommand) { prepare_flip(c, ARG32(0), ARG32(1), 1); OK(); }
H(_cellGcmSetFlipCommandWithWaitLabel) {
    u32 ctx = ARG32(0), cur = rd32(ctx + 8);
    wr32(cur, (2u << 18) | 0x0064);
    wr32(cur + 4, ARG32(2) * 0x10);
    wr32(cur + 8, ARG32(3));
    wr32(ctx + 8, cur + 12);
    prepare_flip(c, ctx, ARG32(1), 1);
    OK();
}
H(cellGcmSetFlipImmediate) { do_flip(c, ARG32(0)); OK(); }
H(cellGcmGetTiledPitchSize) {
    static const u32 p[] = {0x200, 0x300, 0x400, 0x500, 0x600, 0x700, 0x800, 0xA00, 0xC00, 0xD00, 0xE00, 0x1000, 0x1400, 0x1800, 0x1A00, 0x1C00,
                            0x2000, 0x2800, 0x3000, 0x3400, 0x3800, 0x4000, 0x5000, 0x6000, 0x6800, 0x7000, 0x8000, 0xA000, 0xC000, 0xD000, 0xE000, 0x10000};
    for (unsigned i = 0; i < sizeof p / 4; i++) if (p[i] >= ARG32(0)) { RET(p[i]); return; }
    RET(0);
}
H(cellGcmSetTileInfo) {
    u32 i = ARG32(0);
    if (i >= 15) { RET(0x80210002); return; }
    u32 t = GCM_TILES + 16 * i;
    wr32(t, (ARG32(2) & 0xFFFF0000) | (ARG32(1) + 1));  // approximate tile/limit/pitch/format words
    wr32(t + 4, ARG32(2) + ARG32(3) - 1);
    wr32(t + 8, ARG32(4) & 0xFFFFFF00);
    wr32(t + 12, ARG32(5));
    OK();
}
H(cellGcmGetTileInfo) { RET(GCM_TILES); }
H(cellGcmGetDefaultCommandWordSize) { RET(0x400); }
H(cellGcmGetDefaultSegmentWordSize) { RET(0x100); }

void gcm_register(void) {
#define D(n) hle_def(#n, n)
    D(_cellGcmInitBody); D(cellGcmGetConfiguration); D(cellGcmAddressToOffset); D(cellGcmGetControlRegister);
    D(cellGcmGetLabelAddress); D(cellGcmGetReport); D(cellGcmGetTimeStamp); D(cellGcmGetLastFlipTime);
    D(cellGcmSetDisplayBuffer); D(cellGcmSetFlipHandler); D(cellGcmSetVBlankHandler); D(cellGcmSetSecondVHandler);
    D(cellGcmSetGraphicsHandler); D(cellGcmSetPrepareFlip); D(_cellGcmSetFlipCommand); D(_cellGcmSetFlipCommandWithWaitLabel);
    D(cellGcmSetFlipImmediate); D(cellGcmGetTiledPitchSize); D(cellGcmSetTileInfo); D(cellGcmGetTileInfo);
    D(cellGcmGetDefaultCommandWordSize); D(cellGcmGetDefaultSegmentWordSize);
}
