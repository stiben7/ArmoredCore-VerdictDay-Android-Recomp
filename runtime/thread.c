// PPU threads: one host thread per guest thread, each with its own PPUContext, guest stack and TLS.
#include "rt.h"
#include <setjmp.h>
#include <stdlib.h>

struct PPUThread {
    PPUContext ctx;
    u64 id;
    u32 entry_opd;
    u64 arg;
    u32 stack, stack_size;
    u32 tls;
    s32 prio;
    int joinable, done;
    u64 status;
    char name[32];
    jmp_buf exit_jb;
    plat_thread host;
    plat_mutex lock;
    plat_cond cv;
};

#define MAX_THREADS 256
static PPUThread *threads[MAX_THREADS];
static plat_mutex tlock;
static int tinit;
static _Thread_local PPUThread *cur;
static u64 next_id = 0x01000000;

u32 g_tls_image, g_tls_filesz, g_tls_memsz;
static u32 tls_area;

PPUThread *thread_current(void) { return cur; }

// crash report: guest registers and the PPC64 stack back-chain (saved LR at sp+16 of the caller frame)
static void crash_dump(void) {
    PPUThread *t = cur;
    if (!t) return;
    PPUContext *c = &t->ctx;
    fprintf(stderr, "guest thread %s: lr 0x%llx ctr 0x%llx cia 0x%x\n", t->name, (unsigned long long)c->lr,
            (unsigned long long)c->ctr, c->cia);
    for (int i = 0; i < 32; i += 4)
        fprintf(stderr, "  r%-2d %016llx %016llx %016llx %016llx\n", i, (unsigned long long)c->r[i], (unsigned long long)c->r[i + 1],
                (unsigned long long)c->r[i + 2], (unsigned long long)c->r[i + 3]);
    u32 sp = (u32)c->r[1];
    fprintf(stderr, "  back-chain:");
    for (int i = 0; i < 24 && sp >= AREA_STACK_BASE && sp < AREA_STACK_BASE + AREA_STACK_SIZE; i++) {
        u32 next = (u32)rd64(sp);
        if (next <= sp) break;
        fprintf(stderr, " 0x%x", (u32)rd64(next + 16));
        sp = next;
    }
    fprintf(stderr, "\n");
    // ACVD_DUMP=addr[,addr...]: 64 bytes at each guest address; "*addr" dumps what the word at addr points to
    const char *d = getenv("ACVD_DUMP");
    while (d && *d) {
        int deref = *d == '*';
        char *end;
        u32 a = (u32)strtoul(d + deref, &end, 16);
        if (deref) a = rd32(a);
        fprintf(stderr, "  dump 0x%08x:", a);
        for (int i = 0; i < 64; i += 4) fprintf(stderr, "%s%08x", i % 16 ? " " : "\n    ", rd32(a + i));
        fprintf(stderr, "\n");
        d = *end == ',' ? end + 1 : end;
        if (end == d + 0 && *d != ',' && *d) break;
    }
}
static void watch_where(void) {   // ACVD_WATCH hit: who wrote it
    PPUThread *t = cur;
    if (!t) { fprintf(stderr, "  (not a guest PPU thread)\n"); return; }
    PPUContext *c = &t->ctx;
    fprintf(stderr, "  by %s: cia 0x%x lr 0x%llx r3 0x%llx r4 0x%llx, back-chain:", t->name, c->cia, (unsigned long long)c->lr,
            (unsigned long long)c->r[3], (unsigned long long)c->r[4]);
    u32 sp = (u32)c->r[1];
    for (int i = 0; i < 10 && sp >= AREA_STACK_BASE && sp < AREA_STACK_BASE + AREA_STACK_SIZE; i++) {
        u32 next = (u32)rd64(sp);
        if (next <= sp) break;
        fprintf(stderr, " 0x%x", (u32)rd64(next + 16));
        sp = next;
    }
    fprintf(stderr, "\n");
}
extern void (*plat_crash_hook)(void);
extern void (*plat_watch_hook)(void);
__attribute__((constructor)) static void crash_hook_init(void) { plat_crash_hook = crash_dump; plat_watch_hook = watch_where; }
u64 thread_id(PPUThread *t) { return t ? t->id : 0; }

extern PPUContext *volatile g_trace_ctx;
void ppu_trace_dump(const char *path);
void thread_trace_main(u32 ms, const char *path) {   // record the main thread's indirect calls for a while
    g_trace_ctx = &threads[0]->ctx;
    plat_usleep(ms * 1000);
    g_trace_ctx = NULL;
    plat_usleep(100000);
    ppu_trace_dump(path);
}

// call chains of all live guest threads (read while they run, so a frame may be torn)
void thread_dump_all(void) {
    for (int k = 0; k < MAX_THREADS; k++) {
        PPUThread *t = threads[k];
        if (!t || t->done) continue;
        char b[700];
        int n = snprintf(b, sizeof b, "[dump] %s (0x%llx) lr 0x%llx:", t->name, (unsigned long long)t->id, (unsigned long long)t->ctx.lr);
        u32 sp = (u32)t->ctx.r[1];
        for (int i = 0; i < 40 && n < 680 && sp >= AREA_STACK_BASE && sp < AREA_STACK_BASE + AREA_STACK_SIZE - 32; i++) {
            u32 next = (u32)rd64(sp);
            if (next <= sp || next - sp > 0x100000) break;
            n += snprintf(b + n, sizeof b - n, " %x", (u32)rd64(next + 16));
            sp = next;
        }
        LOGW("%s", b);
    }
}

static void tinit_once(void) {
    if (!tinit) { plat_mutex_init(&tlock); tinit = 1; }
}

// TLS block: 0x30-byte system area, then the TLS image; r13 = block + 0x7030.
u32 tls_alloc_for_thread(void) {
    if (!g_tls_memsz) return 0;
    u32 size = g_tls_memsz + 0x30;
    u32 a = mem_alloc(0, size, 0x80);
    memset(G + a, 0, 0x30);
    memcpy(G + a + 0x30, G + g_tls_image, g_tls_filesz);
    (void)tls_area;
    return a;
}

static void *thread_main(void *p) {
    PPUThread *t = p;
    cur = t;
    PPUContext *c = &t->ctx;
    if (!setjmp(t->exit_jb)) {
        u32 code = rd32(t->entry_opd);
        LOGI("[thread] %s (0x%llx) start entry 0x%x arg 0x%llx", t->name, (unsigned long long)t->id, code, (unsigned long long)t->arg);
        c->lr = 0;
        ppu_call(c, code);
        t->status = c->r[3];
    }
    LOGI("[thread] %s (0x%llx) exit 0x%llx", t->name, (unsigned long long)t->id, (unsigned long long)t->status);
    plat_mutex_lock(&t->lock);
    t->done = 1;
    plat_cond_broadcast(&t->cv);
    plat_mutex_unlock(&t->lock);
    return NULL;
}

static PPUThread *new_thread(u32 entry_opd, u64 arg, s32 prio, u32 stack_size, const char *name) {
    tinit_once();
    PPUThread *t = calloc(1, sizeof *t);
    plat_mutex_init(&t->lock);
    plat_cond_init(&t->cv);
    t->entry_opd = entry_opd;
    t->arg = arg;
    t->prio = prio;
    if (stack_size < 0x4000) stack_size = 0x4000;
    stack_size = (stack_size + 0xFFF) & ~0xFFFu;
    t->stack = mem_alloc(2, stack_size, 0x1000);
    t->stack_size = stack_size;
    snprintf(t->name, sizeof t->name, "%s", name ? name : "");
    PPUContext *c = &t->ctx;
    c->thread = t;
    c->r[1] = t->stack + stack_size - 0x70;
    c->r[2] = entry_opd ? rd32(entry_opd + 4) : 0;
    c->r[3] = arg;
    t->tls = tls_alloc_for_thread();
    if (t->tls) c->r[13] = t->tls + 0x7030;
    c->vscr = 0x10000;  // NJ
    plat_mutex_lock(&tlock);
    t->id = next_id++;
    for (int i = 0; i < MAX_THREADS; i++) if (!threads[i]) { threads[i] = t; break; }
    plat_mutex_unlock(&tlock);
    return t;
}

// Give a host-created thread (RSX, vblank, audio, aio workers) a guest context so it can run guest callbacks.
PPUContext *thread_attach(const char *name) {
    PPUThread *t = new_thread(0, 0, 1001, 0x10000, name);
    cur = t;
    return &t->ctx;
}

u32 thread_create(PPUContext *parent, u32 entry_opd, u64 arg, s32 prio, u32 stack, u64 flags, const char *name, u64 *id_out) {
    PPUThread *t = new_thread(entry_opd, arg, prio, stack, name);
    t->joinable = (flags & 1) != 0;
    *id_out = t->id;
    if (plat_thread_create(&t->host, thread_main, t, 16 << 20)) return CELL_EAGAIN;
    return CELL_OK;
}

_Noreturn void thread_exit(PPUContext *c, u64 status) {
    PPUThread *t = c->thread;
    t->status = status;
    longjmp(t->exit_jb, 1);
}

int thread_join(u64 id, u64 *status) {
    PPUThread *t = NULL;
    plat_mutex_lock(&tlock);
    for (int i = 0; i < MAX_THREADS; i++) if (threads[i] && threads[i]->id == id) t = threads[i];
    plat_mutex_unlock(&tlock);
    if (!t) return CELL_ESRCH;
    plat_mutex_lock(&t->lock);
    while (!t->done) plat_cond_wait(&t->cv, &t->lock);
    plat_mutex_unlock(&t->lock);
    if (status) *status = t->status;
    return CELL_OK;
}

typedef struct { PPUThread *t; u64 args[8]; int nargs; } MainStart;

static void *main_thread(void *p) {
    MainStart *m = p;
    PPUThread *t = m->t;
    cur = t;
    PPUContext *c = &t->ctx;
    for (int i = 0; i < m->nargs; i++) c->r[3 + i] = m->args[i];
    c->r[11] = t->entry_opd;
    c->r[12] = g_proc_malloc_pagesize;
    if (!setjmp(t->exit_jb)) {
        u32 code = rd32(t->entry_opd);
        LOGW("[main] entry 0x%x toc 0x%llx", code, (unsigned long long)c->r[2]);
        c->lr = 0;
        ppu_call(c, code);
        t->status = c->r[3];
    }
    LOGW("[main] returned 0x%llx", (unsigned long long)t->status);
    return NULL;
}

void thread_run_main(u32 entry_opd, u32 toc, u64 *args, int nargs) {
    PPUThread *t = new_thread(entry_opd, 0, g_proc_stacksize ? 1001 : 1001, g_proc_stacksize, "main_thread");
    t->ctx.r[2] = toc;
    // argv = {"/dev_bdvd/PS3_GAME/USRDIR/EBOOT.BIN", NULL} (u64 entries, as lv2 passes them), envp = {NULL}
    static const char *arg0 = "/dev_bdvd/PS3_GAME/USRDIR/EBOOT.BIN";
    u32 top = (u32)t->ctx.r[1] + 0x70;
    u32 str = (top - 0x40) & ~0xFu;
    u32 vec = str - 0x20;
    wrstr(str, arg0);
    wr64(vec, str);
    wr64(vec + 8, 0);
    wr64(vec + 16, 0);
    t->ctx.r[1] = (vec - 0x80) & ~0xFull;
    static MainStart m;
    m.t = t;
    m.nargs = nargs;
    for (int i = 0; i < nargs; i++) m.args[i] = args[i];
    m.args[0] = 1;          // argc
    m.args[1] = vec;        // argv
    m.args[2] = vec + 16;   // envp
    m.args[3] = 0;          // envc
    m.args[4] = t->id;
    t->entry_opd = entry_opd;
    plat_thread_create(&t->host, main_thread, &m, 64 << 20);
    plat_thread_join(t->host);
}
