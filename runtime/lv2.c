// lv2 kernel syscalls (the subset the game issues with `sc`) and the kernel objects behind them.
// All kernel objects share one lock; each object has its own condition variable.
#include "rt.h"
#include <stdlib.h>

plat_mutex klock;
static int kinit;

typedef enum { O_FREE, O_MUTEX, O_COND, O_SEMA, O_RWLOCK, O_EQUEUE, O_EPORT, O_LWMUTEX, O_LWCOND, O_MEM, O_EVFLAG } OType;

typedef struct Event { u64 src, d1, d2, d3; } Event;

typedef struct KObj {
    OType type;
    plat_cond cv;
    u64 name;
    // mutex / lwmutex
    PPUThread *owner;
    u32 count;
    int recursive;
    // cond / lwcond
    u32 mutex_id;
    u32 signals;     // pending wakeups
    u32 waiters;
    // semaphore
    s32 val, max;
    // rwlock
    s32 readers;
    // event queue
    Event *ev;
    u32 ev_size, ev_head, ev_count;
    u64 key;
    // event port
    u32 queue_id;
    // mmapper memory
    u32 size;
    // event flag
    u64 pattern;
} KObj;

#define MAX_OBJ 4096
static KObj *objs[MAX_OBJ];

void kinit_once(void) {
    if (!kinit) { plat_mutex_init(&klock); kinit = 1; }
}

static u32 obj_new(OType t) {
    for (u32 i = 1; i < MAX_OBJ; i++) {
        if (!objs[i]) {
            KObj *o = calloc(1, sizeof *o);
            o->type = t;
            plat_cond_init(&o->cv);
            objs[i] = o;
            return 0x10000000u | ((u32)t << 16) | i;  // id
        }
    }
    rt_fatal("out of kernel objects");
}
static KObj *obj_get(u32 id, OType t) {
    u32 i = id & 0xFFFF;
    if (i >= MAX_OBJ || !objs[i] || objs[i]->type != t || (id >> 16) != (0x1000u | t)) return NULL;
    return objs[i];
}
static void obj_del(u32 id) {
    u32 i = id & 0xFFFF;
    free(objs[i]);
    objs[i] = NULL;
}

// wait with optional timeout (usec, 0 = forever); returns 1 if timed out
static int kwait(KObj *o, u64 timeout, u64 deadline) {
    if (!timeout) { plat_cond_wait(&o->cv, &klock); return 0; }
    u64 now = plat_usec();
    if (now >= deadline) return 1;
    plat_cond_timedwait(&o->cv, &klock, deadline - now);
    return 0;
}

// ---------------------------------------------------------------- mutex (also used by lwmutex)
static s32 mutex_lock_obj(KObj *m, u64 timeout) {
    PPUThread *me = thread_current();
    if (m->owner == me) {
        if (!m->recursive) return CELL_EDEADLK;
        m->count++;
        return CELL_OK;
    }
    u64 dl = plat_usec() + timeout;
    while (m->owner) {
        m->waiters++;
        int to = kwait(m, timeout, dl);
        m->waiters--;
        if (to && m->owner) return CELL_ETIMEDOUT;
    }
    m->owner = me;
    m->count = 1;
    return CELL_OK;
}
static s32 mutex_trylock_obj(KObj *m) {
    PPUThread *me = thread_current();
    if (m->owner == me) {
        if (!m->recursive) return CELL_EDEADLK;
        m->count++;
        return CELL_OK;
    }
    if (m->owner) return CELL_EBUSY;
    m->owner = me;
    m->count = 1;
    return CELL_OK;
}
static s32 mutex_unlock_obj(KObj *m) {
    if (m->owner != thread_current()) return CELL_EPERM;
    if (--m->count == 0) {
        m->owner = NULL;
        if (m->waiters) plat_cond_signal(&m->cv);
    }
    return CELL_OK;
}

// cond wait on a mutex object: release fully, wait for a signal, reacquire
static s32 cond_wait_obj(KObj *cv, KObj *m, u64 timeout) {
    PPUThread *me = thread_current();
    if (m->owner != me) return CELL_EPERM;
    u32 saved = m->count;
    m->owner = NULL;
    m->count = 0;
    if (m->waiters) plat_cond_signal(&m->cv);
    u64 dl = plat_usec() + timeout;
    cv->waiters++;
    s32 r = CELL_OK;
    while (!cv->signals) {
        if (kwait(cv, timeout, dl)) { r = CELL_ETIMEDOUT; break; }
    }
    cv->waiters--;
    if (r == CELL_OK) cv->signals--;
    while (m->owner) {
        m->waiters++;
        plat_cond_wait(&m->cv, &klock);
        m->waiters--;
    }
    m->owner = me;
    m->count = saved;
    return r;
}
static void cond_signal_obj(KObj *cv, int all) {
    if (!cv->waiters) return;
    if (all) { cv->signals = cv->waiters; plat_cond_broadcast(&cv->cv); }
    else if (cv->signals < cv->waiters) { cv->signals++; plat_cond_broadcast(&cv->cv); }
}

// ---------------------------------------------------------------- lwmutex / lwcond (sysPrxForUser HLE)
// sys_lwmutex_t: u64 lock_var; u32 attribute; u32 recursive_count; u32 sleep_queue; u32 pad
// We keep the real state in a kernel object whose id is stored in sleep_queue.
s32 lwmutex_create(u32 lw, u32 attr) {
    kinit_once();
    plat_mutex_lock(&klock);
    u32 id = obj_new(O_LWMUTEX);
    KObj *o = obj_get(id, O_LWMUTEX);
    o->recursive = rd32(attr + 4) == 0x10;
    o->name = rd64(attr + 8);
    plat_mutex_unlock(&klock);
    wr64(lw, 0);
    wr32(lw + 8, rd32(attr) | rd32(attr + 4));
    wr32(lw + 12, 0);
    wr32(lw + 16, id);
    return CELL_OK;
}
static KObj *lw_obj(u32 lw) { return obj_get(rd32(lw + 16), O_LWMUTEX); }
s32 lwmutex_destroy(u32 lw) {
    plat_mutex_lock(&klock);
    KObj *o = lw_obj(lw);
    s32 r = CELL_ESRCH;
    if (o) {
        if (o->owner) r = CELL_EBUSY;
        else { obj_del(rd32(lw + 16)); wr32(lw + 16, 0); r = CELL_OK; }
    }
    plat_mutex_unlock(&klock);
    return r;
}
static void lw_mirror(u32 lw, KObj *o) {  // keep the guest-visible fields roughly right
    wr32(lw, o->owner ? (u32)thread_id(o->owner) : 0);
    wr32(lw + 12, o->count);
}
s32 lwmutex_lock(u32 lw, u64 timeout) {
    plat_mutex_lock(&klock);
    KObj *o = lw_obj(lw);
    s32 r = o ? mutex_lock_obj(o, timeout) : CELL_ESRCH;
    if (o && r == CELL_OK) lw_mirror(lw, o);
    plat_mutex_unlock(&klock);
    return r;
}
s32 lwmutex_trylock(u32 lw) {
    plat_mutex_lock(&klock);
    KObj *o = lw_obj(lw);
    s32 r = o ? mutex_trylock_obj(o) : CELL_ESRCH;
    if (o && r == CELL_OK) lw_mirror(lw, o);
    plat_mutex_unlock(&klock);
    return r;
}
s32 lwmutex_unlock(u32 lw) {
    plat_mutex_lock(&klock);
    KObj *o = lw_obj(lw);
    s32 r = o ? mutex_unlock_obj(o) : CELL_ESRCH;
    if (o) lw_mirror(lw, o);
    plat_mutex_unlock(&klock);
    return r;
}
// sys_lwcond_t: u32 lwmutex; u32 lwcond_queue (our object id)
s32 lwcond_create(u32 lc, u32 lw, u32 attr) {
    kinit_once();
    plat_mutex_lock(&klock);
    u32 id = obj_new(O_LWCOND);
    obj_get(id, O_LWCOND)->name = rd64(attr);
    plat_mutex_unlock(&klock);
    wr32(lc, lw);
    wr32(lc + 4, id);
    return CELL_OK;
}
s32 lwcond_destroy(u32 lc) {
    plat_mutex_lock(&klock);
    KObj *o = obj_get(rd32(lc + 4), O_LWCOND);
    s32 r = o ? (o->waiters ? CELL_EBUSY : CELL_OK) : CELL_ESRCH;
    if (r == CELL_OK) obj_del(rd32(lc + 4));
    plat_mutex_unlock(&klock);
    return r;
}
s32 lwcond_wait(u32 lc, u64 timeout) {
    plat_mutex_lock(&klock);
    KObj *cv = obj_get(rd32(lc + 4), O_LWCOND);
    u32 lw = rd32(lc);
    KObj *m = lw_obj(lw);
    s32 r = (cv && m) ? cond_wait_obj(cv, m, timeout) : CELL_ESRCH;
    if (m) lw_mirror(lw, m);
    plat_mutex_unlock(&klock);
    return r;
}
s32 lwcond_signal(u32 lc, int all) {
    plat_mutex_lock(&klock);
    KObj *cv = obj_get(rd32(lc + 4), O_LWCOND);
    if (cv) cond_signal_obj(cv, all);
    plat_mutex_unlock(&klock);
    return cv ? CELL_OK : CELL_ESRCH;
}

// ---------------------------------------------------------------- event queues
static s32 equeue_push(KObj *q, u64 src, u64 d1, u64 d2, u64 d3) {
    if (q->ev_count >= q->ev_size) return CELL_EBUSY;
    Event *e = &q->ev[(q->ev_head + q->ev_count++) % q->ev_size];
    e->src = src; e->d1 = d1; e->d2 = d2; e->d3 = d3;
    plat_cond_signal(&q->cv);
    return CELL_OK;
}
// event flag: mode bits 0-3 = AND (1) / OR (2), 0x10 = clear the bits waited for, 0x20 = clear all
static int evflag_test(KObj *o, u64 bits, u32 mode, u64 *got) {
    if ((mode & 0xF) == 1 ? (o->pattern & bits) != bits : !(o->pattern & bits)) return 0;
    *got = o->pattern;
    if ((mode & ~0xFu) == 0x10) o->pattern &= ~bits;
    else if ((mode & ~0xFu) == 0x20) o->pattern = 0;
    return 1;
}
static s32 evflag_wait(u32 id, u64 bits, u32 mode, u32 result, u64 timeout, int block) {
    u64 got = 0, dl = plat_usec() + timeout;
    s32 r = CELL_OK;
    plat_mutex_lock(&klock);
    KObj *o = obj_get(id, O_EVFLAG);
    if (!o) r = CELL_ESRCH;
    else {
        o->waiters++;
        while (!evflag_test(o, bits, mode, &got)) {
            if (!block) { r = CELL_EBUSY; break; }
            if (kwait(o, timeout, dl)) { r = CELL_ETIMEDOUT; got = o->pattern; break; }
        }
        o->waiters--;
    }
    plat_mutex_unlock(&klock);
    if (result) wr64(result, got);
    return r;
}
s32 evflag_set(u32 id, u64 bits) {   // also from SPU threads (sys_event_flag_set_bit)
    plat_mutex_lock(&klock);
    KObj *o = obj_get(id, O_EVFLAG);
    if (o) { o->pattern |= bits; plat_cond_broadcast(&o->cv); }
    plat_mutex_unlock(&klock);
    return o ? CELL_OK : CELL_ESRCH;
}

s32 equeue_send(u32 qid, u64 src, u64 d1, u64 d2, u64 d3) {  // for HLE producers (sysutil, audio, spu)
    plat_mutex_lock(&klock);
    KObj *q = obj_get(qid, O_EQUEUE);
    s32 r = q ? equeue_push(q, src, d1, d2, d3) : CELL_ESRCH;
    plat_mutex_unlock(&klock);
    return r;
}
u32 equeue_create_host(u32 size, u64 key) {
    kinit_once();
    plat_mutex_lock(&klock);
    u32 id = obj_new(O_EQUEUE);
    KObj *q = obj_get(id, O_EQUEUE);
    q->ev_size = size ? size : 127;
    q->ev = calloc(q->ev_size, sizeof(Event));
    q->key = key;
    plat_mutex_unlock(&klock);
    return id;
}
u32 equeue_find_key(u64 key) {
    plat_mutex_lock(&klock);
    u32 r = 0;
    for (u32 i = 1; i < MAX_OBJ && !r; i++)
        if (objs[i] && objs[i]->type == O_EQUEUE && objs[i]->key == key) r = 0x10000000u | (O_EQUEUE << 16) | i;
    plat_mutex_unlock(&klock);
    return r;
}

// ---------------------------------------------------------------- memory (sys_memory / sys_mmapper)
typedef struct { u32 base, size, used; } MapRegion;
static MapRegion regions[64];
static u32 region_next = 0x40000000;

u32 lv2_mem_create(u32 size) {
    kinit_once();
    plat_mutex_lock(&klock);
    u32 id = obj_new(O_MEM);
    obj_get(id, O_MEM)->size = size;
    plat_mutex_unlock(&klock);
    return id;
}

static u32 page_for(u64 flags) { return (flags & 0x400) ? 0x100000 : (flags & 0x200) ? 0x10000 : 0x100000; }

// ---------------------------------------------------------------- fs (implemented in fs.c)
s32 fs_open(const char *path, s32 flags, s32 *fd);
s32 fs_read(s32 fd, u32 buf, u64 n, u64 *done);
s32 fs_write(s32 fd, u32 buf, u64 n, u64 *done);
s32 fs_close(s32 fd);
s32 fs_lseek(s32 fd, s64 off, s32 whence, u64 *pos);
s32 fs_rename(const char *a, const char *b);
s32 fs_unlink(const char *p);

// ---------------------------------------------------------------- dispatcher
static const struct { int n; const char *name; } sc_names[] = {
#include "syscalls.inc"
};
static const char *sc_name(int n) {
    for (size_t i = 0; i < sizeof sc_names / sizeof sc_names[0]; i++) if (sc_names[i].n == n) return sc_names[i].name;
    return "?";
}

void ppu_syscall(PPUContext *c) {
    kinit_once();
    u32 n = (u32)c->r[11];
    s64 r = CELL_OK;
    LOGD("[sc] %u %s(0x%llx, 0x%llx, 0x%llx, 0x%llx)", n, sc_name(n), (unsigned long long)ARG(0),
         (unsigned long long)ARG(1), (unsigned long long)ARG(2), (unsigned long long)ARG(3));
    switch (n) {
    // ---- threads
    case 43: plat_yield(); break;
    case 44: { u64 st = 0; r = thread_join(ARG(0), &st); if (r == CELL_OK && ARG32(1)) wr64(ARG32(1), st); break; }
    case 45: break;
    case 47: break;
    case 48: if (ARG32(1)) wr32(ARG32(1), 1001); break;
    // ---- semaphore
    // ---- event flags
    case 82: {   // (id*, attr, initial pattern)
        plat_mutex_lock(&klock);
        u32 id = obj_new(O_EVFLAG);
        obj_get(id, O_EVFLAG)->pattern = ARG(2);
        plat_mutex_unlock(&klock);
        wr32(ARG32(0), id);
        break;
    }
    case 83: plat_mutex_lock(&klock); { KObj *o = obj_get(ARG32(0), O_EVFLAG); if (!o) r = CELL_ESRCH; else if (o->waiters) r = CELL_EBUSY; else obj_del(ARG32(0)); } plat_mutex_unlock(&klock); break;
    case 85: r = evflag_wait(ARG32(0), ARG(1), ARG32(2), ARG32(3), ARG(4), 1); break;
    case 86: r = evflag_wait(ARG32(0), ARG(1), ARG32(2), ARG32(3), 0, 0); break;
    case 87: r = evflag_set(ARG32(0), ARG(1)); break;
    case 118: plat_mutex_lock(&klock); { KObj *o = obj_get(ARG32(0), O_EVFLAG); if (o) o->pattern &= ARG(1); else r = CELL_ESRCH; } plat_mutex_unlock(&klock); break;
    case 139: plat_mutex_lock(&klock); { KObj *o = obj_get(ARG32(0), O_EVFLAG); if (o) wr64(ARG32(1), o->pattern); else r = CELL_ESRCH; } plat_mutex_unlock(&klock); break;
    case 90: {
        plat_mutex_lock(&klock);
        u32 id = obj_new(O_SEMA);
        KObj *o = obj_get(id, O_SEMA);
        o->val = (s32)ARG(2); o->max = (s32)ARG(3);
        o->name = rd64(ARG32(1) + 16);
        plat_mutex_unlock(&klock);
        wr32(ARG32(0), id);
        break;
    }
    case 91: plat_mutex_lock(&klock); if (obj_get(ARG32(0), O_SEMA)) obj_del(ARG32(0)); else r = CELL_ESRCH; plat_mutex_unlock(&klock); break;
    case 92: case 93: {
        plat_mutex_lock(&klock);
        KObj *o = obj_get(ARG32(0), O_SEMA);
        if (!o) r = CELL_ESRCH;
        else if (n == 93) { if (o->val > 0) o->val--; else r = CELL_EBUSY; }
        else {
            u64 to = ARG(1), dl = plat_usec() + to;
            while (o->val <= 0) if (kwait(o, to, dl)) { r = CELL_ETIMEDOUT; break; }
            if (r == CELL_OK) o->val--;
        }
        plat_mutex_unlock(&klock);
        break;
    }
    case 94: {
        plat_mutex_lock(&klock);
        KObj *o = obj_get(ARG32(0), O_SEMA);
        s32 cnt = (s32)ARG(1);
        if (!o) r = CELL_ESRCH;
        else if (cnt < 0) r = CELL_EINVAL;
        else if (o->val + cnt > o->max) r = CELL_EBUSY;
        else { o->val += cnt; plat_cond_broadcast(&o->cv); }
        plat_mutex_unlock(&klock);
        break;
    }
    case 114: {
        plat_mutex_lock(&klock);
        KObj *o = obj_get(ARG32(0), O_SEMA);
        if (!o) r = CELL_ESRCH; else wr32(ARG32(1), (u32)o->val);
        plat_mutex_unlock(&klock);
        break;
    }
    // ---- mutex: attr = u32 protocol, u32 recursive, u32 pshared, u32 adaptive, u64 ipc_key, s32 flags, u32 pad, u64 name
    case 100: {
        plat_mutex_lock(&klock);
        u32 id = obj_new(O_MUTEX);
        KObj *o = obj_get(id, O_MUTEX);
        o->recursive = rd32(ARG32(1) + 4) == 0x10;
        o->name = rd64(ARG32(1) + 32);
        plat_mutex_unlock(&klock);
        wr32(ARG32(0), id);
        break;
    }
    case 101: plat_mutex_lock(&klock); { KObj *o = obj_get(ARG32(0), O_MUTEX); if (!o) r = CELL_ESRCH; else if (o->owner) r = CELL_EBUSY; else obj_del(ARG32(0)); } plat_mutex_unlock(&klock); break;
    case 102: plat_mutex_lock(&klock); { KObj *o = obj_get(ARG32(0), O_MUTEX); r = o ? mutex_lock_obj(o, ARG(1)) : CELL_ESRCH; } plat_mutex_unlock(&klock); break;
    case 103: plat_mutex_lock(&klock); { KObj *o = obj_get(ARG32(0), O_MUTEX); r = o ? mutex_trylock_obj(o) : CELL_ESRCH; } plat_mutex_unlock(&klock); break;
    case 104: plat_mutex_lock(&klock); { KObj *o = obj_get(ARG32(0), O_MUTEX); r = o ? mutex_unlock_obj(o) : CELL_ESRCH; } plat_mutex_unlock(&klock); break;
    // ---- cond
    case 105: {
        plat_mutex_lock(&klock);
        if (!obj_get(ARG32(1), O_MUTEX)) r = CELL_ESRCH;
        else {
            u32 id = obj_new(O_COND);
            KObj *o = obj_get(id, O_COND);
            o->mutex_id = ARG32(1);
            wr32(ARG32(0), id);
        }
        plat_mutex_unlock(&klock);
        break;
    }
    case 106: plat_mutex_lock(&klock); { KObj *o = obj_get(ARG32(0), O_COND); if (!o) r = CELL_ESRCH; else if (o->waiters) r = CELL_EBUSY; else obj_del(ARG32(0)); } plat_mutex_unlock(&klock); break;
    case 107: {
        plat_mutex_lock(&klock);
        KObj *cv = obj_get(ARG32(0), O_COND);
        KObj *m = cv ? obj_get(cv->mutex_id, O_MUTEX) : NULL;
        r = m ? cond_wait_obj(cv, m, ARG(1)) : CELL_ESRCH;
        plat_mutex_unlock(&klock);
        break;
    }
    case 108: case 109: plat_mutex_lock(&klock); { KObj *o = obj_get(ARG32(0), O_COND); if (o) cond_signal_obj(o, n == 109); else r = CELL_ESRCH; } plat_mutex_unlock(&klock); break;
    // ---- rwlock (readers >0 = read locked, -1 = write locked)
    case 120: plat_mutex_lock(&klock); wr32(ARG32(0), obj_new(O_RWLOCK)); plat_mutex_unlock(&klock); break;
    case 121: plat_mutex_lock(&klock); if (obj_get(ARG32(0), O_RWLOCK)) obj_del(ARG32(0)); else r = CELL_ESRCH; plat_mutex_unlock(&klock); break;
    case 122: case 125: case 148: {
        plat_mutex_lock(&klock);
        KObj *o = obj_get(ARG32(0), O_RWLOCK);
        if (!o) r = CELL_ESRCH;
        else if (n == 148) { if (o->readers) r = CELL_EBUSY; else o->readers = -1; }
        else {
            u64 to = ARG(1), dl = plat_usec() + to;
            if (n == 122) { while (o->readers < 0) if (kwait(o, to, dl)) { r = CELL_ETIMEDOUT; break; } if (!r) o->readers++; }
            else { while (o->readers) if (kwait(o, to, dl)) { r = CELL_ETIMEDOUT; break; } if (!r) o->readers = -1; }
        }
        plat_mutex_unlock(&klock);
        break;
    }
    case 124: case 127: {
        plat_mutex_lock(&klock);
        KObj *o = obj_get(ARG32(0), O_RWLOCK);
        if (!o) r = CELL_ESRCH;
        else { if (n == 124 && o->readers > 0) o->readers--; else if (n == 127) o->readers = 0; else r = CELL_EPERM; plat_cond_broadcast(&o->cv); }
        plat_mutex_unlock(&klock);
        break;
    }
    // ---- event queue: attr = u32 protocol, s32 type, u64 name
    case 128: {
        u32 size = ARG32(3);
        if (size == 0 || size > 127) { r = CELL_EINVAL; break; }
        u64 key = ARG(2);
        if (key != 0 && key != 0xFFFF000000000000ull && equeue_find_key(key)) { r = CELL_EEXIST; break; }
        u32 id = equeue_create_host(size, key == 0xFFFF000000000000ull ? 0 : key);
        plat_mutex_lock(&klock); obj_get(id, O_EQUEUE)->name = rd64(ARG32(1) + 8); plat_mutex_unlock(&klock);
        wr32(ARG32(0), id);
        break;
    }
    case 129: {
        plat_mutex_lock(&klock);
        KObj *q = obj_get(ARG32(0), O_EQUEUE);
        if (!q) r = CELL_ESRCH;
        else { free(q->ev); obj_del(ARG32(0)); }
        plat_mutex_unlock(&klock);
        break;
    }
    case 130: {
        plat_mutex_lock(&klock);
        KObj *q = obj_get(ARG32(0), O_EQUEUE);
        if (!q) { r = CELL_ESRCH; plat_mutex_unlock(&klock); break; }
        u64 to = ARG(2), dl = plat_usec() + to;
        q->waiters++;
        while (!q->ev_count) if (kwait(q, to, dl)) { r = CELL_ETIMEDOUT; break; }
        q->waiters--;
        if (r == CELL_OK) {
            Event e = q->ev[q->ev_head];
            q->ev_head = (q->ev_head + 1) % q->ev_size;
            q->ev_count--;
            c->r[4] = e.src; c->r[5] = e.d1; c->r[6] = e.d2; c->r[7] = e.d3;
        }
        plat_mutex_unlock(&klock);
        break;
    }
    case 131: {
        plat_mutex_lock(&klock);
        KObj *q = obj_get(ARG32(0), O_EQUEUE);
        if (!q) r = CELL_ESRCH;
        else {
            u32 arr = ARG32(1), max = ARG32(2), got = 0;
            while (q->ev_count && got < max) {
                Event e = q->ev[q->ev_head];
                q->ev_head = (q->ev_head + 1) % q->ev_size;
                q->ev_count--;
                wr64(arr + got * 32, e.src); wr64(arr + got * 32 + 8, e.d1);
                wr64(arr + got * 32 + 16, e.d2); wr64(arr + got * 32 + 24, e.d3);
                got++;
            }
            wr32(ARG32(3), got);
        }
        plat_mutex_unlock(&klock);
        break;
    }
    case 133: plat_mutex_lock(&klock); { KObj *q = obj_get(ARG32(0), O_EQUEUE); if (q) q->ev_count = 0; else r = CELL_ESRCH; } plat_mutex_unlock(&klock); break;
    // ---- event port
    case 134: {
        plat_mutex_lock(&klock);
        u32 id = obj_new(O_EPORT);
        obj_get(id, O_EPORT)->name = ARG(2);
        plat_mutex_unlock(&klock);
        wr32(ARG32(0), id);
        break;
    }
    case 135: plat_mutex_lock(&klock); if (obj_get(ARG32(0), O_EPORT)) obj_del(ARG32(0)); else r = CELL_ESRCH; plat_mutex_unlock(&klock); break;
    case 136: plat_mutex_lock(&klock); { KObj *p = obj_get(ARG32(0), O_EPORT); if (!p || !obj_get(ARG32(1), O_EQUEUE)) r = CELL_ESRCH; else if (p->queue_id) r = CELL_EISDIR; else p->queue_id = ARG32(1); } plat_mutex_unlock(&klock); break;
    case 137: plat_mutex_lock(&klock); { KObj *p = obj_get(ARG32(0), O_EPORT); if (!p) r = CELL_ESRCH; else p->queue_id = 0; } plat_mutex_unlock(&klock); break;
    case 138: {
        plat_mutex_lock(&klock);
        KObj *p = obj_get(ARG32(0), O_EPORT);
        KObj *q = p ? obj_get(p->queue_id, O_EQUEUE) : NULL;
        if (!p) r = CELL_ESRCH;
        else if (!q) r = 0x80010013;  // CELL_ENOTCONN
        else r = equeue_push(q, p->name ? p->name : (1ull << 32) | ARG32(0), ARG(1), ARG(2), ARG(3));
        plat_mutex_unlock(&klock);
        break;
    }
    // ---- time
    case 141: plat_usleep(ARG(0)); break;
    case 142: plat_usleep(ARG(0) * 1000000); break;
    case 144: wr32(ARG32(0), 0); wr32(ARG32(1), 0); break;
    case 145: { u64 t = plat_unix_usec(); wr64(ARG32(0), t / 1000000); wr64(ARG32(1), t % 1000000 * 1000); break; }
    case 147: r = 79800000; break;
    // ---- memory
    case 348: {  // sys_memory_allocate(size, flags, *addr)
        u32 pg = page_for(ARG(1)), size = ARG32(0);
        if (!size || size % pg) { r = CELL_EINVAL; break; }
        u32 a = mem_alloc(0, size, pg);
        if (!a) { r = CELL_ENOMEM; break; }
        wr32(ARG32(2), a);
        LOGI("[mem] sys_memory_allocate 0x%x -> 0x%x", size, a);
        break;
    }
    case 349: r = mem_free(0, ARG32(0)) ? CELL_EINVAL : CELL_OK; break;
    case 351: wr64(ARG32(1), 0x40000); wr64(ARG32(1) + 8, 0xF); wr32(ARG32(1) + 16, 0x100000); break;
    case 352: { u32 total = 0x0D500000, fr = mem_free_bytes(0); if (fr > total) fr = total; wr32(ARG32(0), total); wr32(ARG32(0) + 4, fr - (AREA_MAIN_SIZE - total)); break; }
    case 330: {  // sys_mmapper_allocate_address(size, flags, alignment, *addr): reserve address range
        u32 size = ARG32(0), al = ARG32(2) ? ARG32(2) : 0x10000000;
        u32 a = (region_next + al - 1) & ~(al - 1);
        if ((u64)a + size > 0xC0000000ull) { r = CELL_ENOMEM; break; }
        region_next = a + size;
        for (int i = 0; i < 64; i++) if (!regions[i].size) { regions[i].base = a; regions[i].size = size; regions[i].used = 0; break; }
        wr32(ARG32(3), a);
        LOGI("[mem] mmapper reserve 0x%x at 0x%x", size, a);
        break;
    }
    case 331: for (int i = 0; i < 64; i++) if (regions[i].base == ARG32(0)) regions[i].size = 0; break;
    case 332: {  // _sys_mmapper_allocate_shared_memory(ipc_key, size, flags, *mem_id)
        plat_mutex_lock(&klock);
        u32 id = obj_new(O_MEM);
        obj_get(id, O_MEM)->size = ARG32(1);
        plat_mutex_unlock(&klock);
        wr32(ARG32(3), id);
        break;
    }
    case 337: {  // sys_mmapper_search_and_map(start, mem_id, flags, *addr)
        plat_mutex_lock(&klock);
        KObj *m = obj_get(ARG32(1), O_MEM);
        u32 size = m ? m->size : 0;
        plat_mutex_unlock(&klock);
        if (!m) { r = CELL_ESRCH; break; }
        r = CELL_ENOMEM;
        for (int i = 0; i < 64; i++) {
            MapRegion *g = &regions[i];
            if (g->size && ARG32(0) >= g->base && ARG32(0) < g->base + g->size && g->used + size <= g->size) {
                u32 a = g->base + g->used;
                g->used += size;
                mem_commit(a, size);
                memset(G + a, 0, size);
                wr32(ARG32(3), a);
                r = CELL_OK;
                break;
            }
        }
        break;
    }
    // ---- tty
    case 402: r = CELL_EIO; break;
    case 403: {
        u32 len = ARG32(2);
        fprintf(stderr, "%.*s", (int)len, (const char *)(G + ARG32(1)));
        fflush(stderr);
        if (ARG32(3)) wr32(ARG32(3), len);
        break;
    }
    // ---- fs (raw syscalls)
    case 801: { s32 fd; r = fs_open(rdstr(ARG32(0)), (s32)ARG(1), &fd); if (r == CELL_OK) wr32(ARG32(2), fd); break; }
    case 802: case 803: { u64 d = 0; r = (n == 802 ? fs_read : fs_write)((s32)ARG(0), ARG32(1), ARG(2), &d); if (ARG32(3)) wr64(ARG32(3), d); break; }
    case 804: r = fs_close((s32)ARG(0)); break;
    case 812: r = fs_rename(rdstr(ARG32(0)), rdstr(ARG32(1))); break;
    case 814: r = fs_unlink(rdstr(ARG32(0))); break;
    case 818: { u64 p = 0; r = fs_lseek((s32)ARG(0), (s64)ARG(1), (s32)ARG(2), &p); if (ARG32(3)) wr64(ARG32(3), p); break; }
    // ---- spu: not yet
    case 169: break;
    case 872: r = CELL_ENOSYS; break;
    default:
        LOGW("[sc] unimplemented syscall %u %s (cia 0x%x)", n, sc_name(n), c->cia);
        r = CELL_ENOSYS;
    }
    c->r[3] = (u64)(s64)(s32)r;  // error codes are s32, sign-extended
}
