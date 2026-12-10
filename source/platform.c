#include "platform.h"
#include <stdlib.h>
#include <unistd.h>

#ifdef __SWITCH__

int s2_thread_start(s2_thread *t, void (*fn)(void *), void *arg, int core) {
    // 256 KiB stack, same priority as the main thread.
    Result rc = threadCreate(t, fn, arg, NULL, 0x40000, 0x2C, core);
    if (R_FAILED(rc) && core != -2)
        rc = threadCreate(t, fn, arg, NULL, 0x40000, 0x2C, -2);
    if (R_FAILED(rc)) return -1;
    if (R_FAILED(threadStart(t))) { threadClose(t); return -1; }
    return 0;
}
void s2_thread_join(s2_thread *t) { threadWaitForExit(t); threadClose(t); }

void s2_mutex_init(s2_mutex *m)   { mutexInit(m); }
void s2_mutex_lock(s2_mutex *m)   { mutexLock(m); }
void s2_mutex_unlock(s2_mutex *m) { mutexUnlock(m); }
void s2_cond_init(s2_cond *c)     { condvarInit(c); }
void s2_cond_wait(s2_cond *c, s2_mutex *m) { condvarWait(c, m); }
void s2_cond_signal(s2_cond *c)    { condvarWakeOne(c); }
void s2_cond_broadcast(s2_cond *c) { condvarWakeAll(c); }

uint64_t s2_now_ms(void) {
    return armTicksToNs(armGetSystemTick()) / 1000000ULL;
}
void s2_sleep_ms(uint32_t ms) { svcSleepThread((s64)ms * 1000000LL); }

uint64_t s2_free_space(const char *root) {
    (void)root;
    FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
    s64 free_b = 0;
    if (fs && R_SUCCEEDED(fsFsGetFreeSpace(fs, "/", &free_b))) return (uint64_t)free_b;
    return 0;
}
void s2_fsync(int fd) { fsync(fd); }

#else  // host (macOS / Linux)

#include <time.h>
#include <sys/statvfs.h>

typedef struct { void (*fn)(void *); void *arg; } tramp_t;
static void *tramp(void *p) {
    tramp_t t = *(tramp_t *)p;
    free(p);
    t.fn(t.arg);
    return NULL;
}
int s2_thread_start(s2_thread *t, void (*fn)(void *), void *arg, int core) {
    (void)core;
    tramp_t *p = malloc(sizeof *p);
    if (!p) return -1;
    p->fn = fn; p->arg = arg;
    if (pthread_create(t, NULL, tramp, p) != 0) { free(p); return -1; }
    return 0;
}
void s2_thread_join(s2_thread *t) { pthread_join(*t, NULL); }

void s2_mutex_init(s2_mutex *m)   { pthread_mutex_init(m, NULL); }
void s2_mutex_lock(s2_mutex *m)   { pthread_mutex_lock(m); }
void s2_mutex_unlock(s2_mutex *m) { pthread_mutex_unlock(m); }
void s2_cond_init(s2_cond *c)     { pthread_cond_init(c, NULL); }
void s2_cond_wait(s2_cond *c, s2_mutex *m) { pthread_cond_wait(c, m); }
void s2_cond_signal(s2_cond *c)    { pthread_cond_signal(c); }
void s2_cond_broadcast(s2_cond *c) { pthread_cond_broadcast(c); }

uint64_t s2_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}
void s2_sleep_ms(uint32_t ms) { usleep(ms * 1000); }

uint64_t s2_free_space(const char *root) {
    struct statvfs sv;
    if (statvfs(root, &sv) == 0) return (uint64_t)sv.f_bavail * sv.f_frsize;
    return 0;
}
void s2_fsync(int fd) { fsync(fd); }

#endif
