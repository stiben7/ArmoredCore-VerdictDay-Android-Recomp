// Host platform layer: threads, locks, time, guest memory reservation (Win32 for PC tests, POSIX for Android).
#pragma once
#include <stdint.h>
#include <stddef.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef CRITICAL_SECTION plat_mutex;
typedef CONDITION_VARIABLE plat_cond;
typedef HANDLE plat_thread;
#else
#include <pthread.h>
typedef pthread_mutex_t plat_mutex;
typedef pthread_cond_t plat_cond;
typedef pthread_t plat_thread;
#endif

void plat_mutex_init(plat_mutex *m);
void plat_mutex_lock(plat_mutex *m);
void plat_mutex_unlock(plat_mutex *m);
void plat_cond_init(plat_cond *c);
void plat_cond_wait(plat_cond *c, plat_mutex *m);
int  plat_cond_timedwait(plat_cond *c, plat_mutex *m, uint64_t usec);  // 1 = timed out
void plat_cond_signal(plat_cond *c);
void plat_cond_broadcast(plat_cond *c);
int  plat_thread_create(plat_thread *t, void *(*fn)(void *), void *arg, size_t stack);
void plat_thread_join(plat_thread t);
void plat_thread_detach(plat_thread t);
void plat_dump_stacks(void);          // debugging: host call stacks of all threads to stderr (Windows only)
void plat_yield(void);
void plat_usleep(uint64_t usec);
uint64_t plat_usec(void);           // monotonic microseconds
uint64_t plat_unix_usec(void);      // wall clock, microseconds since 1970

uint8_t *plat_reserve(uint64_t size);
int  plat_commit(void *p, size_t size);
void plat_decommit(void *p, size_t size);
