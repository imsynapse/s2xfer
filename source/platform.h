// Thin portability layer so the same server code builds for the Switch 2
// (libounce) and for macOS/Linux (a host build used to test the protocol locally).
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __SWITCH__
#include <switch.h>
typedef Thread  s2_thread;
typedef Mutex   s2_mutex;
typedef CondVar s2_cond;
#else
#include <pthread.h>
typedef pthread_t       s2_thread;
typedef pthread_mutex_t s2_mutex;
typedef pthread_cond_t  s2_cond;
#endif

// core: preferred CPU core on Switch (-2 = any); ignored on host.
int  s2_thread_start(s2_thread *t, void (*fn)(void *), void *arg, int core);
void s2_thread_join(s2_thread *t);

void s2_mutex_init(s2_mutex *m);
void s2_mutex_lock(s2_mutex *m);
void s2_mutex_unlock(s2_mutex *m);
void s2_cond_init(s2_cond *c);
void s2_cond_wait(s2_cond *c, s2_mutex *m);
void s2_cond_signal(s2_cond *c);
void s2_cond_broadcast(s2_cond *c);

uint64_t s2_now_ms(void);
void     s2_sleep_ms(uint32_t ms);

// Free bytes on the storage that holds `root`. Returns 0 if unknown.
uint64_t s2_free_space(const char *root);
// Flush a file descriptor to storage.
void s2_fsync(int fd);
