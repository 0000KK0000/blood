/* Standalone C11 tests for `audio_ring.h` and `audio_signal.h`.
 * Zero audio hardware is opened; zero audible output is produced. */
#if !defined(_WIN32) && !defined(__APPLE__)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#elif defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#endif

#include "audio_ring.h"
#include "audio_signal.h"

#include <assert.h>
#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
#else
#include <pthread.h>
#include <sched.h>
#include <time.h>
typedef pthread_t TestThread;
typedef void *(*TestThreadFn)(void *);
static bool test_thread_start(TestThread *t, TestThreadFn fn, void *arg) {
    return pthread_create(t, NULL, fn, arg) == 0;
}
static void test_thread_join(TestThread t) {
    (void)pthread_join(t, NULL);
}
#endif

static void test_ring_init_validation(void) {
    BloodAudioRing r;
    assert(blood_audio_ring_init(NULL, 64u, 2u) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_ring_init(&r, 0u, 2u) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_ring_init(&r, 64u, 0u) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_ring_init(&r, 64u, BLOOD_AUDIO_MAX_CHANNELS + 1u) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_ring_init(&r, UINT64_MAX, 1u) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_ring_init(&r, ((uint64_t)1u << 63) + 1u, 1u) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_ring_init(&r, (uint64_t)1u << 62, 4u) == BLOOD_AUDIO_ERR_INVALID);

    /* Exact 64 MiB boundary (16,777,216 mono float frames). */
    uint64_t max_mono = BLOOD_AUDIO_MAX_RING_BYTES / (uint64_t)sizeof(float);
    assert(blood_audio_ring_init(&r, max_mono, 1u) == BLOOD_AUDIO_OK);
    assert(r.cap_frames == max_mono);
    blood_audio_ring_destroy(&r);

    assert(blood_audio_ring_init(&r, max_mono + 1u, 1u) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_ring_init(&r, max_mono, 2u) == BLOOD_AUDIO_ERR_INVALID);

    /* Non-power-of-two rounds up. */
    assert(blood_audio_ring_init(&r, 5u, 2u) == BLOOD_AUDIO_OK);
    assert(r.cap_frames == 8u);
    assert(r.mask == 7u);
    blood_audio_ring_destroy(&r);

    /* NULL / zero-length / overflowing playback-size safety (no memcpy/memset UB). */
    assert(blood_audio_ring_init(&r, 4u, 2u) == BLOOD_AUDIO_OK);
    float dummy[4] = { 1.0f, 2.0f, 3.0f, 4.0f };
    assert(blood_audio_ring_write(&r, NULL, 2u) == 0u);
    assert(blood_audio_ring_write(&r, dummy, 0u) == 0u);
    assert(blood_audio_ring_write(&r, NULL, 0u) == 0u);
    assert(blood_audio_ring_read(&r, NULL, 2u) == 0u);
    assert(blood_audio_ring_read(&r, dummy, 0u) == 0u);
    assert(blood_audio_ring_read(&r, NULL, 0u) == 0u);
    assert(blood_audio_ring_write_capture(&r, NULL, 4u) == 0u);
    assert(blood_audio_ring_read_playback(&r, NULL, 4u) == 0u);

    assert(blood_audio_ring_write(&r, dummy, 2u) == 2u);
    uint64_t huge = ((uint64_t)SIZE_MAX / (uint64_t)sizeof(float) / 2u) + 1u;
    assert(blood_audio_ring_read_playback(&r, dummy, huge) == 0u);
    assert(blood_audio_ring_buffered(&r) == 2u);
    uint64_t dropped = 0u;
    uint64_t xruns = 0u;
    blood_audio_ring_counters(&r, &dropped, &xruns);
    assert(dropped == 0u && xruns == 0u);

    assert(blood_audio_ring_buffered(NULL) == 0u);
    assert(blood_audio_ring_available_read(NULL) == 0u);
    assert(blood_audio_ring_available_write(NULL) == 0u);
    blood_audio_ring_destroy(&r);

    /* Default-device wire sentinel helper. */
    const uint8_t nul_sentinel[1] = { 0u };
    const uint8_t explicit_dev[2] = { 'h', 'w' };
    assert(blood_audio_is_default_device(NULL, 0u));
    assert(blood_audio_is_default_device(nul_sentinel, 0u));
    assert(blood_audio_is_default_device(nul_sentinel, 1u));
    assert(!blood_audio_is_default_device(explicit_dev, 2u));
    assert(!blood_audio_is_default_device(NULL, 1024u));
}

static void test_ring_fifo_and_wraparound(void) {
    const uint32_t channel_counts[] = { 1u, 2u, 3u, 6u };
    for (size_t ci = 0u; ci < sizeof(channel_counts) / sizeof(channel_counts[0]); ci++) {
        uint32_t ch = channel_counts[ci];
        BloodAudioRing r;
        assert(blood_audio_ring_init(&r, 7u, ch) == BLOOD_AUDIO_OK);
        assert(r.cap_frames == 8u);

        float in_buf[11u * 6u];
        float out_buf[11u * 6u];
        uint32_t next_in = 1u;
        uint32_t next_out = 1u;

        for (uint32_t step = 0u; step < 64u; step++) {
            uint64_t want_w = (step % 5u) + 1u;
            for (uint64_t f = 0u; f < want_w; f++) {
                for (uint32_t c = 0u; c < ch; c++) {
                    in_buf[f * ch + c] = (float)(next_in + f) * 10.0f + (float)c;
                }
            }
            uint64_t wrote = blood_audio_ring_write(&r, in_buf, want_w);
            next_in += (uint32_t)wrote;
            assert(blood_audio_ring_buffered(&r) <= r.cap_frames);

            uint64_t want_r = ((step * 3u) % 6u) + 1u;
            uint64_t got = blood_audio_ring_read(&r, out_buf, want_r);
            for (uint64_t f = 0u; f < got; f++) {
                for (uint32_t c = 0u; c < ch; c++) {
                    float expected = (float)(next_out + f) * 10.0f + (float)c;
                    assert(out_buf[f * ch + c] == expected);
                }
            }
            next_out += (uint32_t)got;
        }
        while (next_out < next_in) {
            uint64_t got = blood_audio_ring_read(&r, out_buf, 8u);
            assert(got > 0u);
            for (uint64_t f = 0u; f < got; f++) {
                for (uint32_t c = 0u; c < ch; c++) {
                    float expected = (float)(next_out + f) * 10.0f + (float)c;
                    assert(out_buf[f * ch + c] == expected);
                }
            }
            next_out += (uint32_t)got;
        }
        assert(blood_audio_ring_buffered(&r) == 0u);
        assert(blood_audio_ring_available_write(&r) == 8u);
        blood_audio_ring_destroy(&r);
    }

    /* Full uint64_t wraparound across UINT64_MAX -> 0 without stalling. */
    BloodAudioRing r;
    assert(blood_audio_ring_init(&r, 4u, 2u) == BLOOD_AUDIO_OK);
    uint64_t near_max = UINT64_MAX - 1u;
    atomic_store_explicit(&r.write_frame, near_max, memory_order_relaxed);
    atomic_store_explicit(&r.read_frame, near_max, memory_order_relaxed);
    float src[8] = { 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f, 8.0f };
    assert(blood_audio_ring_write(&r, src, 4u) == 4u);
    assert(blood_audio_ring_buffered(&r) == 4u);
    assert(blood_audio_ring_available_write(&r) == 0u);
    float dst[8] = { 0.0f };
    assert(blood_audio_ring_read(&r, dst, 4u) == 4u);
    for (uint32_t i = 0u; i < 8u; i++) {
        assert(dst[i] == src[i]);
    }
    assert(blood_audio_ring_buffered(&r) == 0u);
    assert(blood_audio_ring_available_write(&r) == 4u);
    blood_audio_ring_destroy(&r);
}

static void test_ring_xruns_and_sanitize(void) {
    BloodAudioRing r;
    assert(blood_audio_ring_init(&r, 4u, 2u) == BLOOD_AUDIO_OK);

    /* Sanitize non-finite samples while preserving finite values (including > 1.0). */
    float dirty[8] = {
        0.5f, (float)NAN,
        (float)INFINITY, -(float)INFINITY,
        -2.5f, 3.25f,
        -0.0f, 1.0f
    };
    assert(blood_audio_ring_write_sanitized(&r, dirty, 4u) == 4u);
    float clean[8];
    assert(blood_audio_ring_read(&r, clean, 4u) == 4u);
    assert(clean[0] == 0.5f);
    assert(clean[1] == 0.0f);
    assert(clean[2] == 0.0f);
    assert(clean[3] == 0.0f);
    assert(clean[4] == -2.5f);
    assert(clean[5] == 3.25f);
    assert(clean[6] == 0.0f);
    assert(clean[7] == 1.0f);

    /* Drop-newest capture accounting. */
    float cap_in[12];
    for (uint32_t i = 0u; i < 12u; i++) {
        cap_in[i] = (float)(i + 1u);
    }
    assert(blood_audio_ring_write_capture(&r, cap_in, 3u) == 3u);
    assert(blood_audio_ring_write_capture(&r, cap_in + 6u, 3u) == 1u);
    uint64_t dropped = 0u;
    uint64_t xruns = 0u;
    blood_audio_ring_counters(&r, &dropped, &xruns);
    assert(dropped == 2u && xruns == 1u);
    float cap_out[8];
    assert(blood_audio_ring_read(&r, cap_out, 4u) == 4u);
    for (uint32_t i = 0u; i < 8u; i++) {
        assert(cap_out[i] == (float)(i + 1u));
    }

    /* Reset clears indices and counters. */
    blood_audio_ring_reset(&r);
    blood_audio_ring_counters(&r, &dropped, &xruns);
    assert(dropped == 0u && xruns == 0u && blood_audio_ring_buffered(&r) == 0u);

    /* Underrun playback fills tail with silence and records counters. */
    float pb_in[4] = { 0.25f, -0.25f, 0.75f, -0.75f };
    assert(blood_audio_ring_write(&r, pb_in, 2u) == 2u);
    float pb_out[8];
    for (uint32_t i = 0u; i < 8u; i++) {
        pb_out[i] = 99.0f;
    }
    assert(blood_audio_ring_read_playback(&r, pb_out, 4u) == 2u);
    assert(pb_out[0] == 0.25f && pb_out[1] == -0.25f);
    assert(pb_out[2] == 0.75f && pb_out[3] == -0.75f);
    assert(pb_out[4] == 0.0f && pb_out[5] == 0.0f);
    assert(pb_out[6] == 0.0f && pb_out[7] == 0.0f);
    blood_audio_ring_counters(&r, &dropped, &xruns);
    assert(dropped == 2u && xruns == 1u);

    /* Skewed/corrupt index defense: slightly-behind write clamps to 0, far-ahead clamps to cap. */
    atomic_store_explicit(&r.read_frame, 100u, memory_order_relaxed);
    atomic_store_explicit(&r.write_frame, 98u, memory_order_relaxed);
    assert(blood_audio_ring_buffered(&r) == 0u);
    assert(blood_audio_ring_available_read(&r) == 0u);
    assert(blood_audio_ring_available_write(&r) == r.cap_frames);

    atomic_store_explicit(&r.read_frame, 100u, memory_order_relaxed);
    atomic_store_explicit(&r.write_frame, 150u, memory_order_relaxed);
    assert(blood_audio_ring_buffered(&r) == r.cap_frames);
    assert(blood_audio_ring_available_read(&r) == r.cap_frames);
    assert(blood_audio_ring_available_write(&r) == 0u);

    blood_audio_ring_destroy(&r);
}

typedef struct SpscCtx {
    BloodAudioRing ring;
    uint64_t       total_frames;
} SpscCtx;

#if defined(_WIN32)
static unsigned __stdcall spsc_producer(void *arg) {
#else
static void *spsc_producer(void *arg) {
#endif
    SpscCtx *ctx = (SpscCtx *)arg;
    float chunk[64u * 2u];
    uint64_t sent = 0u;
    while (sent < ctx->total_frames) {
        uint64_t rem = ctx->total_frames - sent;
        uint64_t batch = (rem < 64u) ? rem : 64u;
        for (uint64_t i = 0u; i < batch; i++) {
            uint32_t seq = (uint32_t)((sent + i) & 0xFFFFFu);
            chunk[i * 2u] = (float)seq;
            chunk[i * 2u + 1u] = -(float)seq;
        }
        uint64_t off = 0u;
        while (off < batch) {
            uint64_t w = blood_audio_ring_write(&ctx->ring, chunk + off * 2u, batch - off);
            off += w;
            if (w == 0u) {
#if defined(_WIN32)
                SwitchToThread();
#else
                sched_yield();
#endif
            }
        }
        sent += batch;
    }
    return 0;
}

static void test_ring_spsc_stress(void) {
    SpscCtx ctx;
    ctx.total_frames = 1000000u;
    assert(blood_audio_ring_init(&ctx.ring, 256u, 2u) == BLOOD_AUDIO_OK);
    TestThread prod;
    assert(test_thread_start(&prod, spsc_producer, &ctx));

    float chunk[37u * 2u];
    uint64_t recvd = 0u;
    while (recvd < ctx.total_frames) {
        uint64_t got = blood_audio_ring_read(&ctx.ring, chunk, 37u);
        for (uint64_t i = 0u; i < got; i++) {
            uint32_t seq = (uint32_t)((recvd + i) & 0xFFFFFu);
            assert(chunk[i * 2u] == (float)seq);
            assert(chunk[i * 2u + 1u] == -(float)seq);
        }
        recvd += got;
        if (got == 0u) {
#if defined(_WIN32)
            SwitchToThread();
#else
            sched_yield();
#endif
        }
    }
    test_thread_join(prod);
    assert(blood_audio_ring_buffered(&ctx.ring) == 0u);
    blood_audio_ring_destroy(&ctx.ring);
}

typedef struct SignalCtx {
    BloodAudioSignal sig;
    _Atomic uint64_t seq;
    _Atomic uint64_t ack;
    uint64_t         bursts;
    _Atomic bool     stop;
} SignalCtx;

#if defined(_WIN32)
static unsigned __stdcall signal_waker(void *arg) {
#else
static void *signal_waker(void *arg) {
#endif
    SignalCtx *ctx = (SignalCtx *)arg;
    for (uint64_t i = 1u; i <= ctx->bursts; i++) {
        while (atomic_load_explicit(&ctx->ack, memory_order_acquire) + 1u < i) {
            if (atomic_load_explicit(&ctx->stop, memory_order_relaxed)) {
                return 0;
            }
        }
        atomic_store_explicit(&ctx->seq, i, memory_order_release);
        blood_audio_signal_wake(&ctx->sig);
    }
    return 0;
}

static void test_signal_timeout_and_stress(void) {
    BloodAudioSignal sig;
    assert(blood_audio_signal_init(NULL) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_signal_wait_ms(NULL, 0u) == BLOOD_AUDIO_WAIT_ERROR);
    assert(blood_audio_signal_wait_until_ms(NULL, BLOOD_AUDIO_TIMEOUT_INFINITE) == BLOOD_AUDIO_WAIT_ERROR);
    assert(blood_audio_signal_init(&sig) == BLOOD_AUDIO_OK);

    /* Zero timeout returns immediately without hanging. */
    blood_audio_signal_arm(&sig);
    assert(blood_audio_signal_wait_ms(&sig, 0u) == BLOOD_AUDIO_WAIT_TIMEOUT);

    /* Monotonic timed wait (~20 ms). */
    uint64_t t0 = blood_audio_now_ms();
    blood_audio_signal_arm(&sig);
    BloodAudioWaitResult wres = blood_audio_signal_wait_ms(&sig, 20u);
    uint64_t elapsed = blood_audio_now_ms() - t0;
    assert(wres == BLOOD_AUDIO_WAIT_TIMEOUT);
    assert(elapsed >= 15u);

    /* Wake before wait completes immediately (including past deadline / infinite). */
    blood_audio_signal_arm(&sig);
    blood_audio_signal_wake(&sig);
    assert(blood_audio_signal_wait_until_ms(&sig, 0u) == BLOOD_AUDIO_WAIT_WOKEN);

    /* Disarm when predicate already became true. */
    blood_audio_signal_arm(&sig);
    blood_audio_signal_disarm(&sig);
    blood_audio_signal_wake(&sig);
    blood_audio_signal_arm(&sig);
    assert(blood_audio_signal_wait_ms(&sig, 0u) == BLOOD_AUDIO_WAIT_TIMEOUT);

    /* Zero-lost-wake stress across 5,000 bursts (tight Dekker race). */
    SignalCtx ctx;
    assert(blood_audio_signal_init(&ctx.sig) == BLOOD_AUDIO_OK);
    atomic_init(&ctx.seq, 0u);
    atomic_init(&ctx.ack, 0u);
    atomic_init(&ctx.stop, false);
    ctx.bursts = 5000u;

    TestThread waker;
    assert(test_thread_start(&waker, signal_waker, &ctx));
    for (uint64_t i = 1u; i <= ctx.bursts; i++) {
        uint64_t deadline = blood_audio_deadline_ms(5000u);
        for (;;) {
            if (atomic_load_explicit(&ctx.seq, memory_order_acquire) >= i) {
                break;
            }
            blood_audio_signal_arm(&ctx.sig);
            if (atomic_load_explicit(&ctx.seq, memory_order_acquire) >= i) {
                blood_audio_signal_disarm(&ctx.sig);
                break;
            }
            BloodAudioWaitResult r = blood_audio_signal_wait_until_ms(&ctx.sig, deadline);
            if (r != BLOOD_AUDIO_WAIT_WOKEN) {
                atomic_store_explicit(&ctx.stop, true, memory_order_relaxed);
                assert(r == BLOOD_AUDIO_WAIT_WOKEN && "lost wake or wait error in AudioSignal stress test");
            }
        }
        atomic_store_explicit(&ctx.ack, i, memory_order_release);
    }
    test_thread_join(waker);
    blood_audio_signal_destroy(&ctx.sig);

    /* Waiting on a destroyed signal reports WAIT_ERROR, never WOKEN/TIMEOUT (even unarmed or 0ms). */
    blood_audio_signal_destroy(&sig);
    assert(blood_audio_signal_wait_ms(&sig, 0u) == BLOOD_AUDIO_WAIT_ERROR);
    assert(blood_audio_signal_wait_until_ms(&sig, 0u) == BLOOD_AUDIO_WAIT_ERROR);
    blood_audio_signal_arm(&sig);
    assert(blood_audio_signal_wait_until_ms(&sig, BLOOD_AUDIO_TIMEOUT_INFINITE) == BLOOD_AUDIO_WAIT_ERROR);
}

int main(void) {
    test_ring_init_validation();
    test_ring_fifo_and_wraparound();
    test_ring_xruns_and_sanitize();
    test_ring_spsc_stress();
    test_signal_timeout_and_stress();
    return 0;
}
