/* Lockless RT-to-waiter monotonic wake signal using a C11 two-SC-fence Dekker barrier.
 *
 * Guarantees (when used with the single-waiter protocol below):
 * - No user-space mutex and no heap allocation on the wake path.
 * - Zero notification syscalls on the wake path when no waiter is armed (and a single
 *   non-blocking OS signal — plus `EINTR` retry on Linux `eventfd` `write` — when `armed`
 *   transitions `1 -> 0`). Note: the Linux wake path is non-blocking rather than formally
 *   wait-free because of the OS call and `EINTR` retry.
 * - Zero lost wakes under the C11 memory model: `arm` stores `armed = 1` followed by an
 *   `atomic_thread_fence(memory_order_seq_cst)` before the caller re-checks its predicate;
 *   `wake` executes an `atomic_thread_fence(memory_order_seq_cst)` after the caller publishes
 *   its predicate and before loading `armed`. By C11 §7.17.3 (SC fence ordering), either the waiter's fence
 *   precedes the waker's fence in the SC total order (so `wake` sees `armed == 1`) or the
 *   waker's fence precedes the waiter's fence (so the waiter's predicate load sees the publish).
 * - Spurious wakes (e.g. a delayed OS token from a prior disarmed/timed-out wait) are permitted;
 *   callers MUST re-check their persistent predicate in a loop using the same absolute deadline.
 * - On Linux under strict `-std=c11`, translation units including this header must define
 *   `_POSIX_C_SOURCE >= 200809L` (or pass `-D_POSIX_C_SOURCE=200809L`) before any system header
 *   so `clock_gettime` and `CLOCK_MONOTONIC` are declared.
 * - Because `BloodAudioSignal` is 64-byte aligned (`_Alignas(64)`), heap-allocating an enclosing
 *   struct requires 64-byte aligned allocation (not plain `malloc`/`calloc`).
 *
 * Protocol (single waiter at a time):
 *   1. `blood_audio_signal_arm(s)`
 *   2. Re-check shared persistent predicate (e.g. ring occupancy, atomic closing flag).
 *   3. If true, call `blood_audio_signal_disarm(s)` and break.
 *   4. Otherwise call `blood_audio_signal_wait_until_ms(s, deadline_ms)` (or `wait_ms`).
 *      Returns `BLOOD_AUDIO_WAIT_WOKEN`, `BLOOD_AUDIO_WAIT_TIMEOUT`, or `BLOOD_AUDIO_WAIT_ERROR`.
 */
#ifndef BLOOD_AUDIO_SIGNAL_H
#define BLOOD_AUDIO_SIGNAL_H

#include "audio_host_abi.h"

#include <limits.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/kern_return.h>
#include <mach/mach_init.h>
#include <mach/semaphore.h>
#include <mach/task.h>
#include <time.h>
#else
#include <errno.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>
#endif

typedef enum BloodAudioWaitResult {
    BLOOD_AUDIO_WAIT_WOKEN   = 0,
    BLOOD_AUDIO_WAIT_TIMEOUT = 1,
    BLOOD_AUDIO_WAIT_ERROR   = 2
} BloodAudioWaitResult;

typedef struct BloodAudioSignal {
    _Alignas(64) _Atomic uint32_t armed;
#if defined(_WIN32)
    HANDLE event;
#elif defined(__APPLE__)
    semaphore_t sem;
    bool        valid;
#else
    int efd;
#endif
} BloodAudioSignal;

/* Returns monotonic clock timestamp in milliseconds (never jumps on wall-clock adjustment). */
static inline uint64_t blood_audio_now_ms(void) {
#if defined(_WIN32)
    return (uint64_t)GetTickCount64();
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    uint64_t sec = (ts.tv_sec > 0) ? (uint64_t)ts.tv_sec : 0u;
    uint64_t nsec = (ts.tv_nsec > 0) ? (uint64_t)ts.tv_nsec : 0u;
    if (sec > UINT64_MAX / 1000u) {
        return UINT64_MAX;
    }
    uint64_t ms = sec * 1000u;
    uint64_t add = nsec / 1000000u;
    return (add > UINT64_MAX - ms) ? UINT64_MAX : (ms + add);
#endif
}

/* Computes a monotonic deadline `now + timeout_ms`, saturating at `BLOOD_AUDIO_TIMEOUT_INFINITE`. */
static inline uint64_t blood_audio_deadline_ms(uint64_t timeout_ms) {
    if (timeout_ms == BLOOD_AUDIO_TIMEOUT_INFINITE) {
        return BLOOD_AUDIO_TIMEOUT_INFINITE;
    }
    uint64_t now = blood_audio_now_ms();
    if (timeout_ms >= BLOOD_AUDIO_TIMEOUT_INFINITE - now) {
        return BLOOD_AUDIO_TIMEOUT_INFINITE;
    }
    return now + timeout_ms;
}

static inline int32_t blood_audio_signal_init(BloodAudioSignal *s) {
    if (s == NULL) {
        return BLOOD_AUDIO_ERR_INVALID;
    }
    memset(s, 0, sizeof(*s));
#if !defined(_WIN32) && !defined(__APPLE__)
    s->efd = -1;
#endif
    atomic_init(&s->armed, 0u);
    if (!atomic_is_lock_free(&s->armed)) {
        return BLOOD_AUDIO_ERR_UNSUPPORTED;
    }
#if defined(_WIN32)
    s->event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (s->event == NULL) {
        return BLOOD_AUDIO_ERR_BACKEND;
    }
#elif defined(__APPLE__)
    kern_return_t kr = semaphore_create(mach_task_self(), &s->sem, SYNC_POLICY_FIFO, 0);
    if (kr != KERN_SUCCESS) {
        s->valid = false;
        return BLOOD_AUDIO_ERR_BACKEND;
    }
    s->valid = true;
#else
    s->efd = eventfd(0u, EFD_NONBLOCK | EFD_CLOEXEC);
    if (s->efd < 0) {
        return BLOOD_AUDIO_ERR_BACKEND;
    }
#endif
    return BLOOD_AUDIO_OK;
}

/* Destroys the signal. Requires complete quiescence of the waiter and ALL potential wakers,
 * including RT callbacks that may have claimed `armed` (`1 -> 0`) but not yet issued their OS
 * notification. A completed wait or disarm does NOT establish this; stop/join callbacks first. */
static inline void blood_audio_signal_destroy(BloodAudioSignal *s) {
    if (s == NULL) {
        return;
    }
#if defined(_WIN32)
    if (s->event != NULL) {
        CloseHandle(s->event);
        s->event = NULL;
    }
#elif defined(__APPLE__)
    if (s->valid) {
        (void)semaphore_destroy(mach_task_self(), s->sem);
        s->valid = false;
    }
#else
    if (s->efd >= 0) {
        (void)close(s->efd);
        s->efd = -1;
    }
#endif
    atomic_store_explicit(&s->armed, 0u, memory_order_relaxed);
}

static inline bool blood_audio_signal_is_valid_(const BloodAudioSignal *s) {
    if (s == NULL) {
        return false;
    }
#if defined(_WIN32)
    return s->event != NULL && s->event != INVALID_HANDLE_VALUE;
#elif defined(__APPLE__)
    return s->valid;
#else
    return s->efd >= 0;
#endif
}

/* Arms the signal before re-checking the caller's predicate.
 * Emits a trailing `seq_cst` fence to pair with `blood_audio_signal_wake`'s leading `seq_cst`
 * fence (two-SC-fence Dekker store-buffering barrier, C11 §7.17.3). */
static inline void blood_audio_signal_arm(BloodAudioSignal *s) {
    if (s == NULL) {
        return;
    }
    atomic_store_explicit(&s->armed, 1u, memory_order_seq_cst);
    atomic_thread_fence(memory_order_seq_cst);
}

/* Drains any pending OS token without blocking (called by waiter only). */
static inline void blood_audio_signal_drain_nonblock(BloodAudioSignal *s) {
#if defined(_WIN32)
    if (s->event != NULL) {
        (void)WaitForSingleObject(s->event, 0u);
    }
#elif defined(__APPLE__)
    if (s->valid) {
        mach_timespec_t zero = { 0u, 0 };
        while (semaphore_timedwait(s->sem, zero) == KERN_SUCCESS) {
            /* drain any coalesced prior wake */
        }
    }
#else
    if (s->efd >= 0) {
        for (;;) {
            uint64_t val = 0u;
            ssize_t n = read(s->efd, &val, sizeof(val));
            if (n < 0 && errno == EINTR) {
                continue;
            }
            break;
        }
    }
#endif
}

/* Disarms the signal when the caller's predicate became true before blocking. */
static inline void blood_audio_signal_disarm(BloodAudioSignal *s) {
    if (s == NULL) {
        return;
    }
    uint32_t prev = atomic_exchange_explicit(&s->armed, 0u, memory_order_acq_rel);
    if (prev == 0u) {
        /* A concurrent waker won the 1 -> 0 transition; consume any token already queued. */
        blood_audio_signal_drain_nonblock(s);
    }
}

/* Non-blocking wake safe to call from a real-time audio thread after publishing shared state.
 * Issues no OS syscall when `armed == 0`. */
static inline void blood_audio_signal_wake(BloodAudioSignal *s) {
    if (s == NULL) {
        return;
    }
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&s->armed, memory_order_acquire) == 0u) {
        return;
    }
    if (atomic_exchange_explicit(&s->armed, 0u, memory_order_acq_rel) != 1u) {
        return;
    }
#if defined(_WIN32)
    if (s->event != NULL) {
        (void)SetEvent(s->event);
    }
#elif defined(__APPLE__)
    if (s->valid) {
        (void)semaphore_signal(s->sem);
    }
#else
    if (s->efd >= 0) {
        uint64_t one = 1u;
        ssize_t n;
        do {
            n = write(s->efd, &one, sizeof(one));
        } while (n < 0 && errno == EINTR);
        (void)n;
    }
#endif
}

/* Waits until woken or until `blood_audio_now_ms() >= deadline_ms` (where
 * `BLOOD_AUDIO_TIMEOUT_INFINITE` waits indefinitely). Caller must have called `arm` and
 * re-checked its predicate before calling this. Always leaves `armed == 0`.
 * Returns `BLOOD_AUDIO_WAIT_WOKEN` if woken (including when a concurrent waker claimed
 * `armed` before teardown, or on a spurious wake), `BLOOD_AUDIO_WAIT_TIMEOUT` on finite deadline
 * expiry, or `BLOOD_AUDIO_WAIT_ERROR` on invalid signal / OS wait failure. */
static inline BloodAudioWaitResult blood_audio_signal_wait_until_ms(
    BloodAudioSignal *s,
    uint64_t deadline_ms
) {
    if (!blood_audio_signal_is_valid_(s)) {
        if (s != NULL) {
            (void)atomic_exchange_explicit(&s->armed, 0u, memory_order_acq_rel);
        }
        return BLOOD_AUDIO_WAIT_ERROR;
    }
    if (atomic_load_explicit(&s->armed, memory_order_acquire) == 0u) {
        blood_audio_signal_drain_nonblock(s);
        return BLOOD_AUDIO_WAIT_WOKEN;
    }
    BloodAudioWaitResult res = BLOOD_AUDIO_WAIT_TIMEOUT;
    for (;;) {
        uint64_t rem_ms = 0u;
        if (deadline_ms == BLOOD_AUDIO_TIMEOUT_INFINITE) {
            rem_ms = BLOOD_AUDIO_TIMEOUT_INFINITE;
        } else {
            uint64_t now = blood_audio_now_ms();
            if (now >= deadline_ms) {
                res = BLOOD_AUDIO_WAIT_TIMEOUT;
                break;
            }
            rem_ms = deadline_ms - now;
        }

#if defined(_WIN32)
        if (s->event == NULL) {
            res = BLOOD_AUDIO_WAIT_ERROR;
            break;
        }
        DWORD wait_ms;
        bool full_wait = true;
        if (rem_ms == BLOOD_AUDIO_TIMEOUT_INFINITE) {
            wait_ms = INFINITE;
        } else if (rem_ms > (uint64_t)(INFINITE - 1u)) {
            wait_ms = INFINITE - 1u;
            full_wait = false;
        } else {
            wait_ms = (DWORD)rem_ms;
        }
        DWORD rc = WaitForSingleObject(s->event, wait_ms);
        if (rc == WAIT_OBJECT_0) {
            res = BLOOD_AUDIO_WAIT_WOKEN;
            break;
        }
        if (rc == WAIT_TIMEOUT && !full_wait) {
            continue;
        }
        res = (rc == WAIT_TIMEOUT && deadline_ms != BLOOD_AUDIO_TIMEOUT_INFINITE)
            ? BLOOD_AUDIO_WAIT_TIMEOUT
            : BLOOD_AUDIO_WAIT_ERROR;
        break;
#elif defined(__APPLE__)
        if (!s->valid) {
            res = BLOOD_AUDIO_WAIT_ERROR;
            break;
        }
        kern_return_t kr;
        bool full_wait = true;
        if (rem_ms == BLOOD_AUDIO_TIMEOUT_INFINITE) {
            kr = semaphore_wait(s->sem);
        } else {
            uint64_t secs = rem_ms / 1000u;
            uint64_t frac_ms = rem_ms % 1000u;
            if (secs > (uint64_t)UINT_MAX) {
                secs = (uint64_t)UINT_MAX;
                frac_ms = 0u;
                full_wait = false;
            }
            mach_timespec_t ts;
            ts.tv_sec = (unsigned int)secs;
            ts.tv_nsec = (clock_res_t)(frac_ms * 1000000u);
            kr = semaphore_timedwait(s->sem, ts);
        }
        if (kr == KERN_SUCCESS) {
            res = BLOOD_AUDIO_WAIT_WOKEN;
            break;
        }
        if (kr == KERN_ABORTED) {
            continue;
        }
        if (kr == KERN_OPERATION_TIMED_OUT && !full_wait) {
            continue;
        }
        res = (kr == KERN_OPERATION_TIMED_OUT && deadline_ms != BLOOD_AUDIO_TIMEOUT_INFINITE)
            ? BLOOD_AUDIO_WAIT_TIMEOUT
            : BLOOD_AUDIO_WAIT_ERROR;
        break;
#else
        if (s->efd < 0) {
            res = BLOOD_AUDIO_WAIT_ERROR;
            break;
        }
        struct pollfd pfd;
        pfd.fd = s->efd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int wait_ms;
        bool full_wait = true;
        if (rem_ms == BLOOD_AUDIO_TIMEOUT_INFINITE) {
            wait_ms = -1;
        } else if (rem_ms > (uint64_t)INT_MAX) {
            wait_ms = INT_MAX;
            full_wait = false;
        } else {
            wait_ms = (int)rem_ms;
        }
        int rc = poll(&pfd, 1u, wait_ms);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            res = BLOOD_AUDIO_WAIT_ERROR;
            break;
        }
        if (rc > 0) {
            if ((pfd.revents & POLLIN) != 0) {
                blood_audio_signal_drain_nonblock(s);
                res = BLOOD_AUDIO_WAIT_WOKEN;
            } else {
                res = BLOOD_AUDIO_WAIT_ERROR;
            }
            break;
        }
        if (!full_wait) {
            continue;
        }
        res = (deadline_ms != BLOOD_AUDIO_TIMEOUT_INFINITE)
            ? BLOOD_AUDIO_WAIT_TIMEOUT
            : BLOOD_AUDIO_WAIT_ERROR;
        break;
#endif
    }
    /* Atomically arbitrate teardown against a concurrent waker so a wake that already claimed
     * `armed` (1 -> 0) before the waiter cleared it is never misreported as a timeout. */
    uint32_t prev = atomic_exchange_explicit(&s->armed, 0u, memory_order_acq_rel);
    if (res != BLOOD_AUDIO_WAIT_WOKEN) {
        blood_audio_signal_drain_nonblock(s);
        if (res == BLOOD_AUDIO_WAIT_TIMEOUT && prev == 0u) {
            res = BLOOD_AUDIO_WAIT_WOKEN;
        }
    }
    return res;
}

/* Convenience wrapper computing a monotonic deadline for `timeout_ms`.
 * `timeout_ms == 0` returns immediately (`WOKEN` if already woken, `TIMEOUT` otherwise). */
static inline BloodAudioWaitResult blood_audio_signal_wait_ms(
    BloodAudioSignal *s,
    uint64_t timeout_ms
) {
    if (!blood_audio_signal_is_valid_(s)) {
        if (s != NULL) {
            (void)atomic_exchange_explicit(&s->armed, 0u, memory_order_acq_rel);
        }
        return BLOOD_AUDIO_WAIT_ERROR;
    }
    if (timeout_ms == 0u) {
        uint32_t prev = atomic_exchange_explicit(&s->armed, 0u, memory_order_acq_rel);
        if (prev == 0u) {
            blood_audio_signal_drain_nonblock(s);
            return BLOOD_AUDIO_WAIT_WOKEN;
        }
        return BLOOD_AUDIO_WAIT_TIMEOUT;
    }
    return blood_audio_signal_wait_until_ms(s, blood_audio_deadline_ms(timeout_ms));
}

#endif /* BLOOD_AUDIO_SIGNAL_H */
