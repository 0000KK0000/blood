/* 64-slot generation-tagged, borrow-counted handle table for native audio streams.
 *
 * Mirrors `pkg/ui/ui_host_table.h` without depending on `pkg/ui`:
 * - Handles pack `((uint64_t)gen << 32) | (uint64_t)(slot + 1)` with `gen != 0` (`0` skipped
 *   on `uint32_t` wraparound), so `0` is always invalid and stale handles are rejected across
 *   `UINT32_MAX` (`2^32 - 1`) distinct generations per slot (bounded wraparound protection, not
 *   infinite non-aliasing).
 * - Each entry tracks `state` (`FREE`, `LIVE`, `CLOSING`), `gen`, `borrows`, `payload`,
 *   optional `wake_fn`, and a per-slot non-RT `io_lock` that serializes concurrent direct
 *   `write` / `read` calls on the same stream (preserving SPSC) and is NEVER touched by the
 *   real-time audio thread.
 * - `begin_close` transitions `LIVE -> CLOSING` under the global mutex, invokes `wake_fn`
 *   **outside** the global mutex, waits until `borrows == 0`, and hands `payload` + `slot`
 *   back to the caller for OS stream teardown and `free` outside the global mutex.
 *   `finish_close(slot)` then bumps `gen` (skipping `0`) and resets `state = FREE`.
 *   Double-close returns `BLOOD_AUDIO_ERR_CLOSED` immediately.
 * - Backend integration contract for queued callers: `wake_fn` must publish a persistent
 *   cancellation/closing flag (e.g. atomic release) before signalling, and must not acquire
 *   `io_lock` or `table->mu`. Every borrower waiting under `io_lock` must check that persistent
 *   closing flag after acquiring `io_lock` and before blocking, so a second borrower queued behind
 *   a first borrower observes closure even after the one-shot wake is consumed.
 *
 * Lock ordering (strict):
 *   1. `table->mu` is only held briefly to inspect/update slot metadata; never acquire
 *      `slot->io_lock` or call `wake_fn` while holding `table->mu`.
 *   2. Callers acquire a borrow first, then optionally lock `slot->io_lock`, then unlock
 *      `slot->io_lock`, then release the borrow.
 */
#ifndef BLOOD_AUDIO_TABLE_H
#define BLOOD_AUDIO_TABLE_H

#include "audio_host_abi.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef void (*BloodAudioWakeFn)(void *payload);

typedef enum BloodAudioSlotState {
    BLOOD_AUDIO_SLOT_FREE    = 0,
    BLOOD_AUDIO_SLOT_LIVE    = 1,
    BLOOD_AUDIO_SLOT_CLOSING = 2
} BloodAudioSlotState;

typedef struct BloodAudioSlot {
    BloodAudioSlotState state;
    uint32_t            gen;
    uint32_t            borrows;
    uint32_t            pad_;
    void               *payload;
    BloodAudioWakeFn    wake_fn;
#if defined(_WIN32)
    SRWLOCK             io_lock;
#else
    pthread_mutex_t     io_lock;
#endif
} BloodAudioSlot;

typedef struct BloodAudioTable {
#if defined(_WIN32)
    SRWLOCK            mu;
    CONDITION_VARIABLE cv;
#else
    pthread_mutex_t    mu;
    pthread_cond_t     cv;
#endif
    BloodAudioSlot     slots[BLOOD_AUDIO_MAX_SLOTS];
} BloodAudioTable;

static inline int32_t blood_audio_table_init(BloodAudioTable *t) {
    if (t == NULL) {
        return BLOOD_AUDIO_ERR_INVALID;
    }
#if defined(_WIN32)
    InitializeSRWLock(&t->mu);
    InitializeConditionVariable(&t->cv);
#else
    if (pthread_mutex_init(&t->mu, NULL) != 0) {
        return BLOOD_AUDIO_ERR_BACKEND;
    }
    if (pthread_cond_init(&t->cv, NULL) != 0) {
        (void)pthread_mutex_destroy(&t->mu);
        return BLOOD_AUDIO_ERR_BACKEND;
    }
#endif
    for (uint32_t i = 0u; i < BLOOD_AUDIO_MAX_SLOTS; i++) {
        t->slots[i].state = BLOOD_AUDIO_SLOT_FREE;
        t->slots[i].gen = 1u;
        t->slots[i].borrows = 0u;
        t->slots[i].pad_ = 0u;
        t->slots[i].payload = NULL;
        t->slots[i].wake_fn = NULL;
#if defined(_WIN32)
        InitializeSRWLock(&t->slots[i].io_lock);
#else
        if (pthread_mutex_init(&t->slots[i].io_lock, NULL) != 0) {
            for (uint32_t j = 0u; j < i; j++) {
                (void)pthread_mutex_destroy(&t->slots[j].io_lock);
            }
            (void)pthread_cond_destroy(&t->cv);
            (void)pthread_mutex_destroy(&t->mu);
            return BLOOD_AUDIO_ERR_BACKEND;
        }
#endif
    }
    return BLOOD_AUDIO_OK;
}

static inline void blood_audio_table_destroy(BloodAudioTable *t) {
    if (t == NULL) {
        return;
    }
#if !defined(_WIN32)
    for (uint32_t i = 0u; i < BLOOD_AUDIO_MAX_SLOTS; i++) {
        (void)pthread_mutex_destroy(&t->slots[i].io_lock);
    }
    (void)pthread_cond_destroy(&t->cv);
    (void)pthread_mutex_destroy(&t->mu);
#else
    (void)t;
#endif
}

static inline void blood_audio_table_lock_(BloodAudioTable *t) {
#if defined(_WIN32)
    AcquireSRWLockExclusive(&t->mu);
#else
    (void)pthread_mutex_lock(&t->mu);
#endif
}

static inline void blood_audio_table_unlock_(BloodAudioTable *t) {
#if defined(_WIN32)
    ReleaseSRWLockExclusive(&t->mu);
#else
    (void)pthread_mutex_unlock(&t->mu);
#endif
}

static inline void blood_audio_table_wait_(BloodAudioTable *t) {
#if defined(_WIN32)
    (void)SleepConditionVariableSRW(&t->cv, &t->mu, INFINITE, 0u);
#else
    (void)pthread_cond_wait(&t->cv, &t->mu);
#endif
}

static inline void blood_audio_table_broadcast_(BloodAudioTable *t) {
#if defined(_WIN32)
    WakeAllConditionVariable(&t->cv);
#else
    (void)pthread_cond_broadcast(&t->cv);
#endif
}

/* Acquires the per-slot non-RT I/O serialization lock (callers must hold a borrow on `slot`). */
static inline void blood_audio_slot_io_lock(BloodAudioSlot *slot) {
    if (slot == NULL) {
        return;
    }
#if defined(_WIN32)
    AcquireSRWLockExclusive(&slot->io_lock);
#else
    (void)pthread_mutex_lock(&slot->io_lock);
#endif
}

static inline void blood_audio_slot_io_unlock(BloodAudioSlot *slot) {
    if (slot == NULL) {
        return;
    }
#if defined(_WIN32)
    ReleaseSRWLockExclusive(&slot->io_lock);
#else
    (void)pthread_mutex_unlock(&slot->io_lock);
#endif
}

static inline uint32_t blood_audio_next_gen_(uint32_t gen) {
    uint32_t next = gen + 1u;
    return (next == 0u) ? 1u : next;
}

static inline uint64_t blood_audio_pack_handle_(uint32_t gen, uint32_t idx) {
    return ((uint64_t)gen << 32) | (uint64_t)(idx + 1u);
}

static inline bool blood_audio_decode_handle_(
    uint64_t handle,
    uint32_t *out_idx,
    uint32_t *out_gen
) {
    uint32_t gen = (uint32_t)(handle >> 32);
    uint32_t low = (uint32_t)(handle & 0xFFFFFFFFuLL);
    if (gen == 0u || low == 0u || low > BLOOD_AUDIO_MAX_SLOTS) {
        return false;
    }
    *out_idx = low - 1u;
    *out_gen = gen;
    return true;
}

/* Allocates a free slot for non-NULL `payload` and optional `wake_fn`.
 * `out_handle` is required. Returns `BLOOD_AUDIO_OK`, `BLOOD_AUDIO_ERR_INVALID`, or
 * `BLOOD_AUDIO_ERR_BUSY`. */
static inline int32_t blood_audio_table_alloc(
    BloodAudioTable *t,
    void *payload,
    BloodAudioWakeFn wake_fn,
    uint64_t *out_handle
) {
    if (out_handle != NULL) {
        *out_handle = 0u;
    }
    if (t == NULL || payload == NULL || out_handle == NULL) {
        return BLOOD_AUDIO_ERR_INVALID;
    }
    int32_t rc = BLOOD_AUDIO_ERR_BUSY;
    blood_audio_table_lock_(t);
    for (uint32_t i = 0u; i < BLOOD_AUDIO_MAX_SLOTS; i++) {
        BloodAudioSlot *s = &t->slots[i];
        if (s->state == BLOOD_AUDIO_SLOT_FREE && s->borrows == 0u) {
            if (s->gen == 0u) {
                s->gen = 1u;
            }
            s->state = BLOOD_AUDIO_SLOT_LIVE;
            s->payload = payload;
            s->wake_fn = wake_fn;
            *out_handle = blood_audio_pack_handle_(s->gen, i);
            rc = BLOOD_AUDIO_OK;
            break;
        }
    }
    blood_audio_table_unlock_(t);
    return rc;
}

/* Acquires a borrow on `handle`. Both `out_payload` and `out_slot` are required (so callers
 * cannot strand an unreleasable borrow or lose the payload pointer). Returns `BLOOD_AUDIO_OK`,
 * `BLOOD_AUDIO_ERR_INVALID` (NULL argument), `BLOOD_AUDIO_ERR_BUSY` (borrow counter saturated
 * at `UINT32_MAX`), or `BLOOD_AUDIO_ERR_CLOSED` (handle is `0`, malformed, stale, free, or
 * closing). */
static inline int32_t blood_audio_table_acquire(
    BloodAudioTable *t,
    uint64_t handle,
    void **out_payload,
    BloodAudioSlot **out_slot
) {
    if (out_payload != NULL) {
        *out_payload = NULL;
    }
    if (out_slot != NULL) {
        *out_slot = NULL;
    }
    if (t == NULL || out_payload == NULL || out_slot == NULL) {
        return BLOOD_AUDIO_ERR_INVALID;
    }
    uint32_t idx = 0u;
    uint32_t gen = 0u;
    if (!blood_audio_decode_handle_(handle, &idx, &gen)) {
        return BLOOD_AUDIO_ERR_CLOSED;
    }
    int32_t rc = BLOOD_AUDIO_ERR_CLOSED;
    blood_audio_table_lock_(t);
    BloodAudioSlot *s = &t->slots[idx];
    if (s->state == BLOOD_AUDIO_SLOT_LIVE && s->gen == gen) {
        if (s->borrows == UINT32_MAX) {
            rc = BLOOD_AUDIO_ERR_BUSY;
        } else {
            s->borrows++;
            *out_payload = s->payload;
            *out_slot = s;
            rc = BLOOD_AUDIO_OK;
        }
    }
    blood_audio_table_unlock_(t);
    return rc;
}

/* Releases a borrow previously obtained from `blood_audio_table_acquire`. */
static inline void blood_audio_table_release(BloodAudioTable *t, BloodAudioSlot *slot) {
    if (t == NULL || slot == NULL) {
        return;
    }
    blood_audio_table_lock_(t);
    if (slot->borrows > 0u) {
        slot->borrows--;
        if (slot->state == BLOOD_AUDIO_SLOT_CLOSING && slot->borrows == 0u) {
            blood_audio_table_broadcast_(t);
        }
    }
    blood_audio_table_unlock_(t);
}

/* Atomically marks `handle` closing, invokes `wake_fn(payload)` outside `table->mu` when set,
 * and waits until all active borrows drain to `0`. Both `out_payload` and `out_slot` are required
 * so callers cannot strand a slot in `CLOSING` or drop ownership of `payload`. On `BLOOD_AUDIO_OK`,
 * the caller owns `*out_payload` exclusively, tears down OS resources outside `table->mu`, and
 * MUST finish by calling `blood_audio_table_finish_close(t, *out_slot)`. Returns
 * `BLOOD_AUDIO_ERR_INVALID` (NULL argument) or `BLOOD_AUDIO_ERR_CLOSED` on invalid, stale, or
 * already-closing handles (safe for concurrent/duplicate closes).
 *
 * Caller must NOT currently hold a borrow on `handle` (would deadlock waiting on itself). */
static inline int32_t blood_audio_table_begin_close(
    BloodAudioTable *t,
    uint64_t handle,
    void **out_payload,
    BloodAudioSlot **out_slot
) {
    if (out_payload != NULL) {
        *out_payload = NULL;
    }
    if (out_slot != NULL) {
        *out_slot = NULL;
    }
    if (t == NULL || out_payload == NULL || out_slot == NULL) {
        return BLOOD_AUDIO_ERR_INVALID;
    }
    uint32_t idx = 0u;
    uint32_t gen = 0u;
    if (!blood_audio_decode_handle_(handle, &idx, &gen)) {
        return BLOOD_AUDIO_ERR_CLOSED;
    }
    blood_audio_table_lock_(t);
    BloodAudioSlot *s = &t->slots[idx];
    if (s->state != BLOOD_AUDIO_SLOT_LIVE || s->gen != gen) {
        blood_audio_table_unlock_(t);
        return BLOOD_AUDIO_ERR_CLOSED;
    }
    s->state = BLOOD_AUDIO_SLOT_CLOSING;
    void *payload = s->payload;
    BloodAudioWakeFn wake_fn = s->wake_fn;
    blood_audio_table_unlock_(t);

    if (wake_fn != NULL) {
        wake_fn(payload);
    }

    blood_audio_table_lock_(t);
    while (s->borrows > 0u) {
        blood_audio_table_wait_(t);
    }
    blood_audio_table_unlock_(t);

    *out_payload = payload;
    *out_slot = s;
    return BLOOD_AUDIO_OK;
}

/* Completes closing a slot returned by `blood_audio_table_begin_close`, advancing `gen`
 * (skipping `0`) and returning the slot to `FREE`. */
static inline void blood_audio_table_finish_close(BloodAudioTable *t, BloodAudioSlot *slot) {
    if (t == NULL || slot == NULL) {
        return;
    }
    blood_audio_table_lock_(t);
    slot->payload = NULL;
    slot->wake_fn = NULL;
    slot->gen = blood_audio_next_gen_(slot->gen);
    slot->state = BLOOD_AUDIO_SLOT_FREE;
    blood_audio_table_unlock_(t);
}

#endif /* BLOOD_AUDIO_TABLE_H */
