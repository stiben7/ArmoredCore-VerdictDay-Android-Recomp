#include <stdlib.h>
#include "platform.h"
#include <time.h>
#include <stdio.h>

#ifdef _WIN32

void plat_mutex_init(plat_mutex *m) { InitializeCriticalSection(m); }
void plat_mutex_lock(plat_mutex *m) { EnterCriticalSection(m); }
void plat_mutex_unlock(plat_mutex *m) { LeaveCriticalSection(m); }
void plat_cond_init(plat_cond *c) { InitializeConditionVariable(c); }
void plat_cond_wait(plat_cond *c, plat_mutex *m) { SleepConditionVariableCS(c, m, INFINITE); }
int plat_cond_timedwait(plat_cond *c, plat_mutex *m, uint64_t usec) {
    return !SleepConditionVariableCS(c, m, (DWORD)((usec + 999) / 1000));
}
void plat_cond_signal(plat_cond *c) { WakeConditionVariable(c); }
void plat_cond_broadcast(plat_cond *c) { WakeAllConditionVariable(c); }

typedef struct { void *(*fn)(void *); void *arg; } tramp_t;
static DWORD WINAPI tramp(LPVOID p) {
    tramp_t t = *(tramp_t *)p;
    HeapFree(GetProcessHeap(), 0, p);
    t.fn(t.arg);
    return 0;
}
int plat_thread_create(plat_thread *t, void *(*fn)(void *), void *arg, size_t stack) {
    tramp_t *p = HeapAlloc(GetProcessHeap(), 0, sizeof *p);
    p->fn = fn; p->arg = arg;
    *t = CreateThread(NULL, stack, tramp, p, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    return *t ? 0 : -1;
}
void plat_thread_join(plat_thread t) { WaitForSingleObject(t, INFINITE); }
void plat_thread_detach(plat_thread t) { CloseHandle(t); }
#include <dbghelp.h>
#include <tlhelp32.h>
#include <stdio.h>
void plat_dump_stacks(void) {
    static int ready;
    HANDLE ps = GetCurrentProcess();
    if (!ready) { SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS); SymInitialize(ps, NULL, TRUE); ready = 1; }
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te = {sizeof te};
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == GetCurrentThreadId()) continue;
        HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
        if (!th) continue;
        DWORD64 pcs[24];
        int n = 0;
        CONTEXT cx;
        cx.ContextFlags = CONTEXT_FULL;
        SuspendThread(th);   // only unwind while suspended: symbol lookup could need a lock the thread holds
        if (GetThreadContext(th, &cx))
            while (n < 24 && cx.Rip) {
                pcs[n++] = cx.Rip;
                DWORD64 base, est;
                PVOID hd;
                PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(cx.Rip, &base, NULL);
                if (rf) RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, cx.Rip, rf, &cx, &hd, &est, NULL);
                else { cx.Rip = *(DWORD64 *)cx.Rsp; cx.Rsp += 8; }
            }
        ResumeThread(th);
        CloseHandle(th);
        fprintf(stderr, "[stack] %lu:", te.th32ThreadID);
        for (int i = 0; i < n; i++) {
            char buf[sizeof(SYMBOL_INFO) + 128];
            SYMBOL_INFO *si = (SYMBOL_INFO *)buf;
            DWORD64 off = 0;
            si->SizeOfStruct = sizeof *si;
            si->MaxNameLen = 120;
            if (SymFromAddr(ps, pcs[i], &off, si)) fprintf(stderr, " %s+%llx", si->Name, off);
            else fprintf(stderr, " %llx", pcs[i]);
        }
        fprintf(stderr, "\n");
    }
    CloseHandle(snap);
}
void plat_yield(void) { SwitchToThread(); }
void plat_usleep(uint64_t usec) { Sleep((DWORD)((usec + 999) / 1000)); }
uint64_t plat_usec(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (uint64_t)(c.QuadPart / f.QuadPart * 1000000 + c.QuadPart % f.QuadPart * 1000000 / f.QuadPart);
}
uint64_t plat_unix_usec(void) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return t / 10 - 11644473600000000ull;
}
extern uint8_t *G;
void (*plat_crash_hook)(void);
// ---- debug watchpoint (Windows only): ACVD_WATCH=<guest hex addr> reports every guest write to that word with the
// writing guest thread's back-chain. The page is kept read-only; a write fault is logged, the page is opened for one
// single-stepped host instruction, then closed again.
static uint32_t watch_addr;
static volatile LONG watch_armed;
static __declspec(thread) int watch_step;
static void watch_protect(void) {
    DWORD old;
    if (VirtualProtect(G + (watch_addr & ~0xFFFu), 0x1000, PAGE_READONLY, &old)) watch_armed = 1;
}
static DWORD WINAPI watch_thread(LPVOID p) {
    (void)p;
    for (;;) {   // the page may be committed later; (re)arm whenever it is readable and writable
        MEMORY_BASIC_INFORMATION mi;
        if (!watch_armed && VirtualQuery(G + watch_addr, &mi, sizeof mi) && mi.State == MEM_COMMIT && mi.Protect == PAGE_READWRITE) {
            fprintf(stderr, "[watch] armed on guest 0x%08x (value now 0x%08x)\n", watch_addr,
                    __builtin_bswap32(*(uint32_t *)(G + watch_addr)));
            watch_protect();
        }
        Sleep(1);
    }
    return 0;
}
void (*plat_watch_hook)(void);
void plat_watch_init(void) {
    const char *w = getenv("ACVD_WATCH");
    if (!w) return;
    watch_addr = (uint32_t)strtoul(w, NULL, 16) & ~3u;
    CreateThread(NULL, 0, watch_thread, NULL, 0, NULL);
}
// ACVD_CRASH_MEM=file: on a crash write all guest memory there (sparse file, offset = guest address)
static void dump_memory(const char *path) {
    HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD n;
    DeviceIoControl(h, 0x900C4 /* FSCTL_SET_SPARSE */, NULL, 0, NULL, 0, &n, NULL);
    for (uint64_t a = 0; a < 0x100000000ull;) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery(G + a, &mi, sizeof mi)) break;
        uint64_t end = (uint64_t)((uint8_t *)mi.BaseAddress - G) + mi.RegionSize;
        if (end > 0x100000000ull) end = 0x100000000ull;
        if (mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
            LARGE_INTEGER o;
            o.QuadPart = (LONGLONG)a;
            SetFilePointerEx(h, o, NULL, FILE_BEGIN);
            for (uint64_t p = a; p < end; p += n) {
                n = end - p > 0x1000000 ? 0x1000000 : (DWORD)(end - p);
                if (!WriteFile(h, G + p, n, &n, NULL) || !n) break;
            }
        }
        a = end;
    }
    CloseHandle(h);
}
static LONG WINAPI crash_handler(EXCEPTION_POINTERS *e) {
    DWORD code = e->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_SINGLE_STEP && watch_step) {
        if (watch_step == 2)
            fprintf(stderr, "[watch]   -> word is now 0x%08x\n", __builtin_bswap32(*(uint32_t *)(G + watch_addr)));
        watch_step = 0;
        watch_protect();
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_ACCESS_VIOLATION && watch_armed && e->ExceptionRecord->ExceptionInformation[0] == 1) {
        uintptr_t fa = (uintptr_t)e->ExceptionRecord->ExceptionInformation[1];
        if (fa >= (uintptr_t)G + (watch_addr & ~0xFFFu) && fa < (uintptr_t)G + (watch_addr & ~0xFFFu) + 0x1000) {
            DWORD old;
            int hit = fa + 64 > (uintptr_t)G + watch_addr && fa < (uintptr_t)G + watch_addr + 4;
            if (hit) {
                fprintf(stderr, "[watch] write to guest 0x%08llx (word now 0x%08x) at exe+0x%llx\n", (unsigned long long)(fa - (uintptr_t)G),
                        __builtin_bswap32(*(uint32_t *)(G + watch_addr)),
                        (unsigned long long)((uintptr_t)e->ContextRecord->Rip - (uintptr_t)GetModuleHandleA(NULL)));
                if (plat_watch_hook) plat_watch_hook();
            }
            VirtualProtect(G + (watch_addr & ~0xFFFu), 0x1000, PAGE_READWRITE, &old);
            watch_step = hit ? 2 : 1;
            e->ContextRecord->EFlags |= 0x100;   // trap flag: re-protect after this instruction
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION && code != EXCEPTION_INT_DIVIDE_BY_ZERO &&
        code != EXCEPTION_STACK_OVERFLOW)
        return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t rip = (uintptr_t)e->ContextRecord->Rip, base = (uintptr_t)GetModuleHandleA(NULL);
    uintptr_t fa = code == EXCEPTION_ACCESS_VIOLATION ? (uintptr_t)e->ExceptionRecord->ExceptionInformation[1] : 0;
    fprintf(stderr, "\n*** host exception 0x%lx at rip %p (exe+0x%llx), fault address %p", code, (void *)rip,
            (unsigned long long)(rip - base), (void *)fa);
    if (fa >= (uintptr_t)G && fa < (uintptr_t)G + 0x100000000ull) fprintf(stderr, " = guest 0x%08llx", (unsigned long long)(fa - (uintptr_t)G));
    fprintf(stderr, "\n");
    void *st[24];
    int ns = CaptureStackBackTrace(0, 24, st, NULL);
    fprintf(stderr, "host stack (exe+):");
    for (int i = 0; i < ns; i++) fprintf(stderr, " 0x%llx", (unsigned long long)((uintptr_t)st[i] - base));
    fprintf(stderr, "\n");
    if (plat_crash_hook) plat_crash_hook();
    fflush(stderr);
    if (getenv("ACVD_CRASH_MEM")) dump_memory(getenv("ACVD_CRASH_MEM"));
    TerminateProcess(GetCurrentProcess(), 3);
    return EXCEPTION_CONTINUE_SEARCH;
}
uint8_t *plat_reserve(uint64_t size) {
    AddVectoredExceptionHandler(1, crash_handler);
    return VirtualAlloc(NULL, size, MEM_RESERVE, PAGE_NOACCESS);
}
int plat_commit(void *p, size_t size) { return VirtualAlloc(p, size, MEM_COMMIT, PAGE_READWRITE) ? 0 : -1; }
void plat_decommit(void *p, size_t size) { VirtualFree(p, size, MEM_DECOMMIT); }

#else
#include <sched.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

void (*plat_watch_hook)(void);
void plat_watch_init(void) {}   // ACVD_WATCH is a Windows-only debugging aid
void plat_mutex_init(plat_mutex *m) { pthread_mutex_init(m, NULL); }
void plat_mutex_lock(plat_mutex *m) { pthread_mutex_lock(m); }
void plat_mutex_unlock(plat_mutex *m) { pthread_mutex_unlock(m); }
void plat_cond_init(plat_cond *c) {
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(c, &a);
}
void plat_cond_wait(plat_cond *c, plat_mutex *m) { pthread_cond_wait(c, m); }
int plat_cond_timedwait(plat_cond *c, plat_mutex *m, uint64_t usec) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t ns = (uint64_t)ts.tv_nsec + usec % 1000000 * 1000;
    ts.tv_sec += usec / 1000000 + ns / 1000000000;
    ts.tv_nsec = ns % 1000000000;
    return pthread_cond_timedwait(c, m, &ts) == ETIMEDOUT;
}
void plat_cond_signal(plat_cond *c) { pthread_cond_signal(c); }
void plat_cond_broadcast(plat_cond *c) { pthread_cond_broadcast(c); }
int plat_thread_create(plat_thread *t, void *(*fn)(void *), void *arg, size_t stack) {
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, stack);
    return pthread_create(t, &a, fn, arg);
}
void plat_thread_join(plat_thread t) { pthread_join(t, NULL); }
void plat_thread_detach(plat_thread t) { pthread_detach(t); }
void plat_dump_stacks(void) {}
void plat_yield(void) { sched_yield(); }
void plat_usleep(uint64_t usec) { usleep(usec); }
uint64_t plat_usec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}
uint64_t plat_unix_usec(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000000 + tv.tv_usec;
}
extern uint8_t *G;
void (*plat_crash_hook)(void);
static void crash_handler(int sig, siginfo_t *si, void *uc) {
    (void)uc;
    uintptr_t fa = (uintptr_t)si->si_addr;
    fprintf(stderr, "\n*** host signal %d, fault address %p", sig, (void *)fa);
    if (fa >= (uintptr_t)G && fa < (uintptr_t)G + 0x100000000ull) fprintf(stderr, " = guest 0x%08llx", (unsigned long long)(fa - (uintptr_t)G));
    fprintf(stderr, "\n");
    if (plat_crash_hook) plat_crash_hook();
    fflush(stderr);
    _exit(3);
}
uint8_t *plat_reserve(uint64_t size) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    void *p = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
int plat_commit(void *p, size_t size) { return mprotect(p, size, PROT_READ | PROT_WRITE); }
void plat_decommit(void *p, size_t size) {
    mmap(p, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
}
#endif
