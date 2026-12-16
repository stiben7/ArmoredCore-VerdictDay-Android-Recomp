// High-level SPURS (libspurs) for the parts the game uses: instances, lv2 event queue ports, event flags,
// tasksets and tasks. Each SPURS task runs on its own host thread with its own local store; the task's
// syscalls (exit / yield / wait signal / poll) land on a magic LS address set up in the taskset context.
//
// Struct layouts follow the public SDK / RPCS3 (CellSpursTaskset 0x1900, SpursTasksetContext at LS 0x2700).
// CellSpursTaskAttribute and CellSpursTaskExitCode are opaque in the SDK; the layout used here is our own.
#include "rt.h"
#include "spu_rt.h"
#include <stdlib.h>

#define H(name) static void name(PPUContext *c)
#define OK() RET(CELL_OK)

#define SPURS_ERR(n) (0x80410700u | (n))   // CELL_SPURS_CORE_ERROR_*
#define TASK_ERR(n)  (0x80410900u | (n))   // CELL_SPURS_TASK_ERROR_*
#define E_AGAIN 1
#define E_INVAL 2
#define E_STAT  0xF
#define E_SRCH  5
#define E_BUSY  0xA
#define E_NULL  0x11
#define E_ALIGN 0x10

#define PM_SYSCALL_ADDR 0xA70
#define CTX 0x2700           // SpursTasksetContext in LS
#define MAX_TASKS 128

static plat_mutex lk;
static plat_cond cv;         // any task / event flag / exit code change

// ---------------------------------------------------------------- tasks
typedef struct Task {
    struct Taskset *ts;
    u32 taskset, id;
    u32 elf, exit_container;
    u8 args[16];
    SPUThread *spu;
    int started, finished, signal;
    u32 exit_code;
    u64 t_create;
} Task;

typedef struct Taskset {
    u32 addr, spurs, wid;      // wid: SPURS workload id, 0..31
    u64 args;
    int shutdown, live;
    Task *task[MAX_TASKS];
    struct Taskset *next;
} Taskset;
static Taskset *tasksets;

static Taskset *ts_find(u32 addr) {
    for (Taskset *t = tasksets; t; t = t->next) if (t->addr == addr) return t;
    return NULL;
}

static u32 ts_by_wid(u32 spurs, u32 wid) {
    for (Taskset *t = tasksets; t; t = t->next) if (t->addr && t->spurs == spurs && t->wid == wid) return t->addr;
    return 0;
}

// ---------------------------------------------------------------- workloads (policy modules other than tasksets)
// The job queue library adds a workload whose SPU side is its own policy module. One host thread stands for one SPU
// that the SPURS kernel gives to that workload: it waits until the workload asks for SPUs (ready count or signal in the
// first line of CellSpurs), enters the module at LS 0xA00 and gets control back when the module exits or polls.
#define KERNEL_EXIT 0x808
#define KERNEL_SELECT 0x290
#define WKL_SPUS 4               // host threads per workload at most

typedef struct Workload {
    u32 spurs, wid, pm, size, max;
    u64 data;
    int used, shutdown, live, running;
} Workload;
static Workload wkl[16];

static u32 wids_used(u32 spurs) {
    u32 used = 0;
    for (Taskset *o = tasksets; o; o = o->next) if (o->addr && !o->shutdown && o->spurs == spurs) used |= 1u << o->wid;
    for (int i = 0; i < 16; i++) if (wkl[i].used && wkl[i].spurs == spurs) used |= 1u << wkl[i].wid;
    return used;
}

static void wkl_wake(void) {
    plat_mutex_lock(&lk);
    plat_cond_broadcast(&cv);
    plat_mutex_unlock(&lk);
}

// does the workload want (another) SPU? `mine`: SPUs of the caller already counted in the contention
static u32 wkl_status(Workload *w, u32 mine, int take) {
    u32 s = w->spurs, st = 0, ready = __atomic_load_n(G + s + w->wid, __ATOMIC_SEQ_CST);
    u32 cont = __atomic_load_n(G + s + 0x20 + w->wid, __ATOMIC_SEQ_CST) - mine;
    u16 *sig = (u16 *)(G + s + 0x70), bit = __builtin_bswap16(0x8000 >> w->wid);
    if (ready > cont) st |= 1;
    if ((take ? __atomic_fetch_and(sig, (u16)~bit, __ATOMIC_SEQ_CST) : __atomic_load_n(sig, __ATOMIC_SEQ_CST)) & bit) st |= 2;
    return st;
}

static int wkl_syscall(SPUThread *s) {
    Workload *w = s->owner;
    SPUContext *x = &s->ctx;
    u32 to = x->pc & 0x3FFFC;
    if (to == KERNEL_EXIT) return 1;
    if (to == KERNEL_SELECT) {           // cellSpursModulePollStatus: which workload should this SPU run?
        u32 st = wkl_status(w, 1, 1);
        x->r[3].u64[1] = st ? (u64)w->wid << 32 | st : 32ull << 32;
        x->r[3].u64[0] = 0;
        return 0;
    }
    LOGE("[spurs] %s: kernel call at LS 0x%x (r3 0x%x, r4 0x%x, lr 0x%x) not supported", s->name, to, x->r[3].u32[3],
         x->r[4].u32[3], x->r[0].u32[3]);
    x->r[3] = v_pref(0);
    return 0;
}
static int wkl_stop(SPUThread *s, u32 code) {
    LOGE("[spurs] %s: stop 0x%x at LS 0x%x", s->name, code, s->ctx.pc - 4);
    return 1;
}

typedef struct { Workload *w; u32 spu; } WklArg;
static void *wkl_main(void *arg) {
    WklArg a = *(WklArg *)arg;
    free(arg);
    Workload *w = a.w;
    char name[48];
    snprintf(name, sizeof name, "wkl%u.%u", w->wid, a.spu);
    SPUThread *s = spu_thread_new(name);
    s->owner = w;
    s->kernel = 1;
    s->on_syscall = wkl_syscall;
    s->on_stop = wkl_stop;
    SPUContext *x = &s->ctx;
    u8 *ls = x->ls;
    memcpy(ls + 0xA00, G + w->pm, w->size);
    if (spu_find_image(s, 0xA00)) rt_fatal("SPURS policy module at 0x%x has no compiled image", w->pm);
    // SpursKernelContext at 0x100
    ls_wr32(x, 0x1C4, w->spurs);
    ls_wr32(x, 0x1C8, a.spu);
    ls_wr32(x, 0x1CC, 31);               // dmaTagId
    ls_wr32(x, 0x1D4, w->pm);            // wklCurrentAddr
    ls_wr32(x, 0x1D8, w->wid);           // wklCurrentUniqueId
    ls_wr32(x, 0x1DC, w->wid);
    ls_wr32(x, 0x1E0, KERNEL_EXIT);
    ls_wr32(x, 0x1E4, KERNEL_SELECT);
    ls_wr32(x, 0x1F0, 0xF0020000);
    ls_wr32(x, 0x200, 0x20000);
    ls_wr32(x, 0x280, 0x423A3A02); ls_wr32(x, 0x284, 0x43F43A82); ls_wr32(x, 0x288, 0x43F26502); ls_wr32(x, 0x28C, 0x420EB382);
    while (!w->shutdown) {
        plat_mutex_lock(&lk);
        u32 st = wkl_status(w, 0, 1);
        if (!st) {
            plat_cond_timedwait(&cv, &lk, 1000);
            plat_mutex_unlock(&lk);
            continue;
        }
        __atomic_fetch_add(G + w->spurs + 0x20 + w->wid, 1, __ATOMIC_SEQ_CST);   // wklCurrentContention
        w->running++;
        plat_mutex_unlock(&lk);
        ls[0x180 + w->wid] = 1;          // wklLocContention
        memcpy(ls + 0x100, G + w->spurs, 128);
        memcpy(ls + 0x3FFE0, G + w->spurs + 0xB00 + 32 * w->wid, 32);
        memset(x->r, 0, sizeof x->r);
        x->r[0] = v_pref(KERNEL_EXIT);
        x->r[1] = v_pref(0x3FFB0);
        x->r[3] = v_pref(0x100);
        x->r[4].u64[1] = w->data;
        x->r[5] = v_pref(st);
        x->status = 0;
        s->done = 0;
        spu_run(s, 0xA00);
        plat_mutex_lock(&lk);
        ls[0x180 + w->wid] = 0;
        __atomic_fetch_sub(G + w->spurs + 0x20 + w->wid, 1, __ATOMIC_SEQ_CST);
        w->running--;
        plat_mutex_unlock(&lk);
        if (x->status) { LOGE("[spurs] %s: policy module failed (status 0x%x)", name, x->status); break; }
    }
    spu_thread_free(s);
    plat_mutex_lock(&lk);
    w->live--;
    plat_cond_broadcast(&cv);
    plat_mutex_unlock(&lk);
    return NULL;
}

static Workload *wkl_find(u32 spurs, u32 wid) {
    for (int i = 0; i < 16; i++) if (wkl[i].used && wkl[i].spurs == spurs && wkl[i].wid == wid) return &wkl[i];
    return NULL;
}
#define PM_ERR(n) (0x80410800u | (n))      // CELL_SPURS_POLICY_MODULE_ERROR_*

H(_cellSpursWorkloadAttributeInitialize) {   // (attr, revision, sdk, pm, size, u64 data, priority*, minContention, [stack] maxContention)
    u32 a = ARG32(0);
    if (!a || !ARG32(3)) { RET(PM_ERR(E_NULL)); return; }
    memset(G + a, 0, 512);
    wr32(a + 0, ARG32(1));
    wr32(a + 4, ARG32(2));
    wr32(a + 8, ARG32(3));
    wr32(a + 0xC, ARG32(4));
    wr64(a + 0x10, ARG(5));
    memcpy(G + a + 0x18, G + ARG32(6), 8);
    wr32(a + 0x20, ARG32(7));
    wr32(a + 0x24, rd32((u32)c->r[1] + 0x74));
    OK();
}
H(cellSpursWorkloadAttributeSetName) { wr32(ARG32(0) + 0x28, ARG32(1)); wr32(ARG32(0) + 0x2C, ARG32(2)); OK(); }
H(cellSpursAddWorkloadWithAttribute) {       // (spurs, wid*, attr)
    u32 s = ARG32(0), a = ARG32(2);
    plat_mutex_lock(&lk);
    u32 used = wids_used(s);
    int wid = 15, i = 0;
    while (wid >= 0 && used >> wid & 1) wid--;
    while (i < 16 && (wkl[i].used || wkl[i].live)) i++;
    if (wid < 0 || i == 16) { plat_mutex_unlock(&lk); RET(PM_ERR(E_AGAIN)); return; }
    Workload *w = &wkl[i];
    memset(w, 0, sizeof *w);
    w->used = 1;
    w->spurs = s; w->wid = (u32)wid; w->pm = rd32(a + 8); w->size = rd32(a + 0xC); w->data = rd64(a + 0x10); w->max = rd32(a + 0x24);
    u32 in = s + 0xB00 + 32 * wid;
    wr64(in, w->pm); wr64(in + 8, w->data); wr32(in + 16, w->size); wr32(in + 20, (u32)wid << 24); memcpy(G + in + 24, G + a + 0x18, 8);
    G[s + wid] = G[s + 0x10 + wid] = G[s + 0x20 + wid] = G[s + 0x30 + wid] = 0;
    G[s + 0x40 + wid] = (u8)rd32(a + 0x20);
    G[s + 0x50 + wid] = (u8)(w->max > 8 ? 8 : w->max);
    G[s + 0x80 + wid] = 2;                   // SPURS_WKL_STATE_RUNNABLE
    __atomic_fetch_or((u32 *)(G + s + 0xB0), __builtin_bswap32(0x80000000u >> wid), __ATOMIC_SEQ_CST);
    u32 n = w->max < WKL_SPUS ? w->max : WKL_SPUS;
    w->live = (int)n;
    plat_mutex_unlock(&lk);
    LOGI("[spurs] workload %d: policy module 0x%x+0x%x, data 0x%llx, contention %u..%u, priorities %016llx, \"%s\"", wid, w->pm, w->size,
         (unsigned long long)w->data, rd32(a + 0x20), w->max, (unsigned long long)rd64(a + 0x18), rd32(a + 0x2C) ? rdstr(rd32(a + 0x2C)) : "");
    if (ARG32(1)) wr32(ARG32(1), (u32)wid);
    spu_watch_line = s;
    spu_watch_cb = wkl_wake;
    for (u32 k = 0; k < n; k++) {
        WklArg *p = malloc(sizeof *p);
        p->w = w; p->spu = k;
        plat_thread th;
        if (plat_thread_create(&th, wkl_main, p, 4 << 20)) rt_fatal("cannot start SPU thread");
        plat_thread_detach(th);
    }
    OK();
}
H(cellSpursSendWorkloadSignal) {
    if (!wkl_find(ARG32(0), ARG32(1))) { RET(PM_ERR(E_SRCH)); return; }
    __atomic_fetch_or((u16 *)(G + ARG32(0) + 0x70), __builtin_bswap16(0x8000 >> ARG32(1)), __ATOMIC_SEQ_CST);
    wkl_wake();
    OK();
}
H(cellSpursWakeUp) { wkl_wake(); OK(); }
H(cellSpursShutdownWorkload) {
    Workload *w = wkl_find(ARG32(0), ARG32(1));
    if (!w) { RET(PM_ERR(E_SRCH)); return; }
    w->shutdown = 1;
    wkl_wake();
    OK();
}
H(cellSpursWaitForWorkloadShutdown) {
    Workload *w = wkl_find(ARG32(0), ARG32(1));
    if (!w) { RET(PM_ERR(E_SRCH)); return; }
    plat_mutex_lock(&lk);
    while (w->live) plat_cond_timedwait(&cv, &lk, 10000);
    plat_mutex_unlock(&lk);
    OK();
}
H(cellSpursRemoveWorkload) {
    Workload *w = wkl_find(ARG32(0), ARG32(1));
    if (!w) { RET(PM_ERR(E_SRCH)); return; }
    G[w->spurs + 0x80 + w->wid] = 0;
    __atomic_fetch_and((u32 *)(G + w->spurs + 0xB0), ~__builtin_bswap32(0x80000000u >> w->wid), __ATOMIC_SEQ_CST);
    w->used = 0;
    OK();
}
H(cellSpursSetExceptionEventHandler) { OK(); }

static void spurs_setup(u32 s, u32 spus, int two) {   // the fields of CellSpurs that SPU code and libraries read
    memset(G + s, 0, two ? 0x2000 : 0x1000);
    wr32(s + 0x60, 0xFFFFFFFF); wr32(s + 0x64, 0xFFFFFFFF); wr32(s + 0x68, 0xFFFFFFFF); wr32(s + 0x6C, 0xFFFFFFFF);   // workload flag
    G[s + 0x76] = (u8)spus;
    G[s + 0x77] = 0xFF;                      // no workload flag receiver
    wr32(s + 0xDA0, 1);
    wr32(s + 0xDA4, 0x330000);
}

static void bit_set(u32 addr, u32 id, int on) {   // 128-bit big-endian task bitsets in CellSpursTaskset
    u32 w = addr + 4 * (id / 32), m = 0x80000000u >> (id % 32);
    u32 v = rd32(w);
    wr32(w, on ? v | m : v & ~m);
}

static int task_syscall(SPUThread *s) {
    Task *t = s->owner;
    SPUContext *x = &s->ctx;
    u32 num = x->r[3].u32[3], arg = x->r[4].u32[3];
    switch (num & 0xF) {
    case 0: {   // exit
        u32 code = ls_rd32(x, 0x2FD0);
        LOGI("[spurs] task %u of taskset 0x%x exits, code 0x%x (%.2f ms)", t->id, t->taskset, code,
             (plat_usec() - t->t_create) / 1000.0);
        plat_mutex_lock(&lk);
        t->exit_code = code;
        t->finished = 1;
        if (t->exit_container) { wr32(t->exit_container, code); wr32(t->exit_container + 4, 1); }
        bit_set(t->taskset + 0x30, t->id, 0);   // enabled
        bit_set(t->taskset + 0x00, t->id, 0);   // running
        plat_cond_broadcast(&cv);
        plat_mutex_unlock(&lk);
        return 1;
    }
    case 1:     // yield
        plat_yield();
        x->r[3] = v_pref(0);
        return 0;
    case 2:     // wait signal
        plat_mutex_lock(&lk);
        while (!t->signal) plat_cond_wait(&cv, &lk);
        t->signal = 0;
        plat_mutex_unlock(&lk);
        x->r[3] = v_pref(0);
        return 0;
    case 3:     // poll: nothing else wants this SPU
        x->r[3] = v_pref(0);
        return 0;
    default:
        LOGE("[spurs] task %u: syscall %u (arg 0x%x) not supported", t->id, num, arg);
        x->r[3] = v_pref(0);
        return 0;
    }
}

static int task_stop(SPUThread *s, u32 code) {
    Task *t = s->owner;
    LOGE("[spurs] task %u of taskset 0x%x: stop 0x%x at LS 0x%x", t->id, t->taskset, code, s->ctx.pc - 4);
    return 1;
}

static void *task_main(void *arg) {
    Task *t = arg;
    SPUThread *s = t->spu;
    spu_run(s, s->ctx.pc);
    if (!t->finished) {
        LOGE("[spurs] task %u of taskset 0x%x ended without exiting (status 0x%x)", t->id, t->taskset, s->ctx.status);
        plat_mutex_lock(&lk);
        t->finished = 1;
        bit_set(t->taskset + 0x30, t->id, 0);
        plat_mutex_unlock(&lk);
    }
    spu_thread_free(s);
    plat_mutex_lock(&lk);
    t->ts->task[t->id] = NULL;   // the id can be used again; a join waits for this
    t->ts->live--;
    plat_cond_broadcast(&cv);
    plat_mutex_unlock(&lk);
    free(t);
    return NULL;
}

static s32 task_create(u32 taskset, u32 id_out, u32 elf, u32 context, const u8 *args16, const u8 *ls_pattern, u32 exit_container) {
    Taskset *ts = ts_find(taskset);
    if (!ts) return TASK_ERR(E_SRCH);
    if (elf & 15) return TASK_ERR(E_ALIGN);
    if (context) LOGW("[spurs] task context save area 0x%x ignored (tasks keep their own LS)", context);
    plat_mutex_lock(&lk);
    u32 id = 0;
    while (id < MAX_TASKS && ts->task[id]) id++;
    if (id == MAX_TASKS) { LOGW("[spurs] taskset 0x%x: all task slots in use", taskset); plat_mutex_unlock(&lk); return TASK_ERR(E_AGAIN); }
    Task *t = calloc(1, sizeof *t);
    t->ts = ts;
    ts->live++;
    t->taskset = taskset;
    t->id = id;
    t->elf = elf;
    t->exit_container = exit_container;
    t->t_create = plat_usec();
    memcpy(t->args, args16, 16);
    ts->task[id] = t;
    // CellSpursTaskset::task_info[id]
    u32 ti = taskset + 0x80 + 48 * id;
    memcpy(G + ti, args16, 16);
    wr64(ti + 0x10, elf);
    wr64(ti + 0x18, context);
    if (ls_pattern) memcpy(G + ti + 0x20, ls_pattern, 16);
    bit_set(taskset + 0x30, id, 1);   // enabled
    bit_set(taskset + 0x10, id, 1);   // ready
    plat_mutex_unlock(&lk);
    if (id_out) wr32(id_out, id);

    char name[48];
    snprintf(name, sizeof name, "task%u@%x", id, taskset);
    SPUThread *s = spu_thread_new(name);
    s->owner = t;
    s->syscall_addr = PM_SYSCALL_ADDR;
    s->on_syscall = task_syscall;
    s->on_stop = task_stop;
    t->spu = s;
    u32 entry;
    if (spu_load_elf(s, elf, &entry)) rt_fatal("SPURS task ELF at 0x%x has no compiled image", elf);
    // taskset context the task library reads (SpursTasksetContext at 0x2700)
    u8 *ls = s->ctx.ls;
    memcpy(ls + CTX, G + taskset, 0x80);                    // tempAreaTaskset
    memcpy(ls + 0x2780, G + ti, 0x30);                      // tempAreaTaskInfo
    // SpursKernelContext bits the task library checks (spurs @0x1C0, spuNum @0x1C8, moduleId "TK" @0x1E8: the
    // library's context check fails every queue/event call with 0x80410909 without it)
    ls_wr32(&s->ctx, 0x1C0, 0);
    ls_wr32(&s->ctx, 0x1C4, (u32)ts->spurs);
    ls_wr32(&s->ctx, 0x1DC, ts->wid);                       // wklCurrentId
    ls[0x1E8] = 'T';   // LS holds guest bytes in big-endian order, like G
    ls[0x1E9] = 'K';
    ls_wr32(&s->ctx, 0x27B8, 0);
    ls_wr32(&s->ctx, 0x27BC, taskset);                      // taskset (u64)
    ls_wr32(&s->ctx, 0x27C0, 0x100);                        // kernelMgmtAddr
    ls_wr32(&s->ctx, 0x27C4, PM_SYSCALL_ADDR);              // syscallAddr
    ls_wr32(&s->ctx, 0x27CC, 0);                            // spuNum
    ls_wr32(&s->ctx, 0x27D0, 0x1F);                         // dmaTagId
    ls_wr32(&s->ctx, 0x27D4, id);                           // taskId
    ls_wr32(&s->ctx, 0x2FB8, CTX);                          // tasksetMgmtAddr
    ls_wr32(&s->ctx, 0x2FBC, 0x3000);                       // guidAddr
    // start registers: r3 = task argument, r4 = { taskset args, spurs } (BE doublewords; the task library takes the
    // taskset argument from doubleword 0, e.g. spu_01 passes it to cellSpursEventFlagSet)
    SPUContext *x = &s->ctx;
    for (int i = 0; i < 128; i++) memset(&x->r[i], 0, 16);
    v128 a;
    for (int i = 0; i < 16; i++) a.u8[15 - i] = args16[i];
    x->r[3] = a;
    x->r[4].u64[1] = ts->args;
    x->r[4].u64[0] = ts->spurs;
    x->r[1] = v_pref(0x3FFD0);
    x->r[0] = v_pref(PM_SYSCALL_ADDR);   // returning from the entry point behaves like exit (r3 = 0)
    x->pc = entry;
    t->started = 1;
    bit_set(taskset + 0x00, id, 1);       // running
    LOGI("[spurs] task %u created in taskset 0x%x: elf 0x%x (%s) arg %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x",
         id, taskset, elf, s->img->name, args16[0], args16[1], args16[2], args16[3], args16[4], args16[5], args16[6], args16[7],
         args16[8], args16[9], args16[10], args16[11], args16[12], args16[13], args16[14], args16[15]);
    plat_thread th;              // from here on t belongs to the new thread
    if (plat_thread_create(&th, task_main, t, 4 << 20)) rt_fatal("cannot start SPU task thread");
    plat_thread_detach(th);
    return CELL_OK;
}

// ---------------------------------------------------------------- SPURS instance
H(_cellSpursAttributeInitialize) {   // (attr, nSpus, spuPriority, ppuPriority, exitIfNoWork)
    u32 a = ARG32(0);
    memset(G + a, 0, 512);
    wr32(a + 0, 1);
    wr32(a + 4, 0x330000);
    wr32(a + 8, ARG32(1));
    wr32(a + 0xC, ARG32(2));
    wr32(a + 0x10, ARG32(3));
    G[a + 0x14] = (u8)ARG32(4);
    OK();
}
H(cellSpursAttributeSetNamePrefix) { OK(); }
H(cellSpursAttributeEnableSpuPrintfIfAvailable) { OK(); }
H(cellSpursAttributeSetSpuThreadGroupType) { OK(); }
H(cellSpursAttributeEnableSystemWorkload) { OK(); }
H(cellSpursAttributeSetMemoryContainerForSpuThread) { OK(); }
H(cellSpursInitializeWithAttribute) {
    spurs_setup(ARG32(0), rd32(ARG32(1) + 8), 0);
    LOGI("[spurs] instance at 0x%x (%u SPUs)", ARG32(0), rd32(ARG32(1) + 8));
    OK();
}
H(cellSpursInitializeWithAttribute2) { cellSpursInitializeWithAttribute(c); }
H(cellSpursInitialize) { spurs_setup(ARG32(0), ARG32(1), 0); LOGI("[spurs] instance at 0x%x (%u SPUs)", ARG32(0), ARG32(1)); OK(); }
H(cellSpursFinalize) { OK(); }
H(cellSpursGetNumSpuThread) { if (ARG32(1)) wr32(ARG32(1), 6); OK(); }
H(cellSpursGetSpuThreadGroupId) { if (ARG32(1)) wr32(ARG32(1), 0x1000); OK(); }
H(cellSpursGetSpuThreadId) { if (ARG32(2)) wr32(ARG32(2), 0); OK(); }
H(cellSpursSetMaxContention) { OK(); }
H(cellSpursSetPriorities) { OK(); }

H(cellSpursAttachLv2EventQueue) {    // (spurs, queue, u8 *port, isDynamic)
    u32 q = ARG32(1), pp = ARG32(2);
    u32 port = 0;
    if (ARG32(3)) {
        for (port = 0x10; port < 64 && !spu_port_free(port); port++) {}
        if (port == 64) { RET(SPURS_ERR(E_AGAIN)); return; }
        G[pp] = (u8)port;
    } else {
        port = G[pp];
    }
    spu_port_connect(port, q);
    LOGI("[spurs] event queue %u attached to SPU port %u", q, port);
    OK();
}
H(cellSpursDetachLv2EventQueue) { spu_port_disconnect(ARG32(1) & 0xFF); OK(); }

// ---------------------------------------------------------------- event flags (PPU side)
// CellSpursEventFlag: events u16 @0, spuTaskPendingRecv @2, spuTaskUsedWaitSlots @8, spuTaskWaitMode @0xA (1 = AND), isIwl @0xD,
// direction @0xE, clearMode @0xF, spuTaskWaitMask u16[16] @0x10, pendingRecvTaskEvents u16[16] @0x30, waitingTaskId u8[16] @0x50,
// waitingTaskWklId u8[16] @0x60, addr u64 @0x70 (taskset, or the SPURS instance if isIwl). Slot i is bit 0x8000 >> i.
// A PPU waiter polls instead of filling ppuWaitMask (@4); a waiting SPU task sleeps until the setter signals it.
static s32 send_signal(u32 taskset, u32 id);

H(_cellSpursEventFlagInitialize) {   // (spurs, taskset, flag, clearMode, direction)
    u32 f = ARG32(2);
    memset(G + f, 0, 128);
    G[f + 0xD] = ARG32(1) == 0;
    G[f + 0xE] = (u8)ARG32(4);
    G[f + 0xF] = (u8)ARG32(3);
    wr64(f + 0x70, ARG32(1) ? ARG32(1) : ARG32(0));
    OK();
}
H(cellSpursEventFlagAttachLv2EventQueue) { OK(); }
H(cellSpursEventFlagDetachLv2EventQueue) { OK(); }
H(cellSpursEventFlagSet) {
    u32 f = ARG32(0);
    u16 wake = 0, clear = 0;
    spu_line_lock();
    u16 ev = rd16(f) | (u16)ARG32(1), slots = rd16(f + 8) & ~rd16(f + 2), and_mode = rd16(f + 0xA);
    for (u32 i = 0; i < 16; i++) {
        u16 bit = 0x8000 >> i;
        if (!(slots & bit)) continue;
        u16 want = rd16(f + 0x10 + 2 * i), got = ev & want;
        if (got != want && ((and_mode & bit) || !got)) continue;
        wr16(f + 0x30 + 2 * i, got);
        wake |= bit;
        clear |= got;
    }
    wr16(f, G[f + 0xF] == 0 ? ev & ~clear : ev);
    if (wake) wr16(f + 2, rd16(f + 2) | wake);
    spu_line_unlock();
    for (u32 i = 0; i < 16; i++) {
        if (!(wake & (0x8000 >> i))) continue;
        u32 ts = (u32)rd64(f + 0x70);
        if (G[f + 0xD]) ts = ts_by_wid(ts, G[f + 0x60 + i]);
        send_signal(ts, G[f + 0x50 + i]);
    }
    plat_mutex_lock(&lk);
    plat_cond_broadcast(&cv);
    plat_mutex_unlock(&lk);
    OK();
}
H(cellSpursEventFlagClear) {
    spu_line_lock();
    wr16(ARG32(0), rd16(ARG32(0)) & ~(u16)ARG32(1));
    spu_line_unlock();
    OK();
}
static s32 ef_wait(u32 f, u32 pmask, u32 mode, int block) {   // mode: 0 OR, 1 AND
    u16 want = rd16(pmask);
    for (;;) {
        spu_line_lock();
        u16 ev = rd16(f), got = ev & want;
        int hit = got == want || (mode == 0 && got);
        if (hit && G[f + 0xF] == 0) wr16(f, ev & ~got);   // CELL_SPURS_EVENT_FLAG_CLEAR_AUTO
        spu_line_unlock();
        if (hit) { wr16(pmask, got); return CELL_OK; }
        if (!block) return TASK_ERR(E_BUSY);
        plat_mutex_lock(&lk);
        plat_cond_timedwait(&cv, &lk, 1000);
        plat_mutex_unlock(&lk);
    }
}
H(cellSpursEventFlagWait) { RET(ef_wait(ARG32(0), ARG32(1), ARG32(2), 1)); }
H(cellSpursEventFlagTryWait) { RET(ef_wait(ARG32(0), ARG32(1), ARG32(2), 0)); }
H(cellSpursEventFlagGetDirection) { wr32(ARG32(1), G[ARG32(0) + 0xE]); OK(); }
H(cellSpursEventFlagGetClearMode) { wr32(ARG32(1), G[ARG32(0) + 0xF]); OK(); }

// ---------------------------------------------------------------- tasksets
H(_cellSpursTasksetAttributeInitialize) {   // (attr, revision, sdk, u64 args, priority*, maxContention)
    u32 a = ARG32(0);
    memset(G + a, 0, 512);
    wr32(a + 0, ARG32(1));
    wr32(a + 4, ARG32(2));
    wr64(a + 8, ARG(3));
    if (ARG32(4)) memcpy(G + a + 0x10, G + ARG32(4), 8);
    wr32(a + 0x18, ARG32(5));
    wr32(a + 0x20, 0x1900);
    OK();
}
H(cellSpursTasksetAttributeSetName) { wr32(ARG32(0) + 0x1C, ARG32(1)); OK(); }
H(cellSpursTasksetAttributeSetTasksetSize) { wr32(ARG32(0) + 0x20, ARG32(1)); OK(); }
H(cellSpursTasksetAttributeEnableClearLS) { wr32(ARG32(0) + 0x24, ARG32(1)); OK(); }

static s32 taskset_create(u32 spurs, u32 ts, u64 args, u32 size, u32 name) {
    if (!ts) return TASK_ERR(E_NULL);
    if (ts & 127) return TASK_ERR(E_ALIGN);
    memset(G + ts, 0, size < 0x1900 ? 0x1900 : size);
    wr64(ts + 0x60, spurs);
    wr64(ts + 0x68, args);
    wr32(ts + 0x1890, size);
    plat_mutex_lock(&lk);
    Taskset *t = ts_find(ts);                  // engines recreate a taskset in the same memory every frame
    if (t && t->live) { t->addr = 0; t = NULL; }   // old tasks still running: they keep the old one
    if (!t) {
        for (t = tasksets; t && (t->addr || t->live); t = t->next) {}
        if (!t) {
            t = calloc(1, sizeof *t);
            t->next = tasksets;
            tasksets = t;
        }
    }
    t->addr = 0;
    u32 used = wids_used(spurs);
    t->addr = ts;
    t->spurs = spurs;
    t->args = args;
    t->shutdown = 0;
    t->wid = used != ~0u ? __builtin_ctz(~used) : 0;
    wr32(ts + 0x74, t->wid);
    plat_mutex_unlock(&lk);
    static u64 last_create;
    u64 now = plat_usec();
    LOGI("[spurs] taskset 0x%x \"%s\" created (args 0x%llx, %.1f ms since the last one)", ts, name ? rdstr(name) : "",
         (unsigned long long)args, last_create ? (now - last_create) / 1000.0 : 0.0);
    last_create = now;
    return CELL_OK;
}
H(cellSpursCreateTasksetWithAttribute) {
    u32 a = ARG32(2);
    RET(taskset_create(ARG32(0), ARG32(1), rd64(a + 8), rd32(a + 0x20), rd32(a + 0x1C)));
}
H(cellSpursCreateTasksetWithAttribute2) { cellSpursCreateTasksetWithAttribute(c); }
H(cellSpursCreateTaskset) { RET(taskset_create(ARG32(0), ARG32(1), ARG(2), 0x1900, 0)); }
H(cellSpursShutdownTaskset) {
    Taskset *t = ts_find(ARG32(0));
    if (t) t->shutdown = 1;
    OK();
}
H(cellSpursJoinTaskset) {
    Taskset *t = ts_find(ARG32(0));
    if (!t) { OK(); return; }
    plat_mutex_lock(&lk);
    for (int i = 0; i < MAX_TASKS; i++) {
        while (t->task[i]) {
            if (!plat_cond_timedwait(&cv, &lk, 2000000)) continue;
            LOGW("[spurs] join of taskset 0x%x still waiting for task %u", t->addr, i);
        }
    }
    plat_mutex_unlock(&lk);
    OK();
}
H(cellSpursGetTasksetId) { if (ARG32(1)) wr32(ARG32(1), rd32(ARG32(0) + 0x74)); OK(); }
H(cellSpursTasksetGetSpursAddress) { wr32(ARG32(1), (u32)rd64(ARG32(0) + 0x60)); OK(); }

// ---------------------------------------------------------------- tasks (PPU side)
// our CellSpursTaskAttribute layout: elf @0x10, context @0x14, sizeContext @0x18, exitCode container @0x1C,
// lsPattern @0x20 (16), argument @0x30 (16)
H(_cellSpursTaskAttributeInitialize) {   // (attr, revision, sdk, elf, context, argument*)
    u32 a = ARG32(0);
    LOGD("[spurs] task attribute init: r3..r10 = %x %x %x %x %x %x %x %x", ARG32(0), ARG32(1), ARG32(2), ARG32(3), ARG32(4),
         ARG32(5), ARG32(6), ARG32(7));
    for (int k = 4; k < 8; k++) {
        u32 p = ARG32(k);
        if (p >= 0x10000 && p < 0xF0000000u)
            LOGD("[spurs]   *r%d: %08x %08x %08x %08x  %08x %08x %08x %08x", 3 + k, rd32(p), rd32(p + 4), rd32(p + 8), rd32(p + 12),
                 rd32(p + 16), rd32(p + 20), rd32(p + 24), rd32(p + 28));
    }
    memset(G + a, 0, 256);
    wr32(a + 0, ARG32(1));
    wr32(a + 4, ARG32(2));
    wr32(a + 0x10, ARG32(3));
    wr32(a + 0x14, ARG32(4));
    // observed call: r7 = context (0 here), r8 = CellSpursTaskArgument* (r9/r10 hold unrelated values)
    if (ARG32(5)) memcpy(G + a + 0x30, G + ARG32(5), 16);
    OK();
}
H(cellSpursTaskAttributeSetExitCodeContainer) { wr32(ARG32(0) + 0x1C, ARG32(1)); OK(); }
H(cellSpursCreateTaskWithAttribute) {    // (taskset, id*, attr)
    u32 a = ARG32(2);
    RET(task_create(ARG32(0), ARG32(1), rd32(a + 0x10), rd32(a + 0x14), G + a + 0x30, G + a + 0x20, rd32(a + 0x1C)));
}
H(cellSpursCreateTask) {                 // (taskset, id*, elf, context, size, lsPattern*, argument*)
    static const u8 zero[16];
    RET(task_create(ARG32(0), ARG32(1), ARG32(2), ARG32(3), ARG32(6) ? G + ARG32(6) : zero, ARG32(5) ? G + ARG32(5) : NULL, 0));
}
H(cellSpursTaskExitCodeInitialize) { memset(G + ARG32(0), 0, 128); OK(); }
H(cellSpursTaskExitCodeGet) {            // (container, code*)
    u32 e = ARG32(0);
    plat_mutex_lock(&lk);
    while (!rd32(e + 4)) plat_cond_timedwait(&cv, &lk, 1000);
    plat_mutex_unlock(&lk);
    if (ARG32(1)) wr32(ARG32(1), rd32(e));
    OK();
}
H(cellSpursTaskExitCodeTryGet) {
    u32 e = ARG32(0);
    if (!rd32(e + 4)) { RET(TASK_ERR(E_BUSY)); return; }
    if (ARG32(1)) wr32(ARG32(1), rd32(e));
    OK();
}
static s32 send_signal(u32 taskset, u32 id) {
    Taskset *t = ts_find(taskset);
    if (!t || id >= MAX_TASKS || !t->task[id]) {
        LOGW("[spurs] signal to unknown task %u of taskset 0x%x", id, taskset);
        return TASK_ERR(E_SRCH);
    }
    plat_mutex_lock(&lk);
    t->task[id]->signal = 1;
    bit_set(t->addr + 0x40, id, 1);
    plat_cond_broadcast(&cv);
    plat_mutex_unlock(&lk);
    return CELL_OK;
}
H(cellSpursSendSignal) { RET(send_signal(ARG32(0), ARG32(1))); }   // (taskset, id)

// ---------------------------------------------------------------- LFQueue (CellSyncLFQueue layout, PPU -> SPU)
// Ported from RPCS3's cellSync (GetPushPointer / CompletePushPointer). The SPU side pops with its own library
// code through lock-line atomics; a task that finds the queue empty records its id in m_hs1[] and waits for a
// signal, which CompletePushPointer sends to (m_eaSignal = taskset, id).
// Offsets: pop1 {h1,h2,h3,h4} @0, push1 {h5,h6,h7,h8} @8, size @0x10, depth @0x14, buffer @0x18, bs @0x20,
// direction @0x24, v1 @0x28, init @0x2C, push2 @0x30, hs1[15] @0x32, pop2 @0x50, hs2[15] @0x52,
// eaSignal @0x70, v2 @0x78, eq_id @0x7C.
static u16 be16(const void *p) { u16 v; memcpy(&v, p, 2); return __builtin_bswap16(v); }
static void put16(void *p, u16 v) { v = __builtin_bswap16(v); memcpy(p, &v, 2); }

static s32 lfq_init(u32 owner, u32 q, u32 buf, u32 size, u32 depth, u32 dir) {
    if (!q || (size && !buf)) return TASK_ERR(E_NULL);
    if (size > 0x4000 || (size & 15) || !depth || depth > 0x7FFF || dir > 3) return TASK_ERR(E_INVAL);
    if ((q & 127) || (buf & 15)) return TASK_ERR(E_ALIGN);
    u16 h3 = rd16(q + 4), h7 = rd16(q + 12);
    memset(G + q, 0, 128);
    wr32(q + 0x10, size);
    wr32(q + 0x14, depth);
    wr64(q + 0x18, buf);
    wr32(q + 0x24, dir);
    wr64(q + 0x70, owner);
    if (dir == 3) {
        wr64(q + 0x18, buf | 1);
        G[q + 0x20] = G[q + 0x21] = 0xFF;
        wr32(q + 0x28, 0xFFFFFFFF);
        wr16(q + 0x30, 0xFFFF);
        wr16(q + 0x50, 0xFFFF);
    } else {
        wr16(q + 4, h3);
        wr16(q + 12, h7);
        wr32(q + 0x20, 0xFFFFFFFF);
    }
    LOGI("[spurs] LFQueue 0x%x: %u x 0x%x bytes at 0x%x, direction %u, owner 0x%x", q, depth, size, buf, dir, owner);
    return CELL_OK;
}

static s32 lfq_get_push_pointer(u32 q, s32 *pos, int blocking) {
    const s32 depth = (s32)rd32(q + 0x14);
    u64 *p1 = (u64 *)(G + q + 8);
    for (;;) {
        u64 old = __atomic_load_n(p1, __ATOMIC_SEQ_CST), nw = old;
        u8 *b = (u8 *)&nw;
        s32 h8 = (s16)be16(b + 6);
        s32 used = h8 - be16(G + q);   // pop1.h1
        if (used < 0) used += depth * 2;
        if (used < depth) {
            *pos = h8;
            put16(b + 6, (u16)(h8 + 1 >= depth * 2 ? 0 : h8 + 1));
            if (__atomic_compare_exchange_n(p1, &old, nw, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return CELL_OK;
            continue;
        }
        if (!blocking) return TASK_ERR(E_AGAIN);
        plat_usleep(20);   // full: the SPU consumers free a slot
    }
}

static s32 lfq_complete_push_pointer(u32 q, s32 pointer) {
    const s32 depth = (s32)rd32(q + 0x14);
    u16 *p2 = (u16 *)(G + q + 0x30);
    u32 *p3 = (u32 *)(G + q + 8);
    for (;;) {
        u16 old2 = __atomic_load_n(p2, __ATOMIC_SEQ_CST), nw2 = old2;
        u32 old3 = __atomic_load_n(p3, __ATOMIC_SEQ_CST), nw3 = old3;
        u16 pack = be16(&old2);
        s32 h5 = be16((u8 *)&old3), h6 = be16((u8 *)&old3 + 2);
        s32 var1 = pointer - h5;
        if (var1 < 0) var1 += depth * 2;
        s32 var2 = (s32)(s16)rd16(q + 6) - rd16(q);   // pop1.h4 - pop1.h1
        if (var2 < 0) var2 += depth * 2;
        s32 var9_ = 15 - var1;
        var9_ = (var9_ & 0x30) ? 0 : 1 << var9_;
        u16 inv = (u16)~(var9_ | h6);
        s32 var9 = inv ? __builtin_clz((u32)inv) - 16 : 16;
        s32 var5 = h6 | var9_;
        var5 = (var9 & 0x30) ? 0 : var5 << var9;
        s32 var3 = h5 + var9;
        if (var3 >= depth * 2) var3 -= depth * 2;
        s32 var4 = ((pack >> 10) & 0x1F) - ((pack >> 5) & 0x1F);
        if (var4 < 0) var4 += 0x1E;
        u32 var6;
        if (var2 + var4 <= 15 && ((pack >> 10) & 0x1F) != (pack & 0x1F)) {
            s32 var11 = (pack >> 10) & 0x1F;
            if (var11 >= 15) var11 -= 15;
            u16 var12 = (pack >> 10) & 0x1F;
            var12 = var12 == 0x1D ? 0 : (u16)((var12 + 1) << 10);
            put16(&nw2, (u16)((pack & 0x83FF) | var12));
            var6 = rd16(q + 0x32 + 2 * var11);
        } else {
            var6 = 0xFFFFFFFF;
        }
        put16((u8 *)&nw3, (u16)var3);
        put16((u8 *)&nw3 + 2, (u16)var5);
        if (!__atomic_compare_exchange_n(p2, &old2, nw2, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) continue;
        if (var6 != 0xFFFFFFFF) {
            if (!__atomic_compare_exchange_n(p3, &old3, nw3, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                LOGE("[spurs] LFQueue 0x%x: push3 changed while signalling", q);
            u32 owner = (u32)rd64(q + 0x70), ts = ts_find(owner) ? owner : ts_by_wid(owner, var6 >> 8);
            return send_signal(ts, var6 & 0xFF);      // the SPU library records (workload id << 8) | task id
        }
        u16 now = be16(G + q + 0x30);
        if ((now & 0x1F) == ((now >> 10) & 0x1F) &&
            __atomic_compare_exchange_n(p3, &old3, nw3, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            return CELL_OK;
    }
}

H(_cellSpursLFQueueInitialize) {   // (tasksetOrSpurs, queue, buffer, size, depth, direction)
    RET(lfq_init(ARG32(0), ARG32(1), ARG32(2), ARG32(3), ARG32(4), ARG32(5)));
}
H(cellSpursLFQueueAttachLv2EventQueue) { OK(); }   // a full queue is waited out by polling instead
H(cellSpursLFQueueDetachLv2EventQueue) { OK(); }
H(cellSpursLFQueueGetTasksetAddress) { if (ARG32(1)) wr32(ARG32(1), (u32)rd64(ARG32(0) + 0x70)); OK(); }
H(_cellSpursLFQueuePushBody) {     // (queue, buffer, isBlocking)
    u32 q = ARG32(0), src = ARG32(1);
    if (rd32(q + 0x24) != 2) { LOGE("[spurs] LFQueue 0x%x: push on direction %u not supported", q, rd32(q + 0x24)); RET(TASK_ERR(E_INVAL)); return; }
    s32 pos;
    s32 rc = lfq_get_push_pointer(q, &pos, ARG32(2) != 0);
    if (rc) { RET(rc); return; }
    s32 depth = (s32)rd32(q + 0x14), size = (s32)rd32(q + 0x10);
    u32 dst = ((u32)rd64(q + 0x18) & ~1u) + size * (pos >= depth ? pos - depth : pos);
    memcpy(G + dst, G + src, size);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    RET(lfq_complete_push_pointer(q, pos));
}

void spurs_register(void) {
    plat_mutex_init(&lk);
    plat_cond_init(&cv);
    spu_rt_init();
#define D(n) hle_def(#n, n)
    D(_cellSpursAttributeInitialize); D(cellSpursAttributeSetNamePrefix); D(cellSpursAttributeEnableSpuPrintfIfAvailable);
    D(cellSpursAttributeSetSpuThreadGroupType); D(cellSpursAttributeEnableSystemWorkload);
    D(cellSpursAttributeSetMemoryContainerForSpuThread); D(cellSpursInitializeWithAttribute);
    D(cellSpursInitializeWithAttribute2); D(cellSpursInitialize); D(cellSpursFinalize); D(cellSpursGetNumSpuThread);
    D(cellSpursGetSpuThreadGroupId); D(cellSpursGetSpuThreadId); D(cellSpursSetMaxContention); D(cellSpursSetPriorities);
    D(cellSpursAttachLv2EventQueue); D(cellSpursDetachLv2EventQueue);
    D(_cellSpursEventFlagInitialize); D(cellSpursEventFlagAttachLv2EventQueue); D(cellSpursEventFlagDetachLv2EventQueue);
    D(cellSpursEventFlagSet); D(cellSpursEventFlagClear); D(cellSpursEventFlagWait); D(cellSpursEventFlagTryWait);
    D(cellSpursEventFlagGetDirection); D(cellSpursEventFlagGetClearMode);
    D(_cellSpursTasksetAttributeInitialize); D(cellSpursTasksetAttributeSetName); D(cellSpursTasksetAttributeSetTasksetSize);
    D(cellSpursTasksetAttributeEnableClearLS); D(cellSpursCreateTasksetWithAttribute); D(cellSpursCreateTasksetWithAttribute2);
    D(cellSpursCreateTaskset); D(cellSpursShutdownTaskset); D(cellSpursJoinTaskset); D(cellSpursGetTasksetId);
    D(cellSpursTasksetGetSpursAddress);
    D(_cellSpursTaskAttributeInitialize); D(cellSpursTaskAttributeSetExitCodeContainer); D(cellSpursCreateTaskWithAttribute);
    D(cellSpursCreateTask); D(cellSpursTaskExitCodeInitialize); D(cellSpursTaskExitCodeGet); D(cellSpursTaskExitCodeTryGet);
    D(cellSpursSendSignal);
    D(_cellSpursLFQueueInitialize); D(cellSpursLFQueueAttachLv2EventQueue); D(cellSpursLFQueueDetachLv2EventQueue);
    D(cellSpursLFQueueGetTasksetAddress); D(_cellSpursLFQueuePushBody);
    D(_cellSpursWorkloadAttributeInitialize); D(cellSpursWorkloadAttributeSetName); D(cellSpursAddWorkloadWithAttribute);
    D(cellSpursSendWorkloadSignal); D(cellSpursWakeUp); D(cellSpursShutdownWorkload); D(cellSpursWaitForWorkloadShutdown);
    D(cellSpursRemoveWorkload); D(cellSpursSetExceptionEventHandler);
#undef D
}
