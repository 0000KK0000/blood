/* Lock-free single-producer / single-consumer (SPSC) interleaved `float` frame ring.
 *
 * Invariants:
 * - `cap_frames` is a non-zero power of two and `cap_frames * channels * sizeof(float)` is
 *   strictly `<= BLOOD_AUDIO_MAX_RING_BYTES` (64 MiB), checked without integer overflow.
 * - Because `cap_frames` is a power of two, `(idx & mask) * channels` indexes whole frames and
 *   no multi-channel frame ever splits across the wraparound boundary.
 * - Wrapping modular unsigned `uint64_t` `write_frame` and `read_frame` live on separate 64-byte
 *   cache lines to avoid false sharing between producer and consumer. Because `BloodAudioRing` is
 *   64-byte aligned (`_Alignas(64)`), heap-allocating an enclosing struct requires 64-byte aligned
 *   allocation (e.g. `aligned_alloc` / `posix_memalign` / `_aligned_malloc`), not plain `malloc`.
 * - `blood_audio_ring_init` verifies `atomic_is_lock_free` on the counter objects so platforms
 *   without lock-free 64-bit atomics fail closed with `BLOOD_AUDIO_ERR_UNSUPPORTED`.
 * - Exactly one producer may call `write` / `write_sanitized` / `write_capture` concurrently,
 *   and exactly one consumer may call `read` / `read_playback` concurrently.
 * - Read/write paths perform zero allocations, locks, or syscalls, and guard every `memcpy` /
 *   `memset` against zero length or NULL pointers (C11 §7.24.1p2).
 * - Requires C11 DR 459 (const-qualified `atomic_load_explicit`), supported by Clang, GCC, and MSVC.
 * - `dropped_frames` and `xruns` are updated with relaxed atomics and do not form a single
 *   atomic multi-counter snapshot; callers requiring cross-field snapshot coherence must add
 *   their own snapshot discipline (e.g. seqlock or quiescent read).
 */
#ifndef BLOOD_AUDIO_RING_H
#define BLOOD_AUDIO_RING_H

#include "audio_host_abi.h"

#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct BloodAudioRing {
    float   *data;
    uint64_t cap_frames;
    uint64_t mask;
    uint32_t channels;
    uint32_t pad_;

    _Alignas(64) _Atomic uint64_t write_frame;
    _Alignas(64) _Atomic uint64_t read_frame;

    _Alignas(64) _Atomic uint64_t dropped_frames;
    _Atomic uint64_t              xruns;
} BloodAudioRing;

/* Replaces non-finite samples (`NaN`, `+/-Inf`) with `0.0f`; finite samples (including `-0.0f`
 * and values outside `[-1.0, 1.0]`) pass through unchanged (matching `audio.io.sanitize_sample`). */
static inline float blood_audio_sanitize_f32(float x) {
    return isfinite(x) ? x : 0.0f;
}

static inline uint64_t blood_audio_next_pow2(uint64_t n) {
    if (n == 0u || n > ((uint64_t)1u << 63)) {
        return 0u;
    }
    uint64_t p = 1u;
    while (p < n) {
        p <<= 1u;
    }
    return p;
}

static inline void blood_audio_ring_copy_safe(float *dst, const float *src, size_t samples) {
    if (samples == 0u || dst == NULL || src == NULL) {
        return;
    }
    memcpy(dst, src, samples * sizeof(float));
}

static inline void blood_audio_ring_copy_sanitized(float *dst, const float *src, size_t samples) {
    if (samples == 0u || dst == NULL || src == NULL) {
        return;
    }
    for (size_t i = 0u; i < samples; i++) {
        dst[i] = blood_audio_sanitize_f32(src[i]);
    }
}

static inline void blood_audio_ring_zero_safe(float *dst, size_t samples) {
    if (samples == 0u || dst == NULL) {
        return;
    }
    memset(dst, 0, samples * sizeof(float));
}

static inline void blood_audio_atomic_add_sat(_Atomic uint64_t *counter, uint64_t delta) {
    if (delta == 0u) {
        return;
    }
    uint64_t cur = atomic_load_explicit(counter, memory_order_relaxed);
    for (;;) {
        uint64_t next = (delta > UINT64_MAX - cur) ? UINT64_MAX : (cur + delta);
        if (atomic_compare_exchange_weak_explicit(
                counter, &cur, next, memory_order_relaxed, memory_order_relaxed)) {
            return;
        }
    }
}

/* Allocates and initializes a ring holding at least `min_frames` (rounded up to a power of two)
 * interleaved `float` frames of `channels` channels. Returns `BLOOD_AUDIO_OK`,
 * `BLOOD_AUDIO_ERR_INVALID` (bad args / overflow / exceeds `BLOOD_AUDIO_MAX_RING_BYTES`),
 * `BLOOD_AUDIO_ERR_UNSUPPORTED` (64-bit atomics are not lock-free), or `BLOOD_AUDIO_ERR_BACKEND`
 * (allocation failure). */
static inline int32_t blood_audio_ring_init(
    BloodAudioRing *r,
    uint64_t min_frames,
    uint32_t channels
) {
    if (r == NULL) {
        return BLOOD_AUDIO_ERR_INVALID;
    }
    memset(r, 0, sizeof(*r));
    atomic_init(&r->write_frame, 0u);
    atomic_init(&r->read_frame, 0u);
    atomic_init(&r->dropped_frames, 0u);
    atomic_init(&r->xruns, 0u);
    if (!atomic_is_lock_free(&r->write_frame) || !atomic_is_lock_free(&r->read_frame)) {
        return BLOOD_AUDIO_ERR_UNSUPPORTED;
    }
    if (min_frames == 0u || channels == 0u || channels > BLOOD_AUDIO_MAX_CHANNELS) {
        return BLOOD_AUDIO_ERR_INVALID;
    }
    uint64_t cap = blood_audio_next_pow2(min_frames);
    if (cap == 0u) {
        return BLOOD_AUDIO_ERR_INVALID;
    }
    uint64_t ch = (uint64_t)channels;
    if (cap > UINT64_MAX / ch) {
        return BLOOD_AUDIO_ERR_INVALID;
    }
    uint64_t total_samples = cap * ch;
    if (total_samples > BLOOD_AUDIO_MAX_RING_BYTES / (uint64_t)sizeof(float)) {
        return BLOOD_AUDIO_ERR_INVALID;
    }
    if (total_samples > (uint64_t)SIZE_MAX / (uint64_t)sizeof(float)) {
        return BLOOD_AUDIO_ERR_INVALID;
    }
    float *buf = (float *)calloc((size_t)total_samples, sizeof(float));
    if (buf == NULL) {
        return BLOOD_AUDIO_ERR_BACKEND;
    }
    r->data = buf;
    r->cap_frames = cap;
    r->mask = cap - 1u;
    r->channels = channels;
    return BLOOD_AUDIO_OK;
}

/* Frees the ring's backing buffer. Must only be called after producer and consumer have stopped. */
static inline void blood_audio_ring_destroy(BloodAudioRing *r) {
    if (r == NULL) {
        return;
    }
    free(r->data);
    memset(r, 0, sizeof(*r));
}

/* Resets read/write indices and xrun counters. Non-RT only; must not race with reader/writer. */
static inline void blood_audio_ring_reset(BloodAudioRing *r) {
    if (r == NULL) {
        return;
    }
    atomic_store_explicit(&r->write_frame, 0u, memory_order_relaxed);
    atomic_store_explicit(&r->read_frame, 0u, memory_order_relaxed);
    atomic_store_explicit(&r->dropped_frames, 0u, memory_order_relaxed);
    atomic_store_explicit(&r->xruns, 0u, memory_order_relaxed);
}

/* Modular unsigned occupancy supporting full `uint64_t` wraparound when `cap` is a power of two.
 * Because `cap <= BLOOD_AUDIO_MAX_RING_BYTES / 4 <= 2^24 << 2^64`, under valid SPSC operation
 * `(w - rd) <= cap`. Values above `cap` indicate a corrupt/skewed index pair and clamp cleanly
 * to `0` (when `w` is slightly behind `rd` modulo `2^64`) or `cap`. */
static inline uint64_t blood_audio_ring_diff_clamped(uint64_t w, uint64_t rd, uint64_t cap) {
    uint64_t used = w - rd;
    if (used <= cap) {
        return used;
    }
    return (used >= (uint64_t)0u - cap) ? 0u : cap;
}

/* Approximate buffered frame count safe to call from either side or a stats observer. */
static inline uint64_t blood_audio_ring_buffered(const BloodAudioRing *r) {
    if (r == NULL || r->cap_frames == 0u) {
        return 0u;
    }
    uint64_t rd = atomic_load_explicit(&r->read_frame, memory_order_acquire);
    uint64_t w = atomic_load_explicit(&r->write_frame, memory_order_acquire);
    return blood_audio_ring_diff_clamped(w, rd, r->cap_frames);
}

/* Producer-side available frame slots for writing. */
static inline uint64_t blood_audio_ring_available_write(const BloodAudioRing *r) {
    if (r == NULL || r->cap_frames == 0u) {
        return 0u;
    }
    uint64_t w = atomic_load_explicit(&r->write_frame, memory_order_relaxed);
    uint64_t rd = atomic_load_explicit(&r->read_frame, memory_order_acquire);
    uint64_t used = blood_audio_ring_diff_clamped(w, rd, r->cap_frames);
    return r->cap_frames - used;
}

/* Consumer-side available frames for reading. */
static inline uint64_t blood_audio_ring_available_read(const BloodAudioRing *r) {
    if (r == NULL || r->cap_frames == 0u) {
        return 0u;
    }
    uint64_t rd = atomic_load_explicit(&r->read_frame, memory_order_relaxed);
    uint64_t w = atomic_load_explicit(&r->write_frame, memory_order_acquire);
    return blood_audio_ring_diff_clamped(w, rd, r->cap_frames);
}

static inline uint64_t blood_audio_ring_write_impl(
    BloodAudioRing *r,
    const float *src,
    uint64_t frames,
    bool sanitize
) {
    if (r == NULL || r->data == NULL || r->cap_frames == 0u || src == NULL || frames == 0u) {
        return 0u;
    }
    uint64_t w = atomic_load_explicit(&r->write_frame, memory_order_relaxed);
    uint64_t rd = atomic_load_explicit(&r->read_frame, memory_order_acquire);
    uint64_t used = blood_audio_ring_diff_clamped(w, rd, r->cap_frames);
    uint64_t avail = r->cap_frames - used;
    uint64_t to_write = (frames < avail) ? frames : avail;
    if (to_write == 0u) {
        return 0u;
    }

    uint64_t ch = (uint64_t)r->channels;
    uint64_t start = w & r->mask;
    uint64_t first = r->cap_frames - start;
    if (first > to_write) {
        first = to_write;
    }
    uint64_t second = to_write - first;

    float *dst_first = r->data + (size_t)(start * ch);
    size_t first_samples = (size_t)(first * ch);
    if (sanitize) {
        blood_audio_ring_copy_sanitized(dst_first, src, first_samples);
    } else {
        blood_audio_ring_copy_safe(dst_first, src, first_samples);
    }
    if (second > 0u) {
        const float *src_second = src + first_samples;
        size_t second_samples = (size_t)(second * ch);
        if (sanitize) {
            blood_audio_ring_copy_sanitized(r->data, src_second, second_samples);
        } else {
            blood_audio_ring_copy_safe(r->data, src_second, second_samples);
        }
    }

    atomic_store_explicit(&r->write_frame, w + to_write, memory_order_release);
    return to_write;
}

/* Producer write: copies up to `frames` whole interleaved frames and returns frames written. */
static inline uint64_t blood_audio_ring_write(
    BloodAudioRing *r,
    const float *src,
    uint64_t frames
) {
    return blood_audio_ring_write_impl(r, src, frames, false);
}

/* Producer write for playback: sanitizes non-finite samples (`NaN`, `+/-Inf` -> `0.0f`). */
static inline uint64_t blood_audio_ring_write_sanitized(
    BloodAudioRing *r,
    const float *src,
    uint64_t frames
) {
    return blood_audio_ring_write_impl(r, src, frames, true);
}

/* Producer write for RT capture: writes as many frames as fit, drops the newest excess frames,
 * and increments `dropped_frames` and `xruns` when fewer than `frames` fit. */
static inline uint64_t blood_audio_ring_write_capture(
    BloodAudioRing *r,
    const float *src,
    uint64_t frames
) {
    if (r == NULL || r->data == NULL || r->cap_frames == 0u || src == NULL || frames == 0u) {
        return 0u;
    }
    uint64_t wrote = blood_audio_ring_write_impl(r, src, frames, false);
    if (wrote < frames) {
        blood_audio_atomic_add_sat(&r->dropped_frames, frames - wrote);
        blood_audio_atomic_add_sat(&r->xruns, 1u);
    }
    return wrote;
}

/* Consumer read: copies up to `frames` whole interleaved frames into `dst` and returns frames read. */
static inline uint64_t blood_audio_ring_read(
    BloodAudioRing *r,
    float *dst,
    uint64_t frames
) {
    if (r == NULL || r->data == NULL || r->cap_frames == 0u || dst == NULL || frames == 0u) {
        return 0u;
    }
    uint64_t rd = atomic_load_explicit(&r->read_frame, memory_order_relaxed);
    uint64_t w = atomic_load_explicit(&r->write_frame, memory_order_acquire);
    uint64_t avail = blood_audio_ring_diff_clamped(w, rd, r->cap_frames);
    uint64_t to_read = (frames < avail) ? frames : avail;
    if (to_read == 0u) {
        return 0u;
    }

    uint64_t ch = (uint64_t)r->channels;
    uint64_t start = rd & r->mask;
    uint64_t first = r->cap_frames - start;
    if (first > to_read) {
        first = to_read;
    }
    uint64_t second = to_read - first;

    const float *src_first = r->data + (size_t)(start * ch);
    size_t first_samples = (size_t)(first * ch);
    blood_audio_ring_copy_safe(dst, src_first, first_samples);
    if (second > 0u) {
        float *dst_second = dst + first_samples;
        size_t second_samples = (size_t)(second * ch);
        blood_audio_ring_copy_safe(dst_second, r->data, second_samples);
    }

    atomic_store_explicit(&r->read_frame, rd + to_read, memory_order_release);
    return to_read;
}

/* Consumer read for RT playback: reads up to `frames`, zero-fills any remaining tail frames
 * with silence, and increments `dropped_frames` and `xruns` on underrun. Returns frames read
 * from the ring (not counting injected silence). Rejects impossible `frames` whose byte size
 * would overflow `size_t` without consuming ring data or updating xrun counters. */
static inline uint64_t blood_audio_ring_read_playback(
    BloodAudioRing *r,
    float *dst,
    uint64_t frames
) {
    if (r == NULL || r->data == NULL || r->cap_frames == 0u || r->channels == 0u ||
        dst == NULL || frames == 0u) {
        return 0u;
    }
    uint64_t ch = (uint64_t)r->channels;
    if (frames > (uint64_t)SIZE_MAX / (uint64_t)sizeof(float) / ch) {
        return 0u;
    }
    uint64_t got = blood_audio_ring_read(r, dst, frames);
    if (got < frames) {
        uint64_t missing = frames - got;
        blood_audio_ring_zero_safe(dst + (size_t)(got * ch), (size_t)(missing * ch));
        blood_audio_atomic_add_sat(&r->dropped_frames, missing);
        blood_audio_atomic_add_sat(&r->xruns, 1u);
    }
    return got;
}

static inline void blood_audio_ring_counters(
    const BloodAudioRing *r,
    uint64_t *out_dropped,
    uint64_t *out_xruns
) {
    uint64_t dropped = (r != NULL) ? atomic_load_explicit(&r->dropped_frames, memory_order_relaxed) : 0u;
    uint64_t xruns = (r != NULL) ? atomic_load_explicit(&r->xruns, memory_order_relaxed) : 0u;
    if (out_dropped != NULL) {
        *out_dropped = dropped;
    }
    if (out_xruns != NULL) {
        *out_xruns = xruns;
    }
}

#endif /* BLOOD_AUDIO_RING_H */
