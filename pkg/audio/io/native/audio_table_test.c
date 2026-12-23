/* Standalone C11 tests for `audio_table.h` (exhaustion, ABA safety, gen-wrap,
 * nullable-out rejection, borrow saturation, double-close idempotency, and concurrent
 * borrow + close wakeup/drain). */
#if !defined(_WIN32) && !defined(__APPLE__)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#elif defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#endif

#include "audio_signal.h"
#include "audio_table.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
typedef HANDLE TestThread;
typedef unsigned (__stdcall *TestThreadFn)(void *);
static bool test_thread_start(TestThread *t, TestThreadFn fn, void *arg) {
    uintptr_t h = _beginthreadex(NULL, 0u, fn, arg, 0u, NULL);
    if (h == 0u) return false;
    *t = (HANDLE)h;
    return true;
}
static void test_thread_join(TestThread t) {
    (void)WaitForSingleObject(t, INFINITE);
    (void)CloseHandle(t);
}
static void test_sleep_ms(uint32_t ms) {
    Sleep(ms);
}
#else
#include <pthread.h>
#include <time.h>
typedef pthread_t TestThread;
typedef void *(*TestThreadFn)(void *);
static bool test_thread_start(TestThread *t, TestThreadFn fn, void *arg) {
    return pthread_create(t, NULL, fn, arg) == 0;
}
static void test_thread_join(TestThread t) {
    (void)pthread_join(t, NULL);
}
static void test_sleep_ms(uint32_t ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    (void)nanosleep(&ts, NULL);
}
#endif

static void test_exhaustion_and_aba(void) {
    BloodAudioTable tbl;
    assert(blood_audio_table_init(NULL) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_table_init(&tbl) == BLOOD_AUDIO_OK);

    int payloads[BLOOD_AUDIO_MAX_SLOTS + 1u];
    uint64_t handles[BLOOD_AUDIO_MAX_SLOTS];

    /* Handle 0, gen == 0, slot == 0, slot > MAX rejected; NULL out pointers rejected. */
    void *p = NULL;
    BloodAudioSlot *slot = NULL;
    assert(blood_audio_table_acquire(&tbl, 0u, &p, &slot) == BLOOD_AUDIO_ERR_CLOSED);
    assert(blood_audio_table_acquire(&tbl, 1u, &p, &slot) == BLOOD_AUDIO_ERR_CLOSED);
    assert(blood_audio_table_acquire(&tbl, (uint64_t)1u << 32, &p, &slot) == BLOOD_AUDIO_ERR_CLOSED);
    assert(blood_audio_table_acquire(&tbl, ((uint64_t)1u << 32) | (BLOOD_AUDIO_MAX_SLOTS + 1u), &p, &slot) == BLOOD_AUDIO_ERR_CLOSED);
    assert(blood_audio_table_alloc(&tbl, NULL, NULL, &handles[0]) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_table_alloc(&tbl, &payloads[0], NULL, NULL) == BLOOD_AUDIO_ERR_INVALID);

    for (uint32_t i = 0u; i < BLOOD_AUDIO_MAX_SLOTS; i++) {
        payloads[i] = (int)i;
        assert(blood_audio_table_alloc(&tbl, &payloads[i], NULL, &handles[i]) == BLOOD_AUDIO_OK);
        assert(handles[i] != 0u);
    }

    uint64_t extra = 99u;
    assert(blood_audio_table_alloc(&tbl, &payloads[BLOOD_AUDIO_MAX_SLOTS], NULL, &extra) == BLOOD_AUDIO_ERR_BUSY);
    assert(extra == 0u);

    /* Mandatory output pointers in acquire / begin_close cannot be NULL. */
    uint64_t old_h = handles[0];
    assert(blood_audio_table_acquire(NULL, old_h, &p, &slot) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_table_acquire(&tbl, old_h, NULL, &slot) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_table_acquire(&tbl, old_h, &p, NULL) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_table_begin_close(NULL, old_h, &p, &slot) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_table_begin_close(&tbl, old_h, NULL, &slot) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_table_begin_close(&tbl, old_h, &p, NULL) == BLOOD_AUDIO_ERR_INVALID);

    /* Borrow saturation reports ERR_BUSY (not ERR_CLOSED). */
    blood_audio_table_lock_(&tbl);
    tbl.slots[0].borrows = UINT32_MAX;
    blood_audio_table_unlock_(&tbl);
    assert(blood_audio_table_acquire(&tbl, old_h, &p, &slot) == BLOOD_AUDIO_ERR_BUSY);
    blood_audio_table_lock_(&tbl);
    tbl.slots[0].borrows = 0u;
    blood_audio_table_unlock_(&tbl);

    /* Close slot 0 and re-allocate; stale handle must be rejected (ABA-safe). */
    BloodAudioSlot *closing_slot = NULL;
    assert(blood_audio_table_begin_close(&tbl, old_h, &p, &closing_slot) == BLOOD_AUDIO_OK);
    assert(p == &payloads[0] && closing_slot != NULL);
    /* Double-close while CLOSING fails closed. */
    assert(blood_audio_table_begin_close(&tbl, old_h, &p, &slot) == BLOOD_AUDIO_ERR_CLOSED);
    assert(p == NULL && slot == NULL);
    blood_audio_table_finish_close(&tbl, closing_slot);
    /* Double-close after FREE fails closed. */
    assert(blood_audio_table_begin_close(&tbl, old_h, &p, &slot) == BLOOD_AUDIO_ERR_CLOSED);

    uint64_t new_h = 0u;
    assert(blood_audio_table_alloc(&tbl, &payloads[BLOOD_AUDIO_MAX_SLOTS], NULL, &new_h) == BLOOD_AUDIO_OK);
    assert(new_h != old_h);
    assert(blood_audio_table_acquire(&tbl, old_h, &p, &slot) == BLOOD_AUDIO_ERR_CLOSED);
    assert(blood_audio_table_acquire(&tbl, new_h, &p, &slot) == BLOOD_AUDIO_OK);
    assert(p == &payloads[BLOOD_AUDIO_MAX_SLOTS]);
    blood_audio_slot_io_lock(slot);
    blood_audio_slot_io_unlock(slot);
    blood_audio_table_release(&tbl, slot);

    /* Test uint32_t generation wraparound skipping 0. */
    handles[0] = new_h;
    for (uint32_t i = 0u; i < BLOOD_AUDIO_MAX_SLOTS; i++) {
        assert(blood_audio_table_begin_close(&tbl, handles[i], &p, &slot) == BLOOD_AUDIO_OK);
        blood_audio_table_finish_close(&tbl, slot);
    }

    blood_audio_table_lock_(&tbl);
    tbl.slots[0].gen = UINT32_MAX;
    blood_audio_table_unlock_(&tbl);

    uint64_t wrap_a = 0u;
    uint64_t wrap_b = 0u;
    assert(blood_audio_table_alloc(&tbl, &payloads[0], NULL, &wrap_a) == BLOOD_AUDIO_OK);
    assert((uint32_t)(wrap_a >> 32) == UINT32_MAX);
    assert(blood_audio_table_begin_close(&tbl, wrap_a, &p, &slot) == BLOOD_AUDIO_OK);
    blood_audio_table_finish_close(&tbl, slot);
    assert(blood_audio_table_alloc(&tbl, &payloads[1], NULL, &wrap_b) == BLOOD_AUDIO_OK);
    assert((uint32_t)(wrap_b >> 32) == 1u);
    assert(wrap_b != wrap_a);
    assert(blood_audio_table_begin_close(&tbl, wrap_b, &p, &slot) == BLOOD_AUDIO_OK);
    blood_audio_table_finish_close(&tbl, slot);

    blood_audio_table_destroy(&tbl);
}

typedef struct StreamBox {
    BloodAudioTable *table;
    uint64_t         magic;
    uint64_t         live_handle;
    _Atomic bool     closing;
    _Atomic uint32_t woken_calls;
    _Atomic uint32_t active_borrowers;
    _Atomic uint32_t entered;
} StreamBox;

static void stream_box_wake(void *ptr) {
    StreamBox *box = (StreamBox *)ptr;
    atomic_store_explicit(&box->closing, true, memory_order_release);
    atomic_fetch_add_explicit(&box->woken_calls, 1u, memory_order_relaxed);
    /* Verify table lock is NOT held when wake_fn executes by calling acquire on the live handle
     * (must lock table->mu, observe CLOSING, and return ERR_CLOSED without deadlocking). */
    void *dummy_p = NULL;
    BloodAudioSlot *dummy_s = NULL;
    assert(blood_audio_table_acquire(box->table, box->live_handle, &dummy_p, &dummy_s) == BLOOD_AUDIO_ERR_CLOSED);
}

typedef struct BorrowerArg {
    BloodAudioTable *table;
    uint64_t         handle;
} BorrowerArg;

#if defined(_WIN32)
static unsigned __stdcall borrower_fn(void *arg) {
#else
static void *borrower_fn(void *arg) {
#endif
    BorrowerArg *ba = (BorrowerArg *)arg;
    for (;;) {
        void *p = NULL;
        BloodAudioSlot *slot = NULL;
        int32_t rc = blood_audio_table_acquire(ba->table, ba->handle, &p, &slot);
        if (rc != BLOOD_AUDIO_OK) {
            assert(rc == BLOOD_AUDIO_ERR_CLOSED);
            break;
        }
        StreamBox *box = (StreamBox *)p;
        atomic_fetch_add_explicit(&box->active_borrowers, 1u, memory_order_relaxed);
        atomic_fetch_add_explicit(&box->entered, 1u, memory_order_release);
        /* Reading magic must never UAF because close waits for all borrows to drain. */
        assert(box->magic == 0xC0FFEE123456789AuLL);
        blood_audio_slot_io_lock(slot);
        assert(box->magic == 0xC0FFEE123456789AuLL);
        if (!atomic_load_explicit(&box->closing, memory_order_acquire)) {
            test_sleep_ms(1u);
        }
        blood_audio_slot_io_unlock(slot);
        atomic_fetch_sub_explicit(&box->active_borrowers, 1u, memory_order_relaxed);
        blood_audio_table_release(ba->table, slot);
    }
    return 0;
}

typedef struct CloserArg {
    BloodAudioTable *table;
    uint64_t         handle;
    _Atomic uint32_t wins;
} CloserArg;

#if defined(_WIN32)
static unsigned __stdcall closer_fn(void *arg) {
#else
static void *closer_fn(void *arg) {
#endif
    CloserArg *ca = (CloserArg *)arg;
    void *p = NULL;
    BloodAudioSlot *slot = NULL;
    int32_t rc = blood_audio_table_begin_close(ca->table, ca->handle, &p, &slot);
    if (rc == BLOOD_AUDIO_OK) {
        StreamBox *box = (StreamBox *)p;
        assert(atomic_load_explicit(&box->active_borrowers, memory_order_acquire) == 0u);
        assert(atomic_load_explicit(&box->woken_calls, memory_order_acquire) == 1u);
        box->magic = 0u;
        free(box);
        blood_audio_table_finish_close(ca->table, slot);
        atomic_fetch_add_explicit(&ca->wins, 1u, memory_order_relaxed);
    } else {
        assert(rc == BLOOD_AUDIO_ERR_CLOSED);
    }
    return 0;
}

static void test_concurrent_borrow_and_close(void) {
    BloodAudioTable tbl;
    assert(blood_audio_table_init(&tbl) == BLOOD_AUDIO_OK);

    for (uint32_t round = 0u; round < 16u; round++) {
        StreamBox *box = (StreamBox *)calloc(1u, sizeof(StreamBox));
        assert(box != NULL);
        box->table = &tbl;
        box->magic = 0xC0FFEE123456789AuLL;
        atomic_init(&box->closing, false);
        atomic_init(&box->woken_calls, 0u);
        atomic_init(&box->active_borrowers, 0u);
        atomic_init(&box->entered, 0u);

        uint64_t h = 0u;
        assert(blood_audio_table_alloc(&tbl, box, stream_box_wake, &h) == BLOOD_AUDIO_OK);
        box->live_handle = h;

        BorrowerArg ba = { &tbl, h };
        TestThread borrowers[8];
        for (uint32_t i = 0u; i < 8u; i++) {
            assert(test_thread_start(&borrowers[i], borrower_fn, &ba));
        }

        while (atomic_load_explicit(&box->entered, memory_order_acquire) < 8u) {
            test_sleep_ms(1u);
        }

        CloserArg ca = { &tbl, h, 0u };
        atomic_init(&ca.wins, 0u);
        TestThread closers[3];
        for (uint32_t i = 0u; i < 3u; i++) {
            assert(test_thread_start(&closers[i], closer_fn, &ca));
        }
        for (uint32_t i = 0u; i < 3u; i++) {
            test_thread_join(closers[i]);
        }
        for (uint32_t i = 0u; i < 8u; i++) {
            test_thread_join(borrowers[i]);
        }
        assert(atomic_load_explicit(&ca.wins, memory_order_acquire) == 1u);
    }

    blood_audio_table_destroy(&tbl);
}

int main(void) {
    test_exhaustion_and_aba();
    test_concurrent_borrow_and_close();
    return 0;
}
