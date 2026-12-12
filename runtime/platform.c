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
static LONG WINAPI crash_handler(EXCEPTION_POINTERS *e) {
    DWORD code = e->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION && code != EXCEPTION_INT_DIVIDE_BY_ZERO &&
        code != EXCEPTION_STACK_OVERFLOW)
        return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t rip = (uintptr_t)e->ContextRecord->Rip, base = (uintptr_t)GetModuleHandleA(NULL);
    uintptr_t fa = code == EXCEPTION_ACCESS_VIOLATION ? (uintptr_t)e->ExceptionRecord->ExceptionInformation[1] : 0;
    fprintf(stderr, "\n*** host exception 0x%lx at rip %p (exe+0x%llx), fault address %p", code, (void *)rip,
            (unsigned long long)(rip - base), (void *)fa);
    if (fa >= (uintptr_t)G && fa < (uintptr_t)G + 0x100000000ull) fprintf(stderr, " = guest 0x%08llx", (unsigned long long)(fa - (uintptr_t)G));
    fprintf(stderr, "\n");
    if (plat_crash_hook) plat_crash_hook();
    fflush(stderr);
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
