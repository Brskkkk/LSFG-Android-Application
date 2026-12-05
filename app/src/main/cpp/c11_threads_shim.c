// SPDX-License-Identifier: Apache-2.0
/*
 * C11 threads (<threads.h>) backfill for Android 10 (API 29).
 *
 * Root cause (device LM-G710, Adreno 630, Android 10): modern Mesa Turnip
 * drivers (Banners-Turnip libvulkan_freedreno.so, whitebelyash v32, and
 * Mr Purple vulkan.purple.so T30) are built with ANDROID_PLATFORM >= 30
 * against the C11 threads API. On API >= 30, <threads.h> declares real
 * functions (call_once, mtx_*, cnd_*, thrd_*, tss_*) exported from libc.so
 * with symbol version LIBC_R. On API < 30, <threads.h> instead provides
 * the same functions as static inlines (bits/threads_inlines.h) because
 * Android 10's libc.so has NO call_once@LIBC_R / mtx_*@LIBC_R / ... at all
 * (verified: NDK sysroot libc.so for API 29 lacks them; API 30+ has them).
 *
 * A driver built for API 30+ therefore fails dlopen on Android 10 with:
 *   cannot locate symbol "call_once" referenced by "vulkan.purple.so"
 * ...exactly what hook_impl.log showed for Mr Purple T30 on v0.1.7.
 *
 * The app already ships libc++_shared.so (ANDROID_STL=c++_shared), but that
 * library exports only the mangled libc++ internal
 * _ZNSt6__ndk111__call_onceERVmPvPFvS2_E, NOT plain C call_once, and the
 * Turnip drivers do not DT_NEEDED libc++_shared.so anyway (they need
 * call_once@LIBC_R from libc). Shipping libc++_shared.so cannot fix this.
 *
 * This shim provides the full C11 threads API as plain C symbols versioned
 * LIBC_R (see c11_threads.map), implemented on top of pthreads exactly as
 * bionic's own legacy static inlines do (bits/threads_inlines.h). It is
 * loaded with RTLD_GLOBAL into the AdrenoTools driver namespace BEFORE the
 * user's driver .so is dlopened (hook_impl.cpp) and into the app namespace
 * before adrenotools_open_libvulkan (adreno_driver_loader.cpp), so the
 * driver's undefined call_once@LIBC_R etc. resolve at dlopen time. On
 * Android 11+ the real libc symbols win by direct libc DT_NEEDED binding;
 * the shim is harmless there (its RTLD_GLOBAL symbols only matter for
 * versioned references the system libc cannot satisfy).
 *
 * Types match <threads.h> exactly: cnd_t=pthread_cond_t, thrd_t=pthread_t,
 * tss_t=pthread_key_t, mtx_t=pthread_mutex_t, once_flag=pthread_once_t.
 */

#include <pthread.h>
#include <errno.h>
#include <sched.h>
#include <stdlib.h>
#include <stdint.h>
#include <time.h>
#include <sys/cdefs.h>

typedef pthread_cond_t cnd_t;
typedef pthread_t thrd_t;
typedef pthread_key_t tss_t;
typedef pthread_mutex_t mtx_t;
typedef pthread_once_t once_flag;
typedef void (*tss_dtor_t)(void *);
typedef int (*thrd_start_t)(void *);

enum {
    mtx_plain = 0x1,
    mtx_recursive = 0x2,
    mtx_timed = 0x4,
};

enum {
    thrd_success = 0,
    thrd_busy = 1,
    thrd_error = 2,
    thrd_nomem = 3,
    thrd_timedout = 4,
};

static int __bionic_thrd_error(int pthread_code) {
    switch (pthread_code) {
        case 0: return 0;
        case ENOMEM: return thrd_nomem;
        case ETIMEDOUT: return thrd_timedout;
        case EBUSY: return thrd_busy;
        default: return thrd_error;
    }
}

void call_once(once_flag *flag, void (*function)(void)) {
    pthread_once(flag, function);
}

int cnd_broadcast(cnd_t *cond) {
    return __bionic_thrd_error(pthread_cond_broadcast(cond));
}

void cnd_destroy(cnd_t *cond) {
    pthread_cond_destroy(cond);
}

int cnd_init(cnd_t *cond) {
    return __bionic_thrd_error(pthread_cond_init(cond, NULL));
}

int cnd_signal(cnd_t *cond) {
    return __bionic_thrd_error(pthread_cond_signal(cond));
}

int cnd_timedwait(cnd_t *cond, mtx_t *mutex, const struct timespec *timeout) {
    return __bionic_thrd_error(pthread_cond_timedwait(cond, mutex, timeout));
}

int cnd_wait(cnd_t *cond, mtx_t *mutex) {
    return __bionic_thrd_error(pthread_cond_wait(cond, mutex));
}

void mtx_destroy(mtx_t *mutex) {
    pthread_mutex_destroy(mutex);
}

int mtx_init(mtx_t *mutex, int type) {
    int pthread_type = (type & mtx_recursive) ? PTHREAD_MUTEX_RECURSIVE
                                              : PTHREAD_MUTEX_NORMAL;
    type &= ~mtx_recursive;
    if (type != mtx_plain && type != mtx_timed) return thrd_error;

    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, pthread_type);
    return __bionic_thrd_error(pthread_mutex_init(mutex, &attr));
}

int mtx_lock(mtx_t *mutex) {
    return __bionic_thrd_error(pthread_mutex_lock(mutex));
}

int mtx_timedlock(mtx_t *mutex, const struct timespec *timeout) {
    return __bionic_thrd_error(pthread_mutex_timedlock(mutex, timeout));
}

int mtx_trylock(mtx_t *mutex) {
    return __bionic_thrd_error(pthread_mutex_trylock(mutex));
}

int mtx_unlock(mtx_t *mutex) {
    return __bionic_thrd_error(pthread_mutex_unlock(mutex));
}

struct __c11_thrd_data {
    thrd_start_t func;
    void *arg;
};

static void *__c11_thrd_trampoline(void *arg) {
    struct __c11_thrd_data data = *(struct __c11_thrd_data *)arg;
    free(arg);
    int result = data.func(data.arg);
    return (void *)(uintptr_t)result;
}

int thrd_create(thrd_t *thrd, thrd_start_t func, void *arg) {
    struct __c11_thrd_data *pthread_arg =
        (struct __c11_thrd_data *)malloc(sizeof(struct __c11_thrd_data));
    if (pthread_arg == NULL) return thrd_nomem;
    pthread_arg->func = func;
    pthread_arg->arg = arg;
    int result = __bionic_thrd_error(pthread_create(thrd, NULL, __c11_thrd_trampoline, pthread_arg));
    if (result != thrd_success) free(pthread_arg);
    return result;
}

thrd_t thrd_current(void) {
    return pthread_self();
}

int thrd_detach(thrd_t thrd) {
    return __bionic_thrd_error(pthread_detach(thrd));
}

int thrd_equal(thrd_t lhs, thrd_t rhs) {
    return pthread_equal(lhs, rhs);
}

void thrd_exit(int result) {
    pthread_exit((void *)(uintptr_t)result);
}

int thrd_join(thrd_t thrd, int *result) {
    void *pthread_result;
    if (pthread_join(thrd, &pthread_result) != 0) return thrd_error;
    if (result) *result = (int)(intptr_t)pthread_result;
    return thrd_success;
}

int thrd_sleep(const struct timespec *duration, struct timespec *remaining) {
    int rc = nanosleep(duration, remaining);
    if (rc == 0) return 0;
    return (errno == EINTR) ? -1 : -2;
}

void thrd_yield(void) {
    sched_yield();
}

int tss_create(tss_t *key, tss_dtor_t dtor) {
    return __bionic_thrd_error(pthread_key_create(key, dtor));
}

void tss_delete(tss_t key) {
    pthread_key_delete(key);
}

void *tss_get(tss_t key) {
    return pthread_getspecific(key);
}

int tss_set(tss_t key, void *value) {
    return __bionic_thrd_error(pthread_setspecific(key, value));
}
