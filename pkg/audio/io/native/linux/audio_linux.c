/* Linux ALSA backend for `audio.io.native` (`pkg/audio/io/native/linux/audio_linux.c`).
 *
 * Loads `libasound.so.2` lazily at runtime via `dlopen(RTLD_LAZY | RTLD_LOCAL)` so builds need
 * zero `-dev` audio headers, work across raw ALSA, PipeWire (`pipewire-alsa`), and PulseAudio
 * (`alsa-plugins`), emit no `DT_NEEDED` on `libasound.so.2`, and fail closed with
 * `BLOOD_AUDIO_ERR_UNSUPPORTED` when `libasound.so.2` is absent.
 *
 * Mitigations and invariants:
 * - Runs `snd_pcm_open`, `hw_params` negotiation, and `snd_pcm_prepare` on the spawned ALSA
 *   worker thread while `blood_audio_open` waits on a `CLOCK_MONOTONIC` condition variable up to
 *   `open_timeout_ms` (measured from entry; the one-time process-wide `dlopen` itself runs under
 *   `pthread_once` so it is never abandoned mid-loader lock). Timed-out opens and timed-out
 *   post-`table_alloc` aborts detach (never `pthread_cancel` inside `libasound`). An atomic
 *   pre-spawn permit counter caps concurrent in-flight plus orphaned opens at
 *   `BLOOD_AUDIO_MAX_ORPHANS` (8), strictly enforcing `<= 8` detached workers under contention.
 * - POSIX deferred thread cancellation is disabled around native ownership transitions and
 *   restored before return so external cancellation cannot strand locks, borrows, or workers.
 * - Dedicated worker thread drains capture continuously into the SPSC ring and drives playback
 *   with `poll([stop_efd, ...snd_pcm_poll_descriptors])` (or bounded `snd_pcm_wait` fallback when
 *   the PCM reports 0 or > 16 poll descriptors), using pre-allocated scratch buffers (zero
 *   backend-owned heap allocation inside the streaming loop). Continuously ready clockless PCMs
 *   (such as ALSA's `null` plugin) are paced with an interruptible monotonic `poll(stop_efd)`.
 * - Pause attempts `snd_pcm_pause` (loaded optionally) when supported and falls back to
 *   `snd_pcm_drop` + `snd_pcm_prepare` (which discards ALSA's hardware buffer; any unsubmitted
 *   scratch-buffer suffix stays intact).
 * - Recovers `-EPIPE` via `snd_pcm_recover` and `-ESTRPIPE` via bounded, interruptible
 *   `snd_pcm_resume` retries (falling back to `snd_pcm_prepare`), preserves unsubmitted playback
 *   scratch frames across successful recovery, retries `-EAGAIN` on capture start/recovery with
 *   bounded interruptible backoff, bounds consecutive recoveries, and transitions fatal device
 *   loss (`-ENODEV`, `-ENXIO`, `-EIO`, unrecoverable errors) to `BLOOD_AUDIO_STATE_DISCONNECTED`.
 * - `blood_audio_drain` waits until both the ring and any dequeued, not-yet-submitted playback
 *   application frames reach `0`.
 * - Intentionally does NOT call `snd_lib_error_set_handler`, because ALSA's error handler is
 *   process-global state that could clobber a host application's handler or race across libraries.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#ifndef BLOOD_AUDIO_ABI_DECLS_ONLY
#include "audio_host_abi.h"
#include "audio_ring.h"
#include "audio_signal.h"
#include "audio_table.h"

#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>
#else
#include <poll.h>
#include <stddef.h>
#endif /* BLOOD_AUDIO_ABI_DECLS_ONLY */

/* Opaque ALSA types, enum-compatible C11 underlying integer types (Linux ABI: nonnegative ALSA
 * enums are compatible with `unsigned int`; `snd_pcm_format_t` includes `UNKNOWN = -1` and is
 * compatible with `int`), and ABI-frozen constants. Both values and exact function-pointer
 * compatibility are verified against `<alsa/asoundlib.h>` in `linux_tests.blood`. */
typedef struct _snd_pcm snd_pcm_t;
typedef struct _snd_pcm_hw_params snd_pcm_hw_params_t;
typedef unsigned long snd_pcm_uframes_t;
typedef long snd_pcm_sframes_t;
typedef unsigned int blood_snd_pcm_stream_t;
typedef unsigned int blood_snd_pcm_access_t;
typedef int blood_snd_pcm_format_t;
typedef unsigned int blood_snd_pcm_state_t;

#define BLOOD_SND_PCM_STREAM_PLAYBACK       0u
#define BLOOD_SND_PCM_STREAM_CAPTURE        1u
#define BLOOD_SND_PCM_NONBLOCK              0x00000001
#define BLOOD_SND_PCM_ACCESS_RW_INTERLEAVED 3u

#define BLOOD_SND_PCM_FORMAT_S16_LE   2
#define BLOOD_SND_PCM_FORMAT_S16_BE   3
#define BLOOD_SND_PCM_FORMAT_FLOAT_LE 14
#define BLOOD_SND_PCM_FORMAT_FLOAT_BE 15

#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && \
    __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define BLOOD_SND_PCM_FORMAT_S16_NATIVE   BLOOD_SND_PCM_FORMAT_S16_BE
#define BLOOD_SND_PCM_FORMAT_FLOAT_NATIVE BLOOD_SND_PCM_FORMAT_FLOAT_BE
#else
#define BLOOD_SND_PCM_FORMAT_S16_NATIVE   BLOOD_SND_PCM_FORMAT_S16_LE
#define BLOOD_SND_PCM_FORMAT_FLOAT_NATIVE BLOOD_SND_PCM_FORMAT_FLOAT_LE
#endif

#define BLOOD_SND_PCM_STATE_OPEN         0u
#define BLOOD_SND_PCM_STATE_SETUP        1u
#define BLOOD_SND_PCM_STATE_PREPARED     2u
#define BLOOD_SND_PCM_STATE_RUNNING      3u
#define BLOOD_SND_PCM_STATE_XRUN         4u
#define BLOOD_SND_PCM_STATE_DRAINING     5u
#define BLOOD_SND_PCM_STATE_PAUSED       6u
#define BLOOD_SND_PCM_STATE_SUSPENDED    7u
#define BLOOD_SND_PCM_STATE_DISCONNECTED 8u

/* Backend limits & defaults (defaults match `pkg/audio/io/io.blood`). */
#define BLOOD_AUDIO_DEFAULT_RATE          48000u
#define BLOOD_AUDIO_DEFAULT_OUT_BUF_MS    100u
#define BLOOD_AUDIO_DEFAULT_IN_BUF_MS     2000u
#define BLOOD_AUDIO_DEFAULT_OPEN_MS       5000u
#define BLOOD_AUDIO_MAX_ORPHANS           8u
#define BLOOD_AUDIO_MAX_HW_PARAMS_BYTES   65536u
#define BLOOD_AUDIO_MIN_PERIOD_FRAMES     64u
#define BLOOD_AUDIO_MAX_PERIOD_FRAMES     65536u
#define BLOOD_AUDIO_TARGET_MAX_PERIOD     4096u
#define BLOOD_AUDIO_MAX_POLL_FDS          16
#define BLOOD_AUDIO_FALLBACK_WAIT_MS      10
#define BLOOD_AUDIO_POLL_SAFETY_MS        250
#define BLOOD_AUDIO_MAX_RESUME_RETRIES    50u
#define BLOOD_AUDIO_MAX_START_RETRIES     50u
#define BLOOD_AUDIO_MAX_RECOVER_RETRIES   20u
#define BLOOD_AUDIO_MAX_CONSEC_RECOVERIES 8u
#define BLOOD_AUDIO_FAST_STREAK_LIMIT     16u
#define BLOOD_AUDIO_MAX_PACE_MS           5u

typedef struct BloodAlsaApi {
    int (*pcm_open)(snd_pcm_t **pcmp, const char *name, blood_snd_pcm_stream_t stream, int mode);
    int (*pcm_close)(snd_pcm_t *pcm);
    int (*pcm_prepare)(snd_pcm_t *pcm);
    int (*pcm_drop)(snd_pcm_t *pcm);
    int (*pcm_start)(snd_pcm_t *pcm);
    int (*pcm_pause)(snd_pcm_t *pcm, int enable); /* optional; NULL if absent */
    int (*pcm_resume)(snd_pcm_t *pcm);
    blood_snd_pcm_state_t (*pcm_state)(snd_pcm_t *pcm);
    int (*pcm_recover)(snd_pcm_t *pcm, int err, int silent);
    snd_pcm_sframes_t (*pcm_writei)(snd_pcm_t *pcm, const void *buffer, snd_pcm_uframes_t size);
    snd_pcm_sframes_t (*pcm_readi)(snd_pcm_t *pcm, void *buffer, snd_pcm_uframes_t size);
    int (*pcm_wait)(snd_pcm_t *pcm, int timeout);
    int (*pcm_poll_descriptors_count)(snd_pcm_t *pcm);
    int (*pcm_poll_descriptors)(snd_pcm_t *pcm, struct pollfd *pfds, unsigned int space);
    int (*pcm_poll_descriptors_revents)(
        snd_pcm_t *pcm, struct pollfd *pfds, unsigned int nfds, unsigned short *revents);
    size_t (*hw_params_sizeof)(void);
    int (*hw_params_any)(snd_pcm_t *pcm, snd_pcm_hw_params_t *params);
    int (*hw_params_set_access)(
        snd_pcm_t *pcm, snd_pcm_hw_params_t *params, blood_snd_pcm_access_t access);
    int (*hw_params_set_format)(
        snd_pcm_t *pcm, snd_pcm_hw_params_t *params, blood_snd_pcm_format_t format);
    int (*hw_params_set_channels_near)(
        snd_pcm_t *pcm, snd_pcm_hw_params_t *params, unsigned int *val);
    int (*hw_params_set_rate_near)(
        snd_pcm_t *pcm, snd_pcm_hw_params_t *params, unsigned int *val, int *dir);
    int (*hw_params_set_period_size_near)(
        snd_pcm_t *pcm, snd_pcm_hw_params_t *params, snd_pcm_uframes_t *val, int *dir);
    int (*hw_params_set_buffer_size_near)(
        snd_pcm_t *pcm, snd_pcm_hw_params_t *params, snd_pcm_uframes_t *val);
    int (*hw_params)(snd_pcm_t *pcm, snd_pcm_hw_params_t *params);
} BloodAlsaApi;

#ifndef BLOOD_AUDIO_ABI_DECLS_ONLY

static int cancel_disable(void) {
    int old_state = PTHREAD_CANCEL_ENABLE;
    (void)pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_state);
    return old_state;
}

static void cancel_restore(int old_state) {
    int ignored = 0;
    (void)pthread_setcancelstate(old_state, &ignored);
}

/* Global handle table (initialized once via pthread_once). */
static pthread_once_t  g_table_once = PTHREAD_ONCE_INIT;
static BloodAudioTable g_table;
static int32_t         g_table_init_rc = BLOOD_AUDIO_ERR_BACKEND;

static void table_init_once(void) {
    g_table_init_rc = blood_audio_table_init(&g_table);
}

static BloodAudioTable *table_get(int32_t *out_rc) {
    (void)pthread_once(&g_table_once, table_init_once);
    if (out_rc != NULL) {
        *out_rc = g_table_init_rc;
    }
    return (g_table_init_rc == BLOOD_AUDIO_OK) ? &g_table : NULL;
}

/* Global `libasound.so.2` loader (never dlclosed once loaded so orphaned opens stay mapped). */
static pthread_once_t g_alsa_once = PTHREAD_ONCE_INIT;
static BloodAlsaApi   g_alsa_api;
static bool           g_alsa_loaded = false;

static void alsa_load_once(void) {
    void *h = dlopen("libasound.so.2", RTLD_LAZY | RTLD_LOCAL);
    if (h == NULL) {
        return;
    }
    BloodAlsaApi tmp;
    memset(&tmp, 0, sizeof(tmp));

#define LOAD_SYM(field, sym_name)                                          \
    do {                                                                   \
        void *sym_ptr_ = dlsym(h, (sym_name));                             \
        if (sym_ptr_ == NULL) {                                            \
            goto fail;                                                     \
        }                                                                  \
        _Static_assert(sizeof(tmp.field) == sizeof(void *), "fn ptr sz");  \
        memcpy(&tmp.field, &sym_ptr_, sizeof(sym_ptr_));                   \
    } while (0)

    LOAD_SYM(pcm_open, "snd_pcm_open");
    LOAD_SYM(pcm_close, "snd_pcm_close");
    LOAD_SYM(pcm_prepare, "snd_pcm_prepare");
    LOAD_SYM(pcm_drop, "snd_pcm_drop");
    LOAD_SYM(pcm_start, "snd_pcm_start");
    LOAD_SYM(pcm_resume, "snd_pcm_resume");
    LOAD_SYM(pcm_state, "snd_pcm_state");
    LOAD_SYM(pcm_recover, "snd_pcm_recover");
    LOAD_SYM(pcm_writei, "snd_pcm_writei");
    LOAD_SYM(pcm_readi, "snd_pcm_readi");
    LOAD_SYM(pcm_wait, "snd_pcm_wait");
    LOAD_SYM(pcm_poll_descriptors_count, "snd_pcm_poll_descriptors_count");
    LOAD_SYM(pcm_poll_descriptors, "snd_pcm_poll_descriptors");
    LOAD_SYM(pcm_poll_descriptors_revents, "snd_pcm_poll_descriptors_revents");
    LOAD_SYM(hw_params_sizeof, "snd_pcm_hw_params_sizeof");
    LOAD_SYM(hw_params_any, "snd_pcm_hw_params_any");
    LOAD_SYM(hw_params_set_access, "snd_pcm_hw_params_set_access");
    LOAD_SYM(hw_params_set_format, "snd_pcm_hw_params_set_format");
    LOAD_SYM(hw_params_set_channels_near, "snd_pcm_hw_params_set_channels_near");
    LOAD_SYM(hw_params_set_rate_near, "snd_pcm_hw_params_set_rate_near");
    LOAD_SYM(hw_params_set_period_size_near, "snd_pcm_hw_params_set_period_size_near");
    LOAD_SYM(hw_params_set_buffer_size_near, "snd_pcm_hw_params_set_buffer_size_near");
    LOAD_SYM(hw_params, "snd_pcm_hw_params");

#undef LOAD_SYM

    /* Optional symbol: absent on minimal wrappers; falls back to drop + prepare. */
    void *pause_sym = dlsym(h, "snd_pcm_pause");
    if (pause_sym != NULL) {
        _Static_assert(sizeof(tmp.pcm_pause) == sizeof(void *), "fn ptr sz");
        memcpy(&tmp.pcm_pause, &pause_sym, sizeof(pause_sym));
    }

    /* Intentionally kept mapped for process lifetime so detached opens stay mapped. */
    (void)h;
    g_alsa_api = tmp;
    g_alsa_loaded = true;
    return;

fail:
    (void)dlclose(h);
}

static const BloodAlsaApi *alsa_default_load(void) {
    (void)pthread_once(&g_alsa_once, alsa_load_once);
    return g_alsa_loaded ? &g_alsa_api : NULL;
}

/* `g_open_permits` counts in-flight plus orphaned opens, reserved atomically before spawning so
 * simultaneous timed-out opens can never exceed `BLOOD_AUDIO_MAX_ORPHANS` detached workers.
 * `g_orphaned_opens` tracks currently detached (abandoned) workers specifically. */
static _Atomic uint32_t g_open_permits = 0u;
static _Atomic uint32_t g_orphaned_opens = 0u;

static bool open_permit_acquire(void) {
    uint32_t cur = atomic_load_explicit(&g_open_permits, memory_order_acquire);
    for (;;) {
        if (cur >= BLOOD_AUDIO_MAX_ORPHANS) {
            return false;
        }
        if (atomic_compare_exchange_weak_explicit(
                &g_open_permits, &cur, cur + 1u, memory_order_acq_rel, memory_order_acquire)) {
            return true;
        }
    }
}

static void open_permit_release(void) {
    (void)atomic_fetch_sub_explicit(&g_open_permits, 1u, memory_order_acq_rel);
}

#ifdef BLOOD_AUDIO_TEST_HOOKS
typedef const BloodAlsaApi *(*BloodAudioAlsaLoaderFn)(void);
static pthread_mutex_t        g_test_loader_mu = PTHREAD_MUTEX_INITIALIZER;
static BloodAudioAlsaLoaderFn g_test_loader = NULL;

void blood_audio_linux_test_set_loader(BloodAudioAlsaLoaderFn loader);
uint32_t blood_audio_linux_test_orphan_count(void);
uint32_t blood_audio_linux_test_permit_count(void);
int32_t blood_audio_linux_test_map_err(int err, bool in_hw_params, bool in_stream);
const BloodAlsaApi *blood_audio_linux_test_default_api(void);

void blood_audio_linux_test_set_loader(BloodAudioAlsaLoaderFn loader) {
    (void)pthread_mutex_lock(&g_test_loader_mu);
    g_test_loader = loader;
    (void)pthread_mutex_unlock(&g_test_loader_mu);
}

uint32_t blood_audio_linux_test_orphan_count(void) {
    return atomic_load_explicit(&g_orphaned_opens, memory_order_acquire);
}

uint32_t blood_audio_linux_test_permit_count(void) {
    return atomic_load_explicit(&g_open_permits, memory_order_acquire);
}

const BloodAlsaApi *blood_audio_linux_test_default_api(void) {
    return alsa_default_load();
}
#endif

static bool alsa_get_api(BloodAlsaApi *out) {
#ifdef BLOOD_AUDIO_TEST_HOOKS
    (void)pthread_mutex_lock(&g_test_loader_mu);
    BloodAudioAlsaLoaderFn loader = g_test_loader;
    (void)pthread_mutex_unlock(&g_test_loader_mu);
    const BloodAlsaApi *api = (loader != NULL) ? loader() : alsa_default_load();
#else
    const BloodAlsaApi *api = alsa_default_load();
#endif
    if (api == NULL) {
        return false;
    }
    *out = *api;
    return true;
}

static int32_t map_alsa_err(int err, bool in_hw_params, bool in_stream) {
    if (err == 0) {
        return BLOOD_AUDIO_OK;
    }
    switch (err) {
        case -ENOENT:
            return BLOOD_AUDIO_ERR_NOT_FOUND;
        case -ENODEV:
        case -ENXIO:
            return in_stream ? BLOOD_AUDIO_ERR_DISCONNECTED : BLOOD_AUDIO_ERR_NOT_FOUND;
        case -EIO:
            return in_stream ? BLOOD_AUDIO_ERR_DISCONNECTED : BLOOD_AUDIO_ERR_BACKEND;
        case -EACCES:
        case -EPERM:
            return BLOOD_AUDIO_ERR_PERMISSION;
        case -EBUSY:
            return BLOOD_AUDIO_ERR_BUSY;
        case -ETIMEDOUT:
            return BLOOD_AUDIO_ERR_TIMEOUT;
        case -EINVAL:
        case -ENOTSUP:
#if defined(EOPNOTSUPP) && EOPNOTSUPP != ENOTSUP
        case -EOPNOTSUPP:
#endif
        case -ERANGE:
            return in_hw_params ? BLOOD_AUDIO_ERR_FORMAT : BLOOD_AUDIO_ERR_INVALID;
        default:
            return BLOOD_AUDIO_ERR_BACKEND;
    }
}

#ifdef BLOOD_AUDIO_TEST_HOOKS
int32_t blood_audio_linux_test_map_err(int err, bool in_hw_params, bool in_stream) {
    return map_alsa_err(err, in_hw_params, in_stream);
}
#endif

static bool is_fatal_alsa_err(int err) {
    return err == -ENODEV || err == -ENXIO || err == -EIO || err == -EBADF;
}

static int32_t neg_err_to_os_error(int err) {
    if (err >= 0) {
        return 0;
    }
    if (err == INT_MIN) {
        return INT32_MAX;
    }
    int pos = -err;
    return (pos > INT32_MAX) ? INT32_MAX : (int32_t)pos;
}

static bool write_eventfd(int efd) {
    if (efd < 0) {
        return false;
    }
    uint64_t one = 1u;
    ssize_t n;
    do {
        n = write(efd, &one, sizeof(one));
    } while (n < 0 && errno == EINTR);
    if (n == (ssize_t)sizeof(one)) {
        return true;
    }
    return (n < 0 && errno == EAGAIN);
}

static bool drain_eventfd(int efd) {
    if (efd < 0) {
        return false;
    }
    uint64_t val = 0u;
    ssize_t n;
    do {
        n = read(efd, &val, sizeof(val));
    } while (n < 0 && errno == EINTR);
    if (n == (ssize_t)sizeof(val)) {
        return true;
    }
    return (n < 0 && errno == EAGAIN);
}

/* Symmetric 32768 scaling with saturation to [-32768, 32767] so S16 -> f32 -> S16 round-trips
 * without losing 1 LSB on full-scale positive values, and NaN/Inf map safely to 0. */
static int16_t f32_to_s16(float x) {
    if (!isfinite(x)) {
        return 0;
    }
    if (x >= 1.0f) {
        return 32767;
    }
    if (x <= -1.0f) {
        return -32768;
    }
    float scaled = x * 32768.0f;
    long v = (scaled >= 0.0f) ? (long)(scaled + 0.5f) : (long)(scaled - 0.5f);
    if (v > 32767L) {
        return 32767;
    }
    if (v < -32768L) {
        return -32768;
    }
    return (int16_t)v;
}

static float s16_to_f32(int16_t x) {
    return (float)x * (1.0f / 32768.0f);
}

static void convert_f32_to_s16(int16_t *dst, const float *src, size_t samples) {
    for (size_t i = 0u; i < samples; i++) {
        dst[i] = f32_to_s16(src[i]);
    }
}

static void convert_s16_to_f32(float *dst, const int16_t *src, size_t samples) {
    for (size_t i = 0u; i < samples; i++) {
        dst[i] = s16_to_f32(src[i]);
    }
}

static uintmax_t time_t_max_unsigned(void) {
    if (sizeof(time_t) >= sizeof(uintmax_t)) {
        return (~(uintmax_t)0u) >> 1;
    }
    return (((uintmax_t)1u) << (sizeof(time_t) * CHAR_BIT - 1u)) - 1u;
}

static bool compute_monotonic_deadline(uint32_t timeout_ms, struct timespec *out) {
    if (clock_gettime(CLOCK_MONOTONIC, out) != 0) {
        return false;
    }
    uint64_t add_sec = (uint64_t)timeout_ms / 1000u;
    uint64_t add_nsec = ((uint64_t)timeout_ms % 1000u) * 1000000u;
    uint64_t cur_nsec = (out->tv_nsec >= 0) ? (uint64_t)out->tv_nsec : 0u;
    uint64_t total_nsec = cur_nsec + add_nsec;
    add_sec += total_nsec / 1000000000u;
    out->tv_nsec = (long)(total_nsec % 1000000000u);

    uintmax_t max_sec = time_t_max_unsigned();
    uintmax_t cur_sec = (out->tv_sec >= 0) ? (uintmax_t)out->tv_sec : 0u;
    if ((uintmax_t)add_sec > max_sec - cur_sec) {
        out->tv_sec = (time_t)max_sec;
        out->tv_nsec = 999999999L;
    } else {
        out->tv_sec = (time_t)(cur_sec + (uintmax_t)add_sec);
    }
    return true;
}

static void deadline_ms_to_timespec(uint64_t deadline_ms, struct timespec *out) {
    uint64_t sec = deadline_ms / 1000u;
    uint64_t nsec = (deadline_ms % 1000u) * 1000000u;
    uintmax_t max_sec = time_t_max_unsigned();
    if ((uintmax_t)sec > max_sec) {
        out->tv_sec = (time_t)max_sec;
        out->tv_nsec = 999999999L;
    } else {
        out->tv_sec = (time_t)sec;
        out->tv_nsec = (long)nsec;
    }
}

static bool cond_init_monotonic(pthread_cond_t *cv) {
    pthread_condattr_t cattr;
    if (pthread_condattr_init(&cattr) != 0) {
        return false;
    }
    int clk_rc = pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
    int cv_rc = (clk_rc == 0) ? pthread_cond_init(cv, &cattr) : clk_rc;
    (void)pthread_condattr_destroy(&cattr);
    return cv_rc == 0;
}

/* Stream struct — contains 64-byte aligned `BloodAudioRing` and `BloodAudioSignal`, so it MUST
 * be allocated via `posix_memalign(..., 64, sizeof(BloodAudioStream))`, never plain `malloc`. */
typedef struct BloodAudioStream {
    BloodAudioRing   ring;
    BloodAudioSignal signal;
    BloodAlsaApi     api;
    snd_pcm_t       *pcm;
    pthread_t        worker;
    int              stop_efd;
    uint32_t         dir;
    uint32_t         sample_rate;
    uint16_t         channels;
    bool             is_s16;
    bool             ring_init;
    bool             signal_init;
    bool             io_mu_init;
    bool             io_cv_init;
    bool             io_busy;
    uint32_t         period_frames;
    float           *scratch_f32;
    int16_t         *scratch_s16;

    /* Leaf lock (never held across blocking waits or RT worker calls) providing deadline-aware,
     * close-interruptible serialization of `write`/`read`/`drain` (preserving SPSC and
     * `BloodAudioSignal`'s single-waiter invariant). */
    pthread_mutex_t  io_mu;
    pthread_cond_t   io_cv;

    _Alignas(64) _Atomic uint32_t closing;
    _Atomic uint32_t              paused;
    _Atomic uint32_t              state;
    _Atomic uint32_t              inflight_app_frames;
} BloodAudioStream;

static void stream_destroy(BloodAudioStream *s) {
    if (s == NULL) {
        return;
    }
    if (s->pcm != NULL) {
        (void)s->api.pcm_drop(s->pcm);
        (void)s->api.pcm_close(s->pcm);
        s->pcm = NULL;
    }
    if (s->stop_efd >= 0) {
        (void)close(s->stop_efd);
        s->stop_efd = -1;
    }
    if (s->ring_init) {
        blood_audio_ring_destroy(&s->ring);
        s->ring_init = false;
    }
    if (s->signal_init) {
        blood_audio_signal_destroy(&s->signal);
        s->signal_init = false;
    }
    if (s->io_cv_init) {
        (void)pthread_cond_destroy(&s->io_cv);
        s->io_cv_init = false;
    }
    if (s->io_mu_init) {
        (void)pthread_mutex_destroy(&s->io_mu);
        s->io_mu_init = false;
    }
    free(s->scratch_f32);
    free(s->scratch_s16);
    free(s);
}

static void stream_wake_close(void *payload) {
    BloodAudioStream *s = (BloodAudioStream *)payload;
    if (s == NULL) {
        return;
    }
    atomic_store_explicit(&s->closing, 1u, memory_order_release);
    if (s->io_mu_init && s->io_cv_init) {
        (void)pthread_mutex_lock(&s->io_mu);
        (void)pthread_cond_broadcast(&s->io_cv);
        (void)pthread_mutex_unlock(&s->io_mu);
    }
    blood_audio_signal_wake(&s->signal);
    (void)write_eventfd(s->stop_efd);
}

static int32_t stream_io_lock_until(
    BloodAudioStream *s, uint64_t timeout_ms, uint64_t deadline_ms, bool abort_on_pause
) {
    if (timeout_ms == 0u) {
        if (pthread_mutex_trylock(&s->io_mu) != 0) {
            if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
                return BLOOD_AUDIO_ERR_CLOSED;
            }
            if (abort_on_pause && atomic_load_explicit(&s->paused, memory_order_acquire) != 0u) {
                return BLOOD_AUDIO_ERR_INVALID;
            }
            return BLOOD_AUDIO_ERR_TIMEOUT;
        }
        int32_t rc;
        if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
            rc = BLOOD_AUDIO_ERR_CLOSED;
        } else if (abort_on_pause && atomic_load_explicit(&s->paused, memory_order_acquire) != 0u) {
            rc = BLOOD_AUDIO_ERR_INVALID;
        } else if (s->io_busy) {
            rc = BLOOD_AUDIO_ERR_TIMEOUT;
        } else {
            s->io_busy = true;
            rc = BLOOD_AUDIO_OK;
        }
        (void)pthread_mutex_unlock(&s->io_mu);
        return rc;
    }

    (void)pthread_mutex_lock(&s->io_mu);
    int32_t rc = BLOOD_AUDIO_OK;
    bool timed_out = false;
    while (s->io_busy &&
           atomic_load_explicit(&s->closing, memory_order_acquire) == 0u &&
           !(abort_on_pause && atomic_load_explicit(&s->paused, memory_order_acquire) != 0u)) {
        int wrc;
        if (deadline_ms == BLOOD_AUDIO_TIMEOUT_INFINITE) {
            wrc = pthread_cond_wait(&s->io_cv, &s->io_mu);
        } else {
            struct timespec ts;
            deadline_ms_to_timespec(deadline_ms, &ts);
            wrc = pthread_cond_timedwait(&s->io_cv, &s->io_mu, &ts);
        }
        if (wrc == ETIMEDOUT) {
            timed_out = true;
            break;
        }
        if (wrc != 0 && wrc != EINTR) {
            rc = BLOOD_AUDIO_ERR_BACKEND;
            break;
        }
    }
    if (rc == BLOOD_AUDIO_OK) {
        if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
            rc = BLOOD_AUDIO_ERR_CLOSED;
        } else if (abort_on_pause && atomic_load_explicit(&s->paused, memory_order_acquire) != 0u) {
            rc = BLOOD_AUDIO_ERR_INVALID;
        } else if (timed_out || s->io_busy) {
            rc = BLOOD_AUDIO_ERR_TIMEOUT;
        } else {
            s->io_busy = true;
        }
    }
    if (rc != BLOOD_AUDIO_OK && !s->io_busy) {
        /* Relay wakeup in case ETIMEDOUT or pause abort consumed a signal meant for a peer. */
        (void)pthread_cond_broadcast(&s->io_cv);
    }
    (void)pthread_mutex_unlock(&s->io_mu);
    return rc;
}

static void stream_io_unlock(BloodAudioStream *s) {
    (void)pthread_mutex_lock(&s->io_mu);
    s->io_busy = false;
    (void)pthread_cond_broadcast(&s->io_cv);
    (void)pthread_mutex_unlock(&s->io_mu);
}

static void stream_mark_disconnected(BloodAudioStream *s) {
    atomic_store_explicit(&s->state, BLOOD_AUDIO_STATE_DISCONNECTED, memory_order_release);
    blood_audio_signal_wake(&s->signal);
}

static void worker_record_xrun(BloodAudioStream *s) {
    blood_audio_atomic_add_sat(&s->ring.xruns, 1u);
    /* Estimated drop count: ALSA reports an xrun event without exact lost-frame count. */
    blood_audio_atomic_add_sat(&s->ring.dropped_frames, (uint64_t)s->period_frames);
}

#define BLOOD_AUDIO_INFLIGHT_READING UINT32_MAX
#define BLOOD_AUDIO_PACE_WINDOW_NS   ((uint64_t)10000000u) /* 10 ms */
#define BLOOD_AUDIO_PACE_BLOCK_NS    ((uint64_t)1000000u)  /* 1 ms real wait resets batch */

typedef enum WorkerWaitStatus {
    WORKER_WAIT_READY = 0,
    WORKER_WAIT_RETRY = 1,
    WORKER_WAIT_ERROR = 2, /* Recoverable/state-checked PCM error (e.g. revents or pcm_wait). */
    WORKER_WAIT_FATAL = 3  /* Terminal poll-infrastructure or stop_efd error. */
} WorkerWaitStatus;

typedef struct WorkerPacer {
    uint64_t rate_window_ns;
    uint64_t rate_frames;
    uint64_t retry_window_ns;
    uint32_t retry_count;
    uint64_t recovery_window_ns;
    uint32_t recovery_count;
} WorkerPacer;

static uint64_t now_monotonic_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    uint64_t sec = (ts.tv_sec > 0) ? (uint64_t)ts.tv_sec : 0u;
    uint64_t nsec = (ts.tv_nsec > 0) ? (uint64_t)ts.tv_nsec : 0u;
    if (sec > UINT64_MAX / 1000000000u) {
        return UINT64_MAX;
    }
    uint64_t base = sec * 1000000000u;
    return (nsec > UINT64_MAX - base) ? UINT64_MAX : (base + nsec);
}

static void pacer_reset_all(WorkerPacer *p) {
    memset(p, 0, sizeof(*p));
}

/* Sleeps up to `ms` using an absolute monotonic deadline so repeated EINTR never extends the
 * wait, waking immediately when `stop_efd` becomes readable. */
static WorkerWaitStatus worker_sleep_interruptible(BloodAudioStream *s, int ms) {
    if (ms <= 0) {
        return WORKER_WAIT_READY;
    }
    uint64_t deadline_ns = now_monotonic_ns();
    uint64_t add_ns = (uint64_t)ms * 1000000u;
    deadline_ns = (add_ns > UINT64_MAX - deadline_ns) ? UINT64_MAX : (deadline_ns + add_ns);

    struct pollfd spfd;
    spfd.fd = s->stop_efd;
    spfd.events = POLLIN;
    for (;;) {
        uint64_t now = now_monotonic_ns();
        if (now >= deadline_ns) {
            return WORKER_WAIT_READY;
        }
        uint64_t rem_ms = (deadline_ns - now + 999999u) / 1000000u;
        int wait_ms = (rem_ms > (uint64_t)INT_MAX) ? INT_MAX : (int)rem_ms;
        spfd.revents = 0;
        int prc = poll(&spfd, 1u, wait_ms);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return WORKER_WAIT_FATAL;
        }
        if (prc == 0) {
            return WORKER_WAIT_READY;
        }
        if ((spfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
            return WORKER_WAIT_FATAL;
        }
        if (!drain_eventfd(s->stop_efd)) {
            return WORKER_WAIT_FATAL;
        }
        return WORKER_WAIT_RETRY;
    }
}

static WorkerWaitStatus pacer_tick_window(
    BloodAudioStream *s, uint64_t *window_ns, uint32_t *count
) {
    uint64_t now = now_monotonic_ns();
    if (*window_ns == 0u || (now >= *window_ns &&
        (now - *window_ns) >= BLOOD_AUDIO_PACE_WINDOW_NS)) {
        *window_ns = now;
        *count = 1u;
        return WORKER_WAIT_READY;
    }
    (*count)++;
    if (*count < BLOOD_AUDIO_FAST_STREAK_LIMIT) {
        return WORKER_WAIT_READY;
    }
    WorkerWaitStatus ws = worker_sleep_interruptible(s, 10);
    *window_ns = now_monotonic_ns();
    *count = 0u;
    return ws;
}

/* Paces clockless always-ready PCMs (such as ALSA `null`) by comparing accumulated transferred
 * frames against elapsed monotonic time at `sample_rate`, allowing a 2x real-time (and at least
 * 4-period) burst per 10 ms window so legitimate high-rate / sub-ms hardware periods are never
 * throttled below their negotiated rate. Resets the ordinary no-progress retry budget on positive
 * frame progress (leaving the independent recovery budget intact). */
static WorkerWaitStatus pacer_on_frames(
    BloodAudioStream *s, WorkerPacer *p, uint32_t frames, uint64_t wait_elapsed_ns
) {
    if (wait_elapsed_ns >= BLOOD_AUDIO_PACE_BLOCK_NS) {
        pacer_reset_all(p);
        return WORKER_WAIT_READY;
    }
    /* Positive frame progress clears transient no-progress retries, NOT recovery history. */
    p->retry_window_ns = 0u;
    p->retry_count = 0u;

    uint64_t now = now_monotonic_ns();
    if (p->rate_window_ns == 0u || (now >= p->rate_window_ns &&
        (now - p->rate_window_ns) >= BLOOD_AUDIO_PACE_WINDOW_NS)) {
        p->rate_window_ns = now;
        p->rate_frames = frames;
        return WORKER_WAIT_READY;
    }
    p->rate_frames += frames;
    uint64_t burst_frames = ((uint64_t)s->sample_rate * 20u + 999u) / 1000u; /* 2x RT for 10 ms */
    uint64_t four_periods = (uint64_t)s->period_frames * 4u;
    if (burst_frames < four_periods) {
        burst_frames = four_periods;
    }
    if (p->rate_frames <= burst_frames) {
        return WORKER_WAIT_READY;
    }
    uint64_t elapsed_ns = (now >= p->rate_window_ns) ? (now - p->rate_window_ns) : 0u;
    uint64_t rem_ns = (elapsed_ns < BLOOD_AUDIO_PACE_WINDOW_NS)
        ? (BLOOD_AUDIO_PACE_WINDOW_NS - elapsed_ns)
        : 0u;
    uint64_t sleep_ms = (rem_ns + 999999u) / 1000000u;
    if (sleep_ms < 1u) {
        sleep_ms = 1u;
    } else if (sleep_ms > BLOOD_AUDIO_MAX_PACE_MS) {
        sleep_ms = BLOOD_AUDIO_MAX_PACE_MS;
    }
    WorkerWaitStatus ws = worker_sleep_interruptible(s, (int)sleep_ms);
    uint64_t after = now_monotonic_ns();
    if (after >= p->rate_window_ns && (after - p->rate_window_ns) >= BLOOD_AUDIO_PACE_WINDOW_NS) {
        p->rate_window_ns = after;
        p->rate_frames = 0u;
    }
    return ws;
}

/* Rapid-iteration limiter for ordinary transient no-progress retries (-EAGAIN, 0-frame I/O,
 * empty decoded revents). Cleared by positive frame progress or a >= 1 ms blocking wait. */
static WorkerWaitStatus pacer_on_retry(
    BloodAudioStream *s, WorkerPacer *p, uint64_t wait_elapsed_ns
) {
    if (wait_elapsed_ns >= BLOOD_AUDIO_PACE_BLOCK_NS) {
        p->retry_window_ns = 0u;
        p->retry_count = 0u;
        return WORKER_WAIT_READY;
    }
    return pacer_tick_window(s, &p->retry_window_ns, &p->retry_count);
}

/* Independent limiter for successful recovery cycles; NOT cleared by ordinary positive transfers,
 * blocking alternating transfer -> -EPIPE -> recover busy loops without penalizing healthy
 * sub-ms streams that see occasional empty revents or -EAGAIN between real transfers. */
static WorkerWaitStatus pacer_on_recovery(BloodAudioStream *s, WorkerPacer *p) {
    return pacer_tick_window(s, &p->recovery_window_ns, &p->recovery_count);
}

static WorkerWaitStatus worker_wait_alsa(
    BloodAudioStream *s,
    struct pollfd *pfds,
    short want_event,
    int *out_err,
    bool *out_stop_woke
) {
    *out_err = 0;
    *out_stop_woke = false;
    pfds[0].fd = s->stop_efd;
    pfds[0].events = POLLIN;
    pfds[0].revents = 0;

    int count = s->api.pcm_poll_descriptors_count(s->pcm);
    if (count < 0) {
        *out_err = count;
        return WORKER_WAIT_FATAL;
    }
    if (count > 0 && count <= BLOOD_AUDIO_MAX_POLL_FDS) {
        int filled = s->api.pcm_poll_descriptors(s->pcm, &pfds[1], (unsigned int)count);
        if (filled < 0) {
            *out_err = filled;
            return WORKER_WAIT_FATAL;
        }
        if (filled == 0 || filled > count) {
            *out_err = -EIO;
            return WORKER_WAIT_FATAL;
        }
        for (int i = 0; i < filled; i++) {
            pfds[1 + i].revents = 0;
        }
        uint64_t poll_deadline_ms = blood_audio_deadline_ms((uint64_t)BLOOD_AUDIO_POLL_SAFETY_MS);
        int prc;
        for (;;) {
            uint64_t now_ms = blood_audio_now_ms();
            int rem_ms = (now_ms >= poll_deadline_ms)
                ? 0
                : (int)((poll_deadline_ms - now_ms > (uint64_t)INT_MAX)
                    ? (uint64_t)INT_MAX
                    : (poll_deadline_ms - now_ms));
            prc = poll(pfds, (nfds_t)(1 + filled), rem_ms);
            if (prc < 0 && errno == EINTR) {
                if (blood_audio_now_ms() >= poll_deadline_ms) {
                    prc = 0;
                    break;
                }
                continue;
            }
            break;
        }
        if (prc < 0) {
            *out_err = -errno;
            return WORKER_WAIT_FATAL;
        }
        if (prc == 0) {
            *out_stop_woke = true;
            return WORKER_WAIT_RETRY;
        }
        if ((pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
            *out_err = -EBADF;
            return WORKER_WAIT_FATAL;
        }
        if ((pfds[0].revents & POLLIN) != 0) {
            if (!drain_eventfd(s->stop_efd)) {
                *out_err = -EBADF;
                return WORKER_WAIT_FATAL;
            }
            *out_stop_woke = true;
            return WORKER_WAIT_RETRY;
        }
        unsigned short revents = 0u;
        int rrc = s->api.pcm_poll_descriptors_revents(
            s->pcm, &pfds[1], (unsigned int)filled, &revents);
        if (rrc < 0) {
            *out_err = rrc;
            return WORKER_WAIT_FATAL;
        }
        if ((revents & (POLLERR | POLLHUP | POLLNVAL)) != 0u) {
            /* Leave `*out_err = 0` so caller inspects `pcm_state` (XRUN/SUSPENDED vs fatal). */
            return WORKER_WAIT_ERROR;
        }
        if ((revents & (unsigned short)want_event) == 0u) {
            return WORKER_WAIT_RETRY;
        }
        return WORKER_WAIT_READY;
    }

    /* Fallback when the PCM reports 0 or > BLOOD_AUDIO_MAX_POLL_FDS poll descriptors. */
    int prc;
    do {
        prc = poll(&pfds[0], 1u, 0);
    } while (prc < 0 && errno == EINTR);
    if (prc < 0) {
        *out_err = -errno;
        return WORKER_WAIT_FATAL;
    }
    if (prc > 0) {
        if ((pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
            *out_err = -EBADF;
            return WORKER_WAIT_FATAL;
        }
        if (!drain_eventfd(s->stop_efd)) {
            *out_err = -EBADF;
            return WORKER_WAIT_FATAL;
        }
        *out_stop_woke = true;
        return WORKER_WAIT_RETRY;
    }
    int wrc = s->api.pcm_wait(s->pcm, BLOOD_AUDIO_FALLBACK_WAIT_MS);
    if (wrc < 0) {
        if (wrc == -EINTR) {
            return WORKER_WAIT_RETRY;
        }
        *out_err = wrc;
        return WORKER_WAIT_ERROR;
    }
    return (wrc > 0) ? WORKER_WAIT_READY : WORKER_WAIT_RETRY;
}

typedef enum RecoverResult {
    RECOVER_OK      = 0,
    RECOVER_CLOSING = 1,
    RECOVER_FATAL   = 2
} RecoverResult;

static RecoverResult worker_recover_suspend(BloodAudioStream *s) {
    for (uint32_t attempt = 0u; attempt < BLOOD_AUDIO_MAX_RESUME_RETRIES; attempt++) {
        if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
            return RECOVER_CLOSING;
        }
        int rrc = s->api.pcm_resume(s->pcm);
        if (rrc == 0) {
            return RECOVER_OK;
        }
        if (rrc == -EAGAIN || rrc == -EINTR) {
            WorkerWaitStatus ws = worker_sleep_interruptible(s, 10);
            if (ws == WORKER_WAIT_FATAL) {
                return RECOVER_FATAL;
            }
            continue;
        }
        if (is_fatal_alsa_err(rrc)) {
            return RECOVER_FATAL;
        }
        if (rrc == -ENOSYS) {
            break;
        }
        break;
    }
    if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
        return RECOVER_CLOSING;
    }
    return (s->api.pcm_prepare(s->pcm) == 0) ? RECOVER_OK : RECOVER_FATAL;
}

static RecoverResult worker_recover_xrun(BloodAudioStream *s) {
    worker_record_xrun(s);
    for (uint32_t attempt = 0u; attempt < BLOOD_AUDIO_MAX_RECOVER_RETRIES; attempt++) {
        if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
            return RECOVER_CLOSING;
        }
        int rec = s->api.pcm_recover(s->pcm, -EPIPE, 1);
        if (rec == 0) {
            return RECOVER_OK;
        }
        if (rec == -EAGAIN || rec == -EINTR) {
            WorkerWaitStatus ws = worker_sleep_interruptible(s, 10);
            if (ws == WORKER_WAIT_FATAL) {
                return RECOVER_FATAL;
            }
            continue;
        }
        return RECOVER_FATAL;
    }
    return RECOVER_FATAL;
}

/* Attempts bounded, interruptible recovery for `err` (or `err == 0` for poll error revents,
 * where `pcm_state` distinguishes XRUN/SUSPENDED from disconnect). */
static RecoverResult worker_recover_from_err(
    BloodAudioStream *s, int err, bool is_capture, uint32_t *consec_recoveries
) {
    /* Unequivocal device-loss / invalid-fd errors are never masked by stale `pcm_state`. */
    if (is_fatal_alsa_err(err)) {
        return RECOVER_FATAL;
    }
    if (*consec_recoveries >= BLOOD_AUDIO_MAX_CONSEC_RECOVERIES) {
        return RECOVER_FATAL;
    }
    (*consec_recoveries)++;

    if (err == -EPIPE) {
        return worker_recover_xrun(s);
    }
    if (err == -ESTRPIPE) {
        return worker_recover_suspend(s);
    }

    blood_snd_pcm_state_t st = s->api.pcm_state(s->pcm);
    if (st == BLOOD_SND_PCM_STATE_XRUN) {
        return worker_recover_xrun(s);
    }
    if (st == BLOOD_SND_PCM_STATE_SUSPENDED) {
        return worker_recover_suspend(s);
    }
    if (err == -EBADFD) {
        if (st == BLOOD_SND_PCM_STATE_PREPARED) {
            /* For playback, already PREPARED means no state change can be made. */
            return is_capture ? RECOVER_OK : RECOVER_FATAL;
        }
        if (st == BLOOD_SND_PCM_STATE_OPEN || st == BLOOD_SND_PCM_STATE_SETUP) {
            return (s->api.pcm_prepare(s->pcm) == 0) ? RECOVER_OK : RECOVER_FATAL;
        }
        return RECOVER_FATAL;
    }
    if (err == 0 && is_capture && st == BLOOD_SND_PCM_STATE_PREPARED) {
        return RECOVER_OK;
    }
    return RECOVER_FATAL;
}

static bool stream_is_drained(const BloodAudioStream *s) {
    if (blood_audio_ring_buffered(&s->ring) != 0u) {
        return false;
    }
    atomic_thread_fence(memory_order_seq_cst);
    return atomic_load_explicit(&s->inflight_app_frames, memory_order_acquire) == 0u;
}

static void worker_run_playback(BloodAudioStream *s) {
    struct pollfd pfds[BLOOD_AUDIO_MAX_POLL_FDS + 1];
    bool hw_paused = false;
    bool used_hw_pause = false;
    uint32_t pending_off = 0u;
    uint32_t pending_frames = 0u;
    uint32_t pending_app_frames = 0u;
    uint32_t consec_recoveries = 0u;
    WorkerPacer pacer = { 0u, 0u, 0u, 0u, 0u, 0u };

    for (;;) {
        if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
            return;
        }
        if (atomic_load_explicit(&s->paused, memory_order_acquire) != 0u) {
            if (!hw_paused) {
                int prc = -ENOSYS;
                if (s->api.pcm_pause != NULL) {
                    prc = s->api.pcm_pause(s->pcm, 1);
                }
                if (prc == 0) {
                    used_hw_pause = true;
                } else if (is_fatal_alsa_err(prc)) {
                    stream_mark_disconnected(s);
                    return;
                } else {
                    used_hw_pause = false;
                    int drc = s->api.pcm_drop(s->pcm);
                    if (is_fatal_alsa_err(drc) || (drc < 0 && drc != -ESTRPIPE)) {
                        stream_mark_disconnected(s);
                        return;
                    }
                }
                hw_paused = true;
            }
            pacer_reset_all(&pacer);
            if (worker_sleep_interruptible(s, BLOOD_AUDIO_POLL_SAFETY_MS) == WORKER_WAIT_FATAL) {
                stream_mark_disconnected(s);
                return;
            }
            continue;
        }
        if (hw_paused) {
            int rrc;
            if (used_hw_pause && s->api.pcm_pause != NULL) {
                rrc = s->api.pcm_pause(s->pcm, 0);
                if (is_fatal_alsa_err(rrc)) {
                    stream_mark_disconnected(s);
                    return;
                }
                if (rrc < 0) {
                    rrc = s->api.pcm_prepare(s->pcm);
                }
            } else {
                rrc = s->api.pcm_prepare(s->pcm);
            }
            hw_paused = false;
            used_hw_pause = false;
            if (rrc < 0) {
                RecoverResult rr = worker_recover_from_err(s, rrc, false, &consec_recoveries);
                if (rr != RECOVER_OK) {
                    if (rr == RECOVER_FATAL) {
                        stream_mark_disconnected(s);
                    }
                    return;
                }
            }
        }

        uint64_t wait_start_ns = now_monotonic_ns();
        int wait_err = 0;
        bool stop_woke = false;
        WorkerWaitStatus ws = worker_wait_alsa(s, pfds, POLLOUT, &wait_err, &stop_woke);
        uint64_t wait_now_ns = now_monotonic_ns();
        uint64_t wait_elapsed_ns = (wait_now_ns >= wait_start_ns)
            ? (wait_now_ns - wait_start_ns)
            : 0u;
        if (ws == WORKER_WAIT_FATAL) {
            stream_mark_disconnected(s);
            return;
        }
        if (ws == WORKER_WAIT_RETRY) {
            if (!stop_woke && pacer_on_retry(s, &pacer, wait_elapsed_ns) == WORKER_WAIT_FATAL) {
                stream_mark_disconnected(s);
                return;
            }
            continue;
        }
        if (ws == WORKER_WAIT_ERROR) {
            /* Preserve unsubmitted scratch frames across successful recovery. */
            RecoverResult rr = worker_recover_from_err(s, wait_err, false, &consec_recoveries);
            if (rr != RECOVER_OK) {
                if (rr == RECOVER_FATAL) {
                    stream_mark_disconnected(s);
                }
                return;
            }
            if (pacer_on_recovery(s, &pacer) == WORKER_WAIT_FATAL) {
                stream_mark_disconnected(s);
                return;
            }
            continue;
        }

        if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
            return;
        }
        if (atomic_load_explicit(&s->paused, memory_order_acquire) != 0u) {
            continue;
        }

        if (pending_frames == 0u) {
            /* Unconditionally publish the non-zero reading sentinel with a seq_cst fence BEFORE
             * advancing `ring.read_frame` so `drain` cannot observe both `ring_buffered == 0`
             * and `inflight_app_frames == 0` even if a writer pushes right before dequeue. */
            atomic_store_explicit(
                &s->inflight_app_frames, BLOOD_AUDIO_INFLIGHT_READING, memory_order_release);
            atomic_thread_fence(memory_order_seq_cst);
            uint64_t got = blood_audio_ring_read_playback(
                &s->ring, s->scratch_f32, (uint64_t)s->period_frames);
            uint32_t got32 = (uint32_t)got;
            atomic_store_explicit(&s->inflight_app_frames, got32, memory_order_release);
            pending_app_frames = got32;
            /* Wake blocked writers when frames were consumed, or a drain waiter that armed while
             * observing the sentinel (no syscall unless `signal.armed == 1`). */
            blood_audio_signal_wake(&s->signal);
            if (s->is_s16) {
                convert_f32_to_s16(
                    s->scratch_s16,
                    s->scratch_f32,
                    (size_t)s->period_frames * (size_t)s->channels);
            }
            pending_off = 0u;
            pending_frames = s->period_frames;
        }

        size_t sample_off = (size_t)pending_off * (size_t)s->channels;
        const void *buf = s->is_s16
            ? (const void *)(s->scratch_s16 + sample_off)
            : (const void *)(s->scratch_f32 + sample_off);
        snd_pcm_sframes_t rc = s->api.pcm_writei(s->pcm, buf, (snd_pcm_uframes_t)pending_frames);
        if (rc > 0) {
            consec_recoveries = 0u;
            uint32_t wrote = ((uint64_t)rc > (uint64_t)pending_frames)
                ? pending_frames
                : (uint32_t)rc;
            pending_off += wrote;
            pending_frames -= wrote;
            if (pending_app_frames > 0u) {
                uint32_t app_done = (wrote < pending_app_frames) ? wrote : pending_app_frames;
                pending_app_frames -= app_done;
                atomic_store_explicit(
                    &s->inflight_app_frames, pending_app_frames, memory_order_release);
                if (pending_app_frames == 0u) {
                    blood_audio_signal_wake(&s->signal);
                }
            }
            if (pacer_on_frames(s, &pacer, wrote, wait_elapsed_ns) == WORKER_WAIT_FATAL) {
                stream_mark_disconnected(s);
                return;
            }
            continue;
        }
        if (rc == 0 || rc == -EAGAIN || rc == -EINTR) {
            if (pacer_on_retry(s, &pacer, wait_elapsed_ns) == WORKER_WAIT_FATAL) {
                stream_mark_disconnected(s);
                return;
            }
            continue;
        }
        /* Preserve `pending_off` / `pending_frames` across successful recovery. */
        RecoverResult rr = worker_recover_from_err(s, (int)rc, false, &consec_recoveries);
        if (rr != RECOVER_OK) {
            if (rr == RECOVER_FATAL) {
                stream_mark_disconnected(s);
            }
            return;
        }
        if (pacer_on_recovery(s, &pacer) == WORKER_WAIT_FATAL) {
            stream_mark_disconnected(s);
            return;
        }
    }
}

static void worker_run_capture(BloodAudioStream *s) {
    struct pollfd pfds[BLOOD_AUDIO_MAX_POLL_FDS + 1];
    bool need_start = true;
    uint32_t start_retries = 0u;
    uint32_t consec_recoveries = 0u;
    WorkerPacer pacer = { 0u, 0u, 0u, 0u, 0u, 0u };

    for (;;) {
        if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
            return;
        }
        if (need_start) {
            blood_snd_pcm_state_t st = s->api.pcm_state(s->pcm);
            if (st == BLOOD_SND_PCM_STATE_RUNNING) {
                need_start = false;
                start_retries = 0u;
            } else if (st == BLOOD_SND_PCM_STATE_PREPARED) {
                int src = s->api.pcm_start(s->pcm);
                if (src == 0) {
                    need_start = false;
                    start_retries = 0u;
                } else if (src == -EAGAIN || src == -EINTR) {
                    start_retries++;
                    if (start_retries >= BLOOD_AUDIO_MAX_START_RETRIES) {
                        stream_mark_disconnected(s);
                        return;
                    }
                    if (worker_sleep_interruptible(s, 10) == WORKER_WAIT_FATAL) {
                        stream_mark_disconnected(s);
                        return;
                    }
                    continue;
                } else {
                    RecoverResult rr = worker_recover_from_err(s, src, true, &consec_recoveries);
                    if (rr != RECOVER_OK) {
                        if (rr == RECOVER_FATAL) {
                            stream_mark_disconnected(s);
                        }
                        return;
                    }
                    continue;
                }
            } else {
                RecoverResult rr = worker_recover_from_err(s, 0, true, &consec_recoveries);
                if (rr != RECOVER_OK) {
                    if (rr == RECOVER_FATAL) {
                        stream_mark_disconnected(s);
                    }
                    return;
                }
                continue;
            }
        }

        uint64_t wait_start_ns = now_monotonic_ns();
        int wait_err = 0;
        bool stop_woke = false;
        WorkerWaitStatus ws = worker_wait_alsa(s, pfds, POLLIN, &wait_err, &stop_woke);
        uint64_t wait_now_ns = now_monotonic_ns();
        uint64_t wait_elapsed_ns = (wait_now_ns >= wait_start_ns)
            ? (wait_now_ns - wait_start_ns)
            : 0u;
        if (ws == WORKER_WAIT_FATAL) {
            stream_mark_disconnected(s);
            return;
        }
        if (ws == WORKER_WAIT_RETRY) {
            if (!stop_woke && pacer_on_retry(s, &pacer, wait_elapsed_ns) == WORKER_WAIT_FATAL) {
                stream_mark_disconnected(s);
                return;
            }
            continue;
        }
        if (ws == WORKER_WAIT_ERROR) {
            RecoverResult rr = worker_recover_from_err(s, wait_err, true, &consec_recoveries);
            if (rr != RECOVER_OK) {
                if (rr == RECOVER_FATAL) {
                    stream_mark_disconnected(s);
                }
                return;
            }
            if (s->api.pcm_state(s->pcm) == BLOOD_SND_PCM_STATE_PREPARED) {
                need_start = true;
            }
            if (pacer_on_recovery(s, &pacer) == WORKER_WAIT_FATAL) {
                stream_mark_disconnected(s);
                return;
            }
            continue;
        }

        if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
            return;
        }

        void *buf = s->is_s16 ? (void *)s->scratch_s16 : (void *)s->scratch_f32;
        snd_pcm_sframes_t rc = s->api.pcm_readi(s->pcm, buf, (snd_pcm_uframes_t)s->period_frames);
        if (rc > 0) {
            consec_recoveries = 0u;
            uint64_t got = (uint64_t)rc;
            if (got > (uint64_t)s->period_frames) {
                got = (uint64_t)s->period_frames;
            }
            if (s->is_s16) {
                convert_s16_to_f32(
                    s->scratch_f32, s->scratch_s16, (size_t)got * (size_t)s->channels);
            }
            (void)blood_audio_ring_write_capture(&s->ring, s->scratch_f32, got);
            blood_audio_signal_wake(&s->signal);
            if (pacer_on_frames(s, &pacer, (uint32_t)got, wait_elapsed_ns) == WORKER_WAIT_FATAL) {
                stream_mark_disconnected(s);
                return;
            }
            continue;
        }
        if (rc == 0 || rc == -EAGAIN || rc == -EINTR) {
            if (pacer_on_retry(s, &pacer, wait_elapsed_ns) == WORKER_WAIT_FATAL) {
                stream_mark_disconnected(s);
                return;
            }
            continue;
        }
        RecoverResult rr = worker_recover_from_err(s, (int)rc, true, &consec_recoveries);
        if (rr != RECOVER_OK) {
            if (rr == RECOVER_FATAL) {
                stream_mark_disconnected(s);
            }
            return;
        }
        if (s->api.pcm_state(s->pcm) == BLOOD_SND_PCM_STATE_PREPARED) {
            need_start = true;
        }
        if (pacer_on_recovery(s, &pacer) == WORKER_WAIT_FATAL) {
            stream_mark_disconnected(s);
            return;
        }
    }
}

typedef struct BloodAudioOpenCtx {
    BloodAlsaApi      api;
    uint32_t          dir;
    uint32_t          req_rate;
    uint16_t          req_channels;
    uint32_t          buffer_ms;
    char              device_name[BLOOD_AUDIO_MAX_DEVICE_ID + 1u];

    pthread_mutex_t   mu;
    pthread_cond_t    cv;
    bool              mu_init;
    bool              cv_init;

    bool              open_done;
    bool              abandoned;
    bool              caller_released;
    bool              start_running;
    bool              abort_done;

    int32_t           status;
    int32_t           os_error;
    BloodAudioStream *stream;
} BloodAudioOpenCtx;

static void open_ctx_destroy(BloodAudioOpenCtx *ctx) {
    if (ctx == NULL) {
        return;
    }
    if (ctx->cv_init) {
        (void)pthread_cond_destroy(&ctx->cv);
    }
    if (ctx->mu_init) {
        (void)pthread_mutex_destroy(&ctx->mu);
    }
    free(ctx);
}

static int32_t open_alsa_stream(
    const BloodAudioOpenCtx *ctx,
    BloodAudioStream **out_stream,
    int32_t *out_os_err
) {
    *out_stream = NULL;
    *out_os_err = 0;

    const BloodAlsaApi *api = &ctx->api;
    blood_snd_pcm_stream_t stream_type = (ctx->dir == BLOOD_AUDIO_DIR_OUTPUT)
        ? BLOOD_SND_PCM_STREAM_PLAYBACK
        : BLOOD_SND_PCM_STREAM_CAPTURE;

    snd_pcm_t *pcm = NULL;
    int err = api->pcm_open(&pcm, ctx->device_name, stream_type, BLOOD_SND_PCM_NONBLOCK);
    if (err < 0 || pcm == NULL) {
        if (pcm != NULL) {
            (void)api->pcm_close(pcm);
        }
        *out_os_err = neg_err_to_os_error(err);
        return (err < 0) ? map_alsa_err(err, false, false) : BLOOD_AUDIO_ERR_BACKEND;
    }

    size_t hw_sz = api->hw_params_sizeof();
    if (hw_sz == 0u || hw_sz > BLOOD_AUDIO_MAX_HW_PARAMS_BYTES) {
        (void)api->pcm_close(pcm);
        return BLOOD_AUDIO_ERR_BACKEND;
    }
    snd_pcm_hw_params_t *hw = (snd_pcm_hw_params_t *)calloc(1u, hw_sz);
    if (hw == NULL) {
        (void)api->pcm_close(pcm);
        return BLOOD_AUDIO_ERR_BACKEND;
    }

    int32_t rc = BLOOD_AUDIO_OK;
    bool is_s16 = false;
    unsigned int ch = (ctx->req_channels != 0u)
        ? (unsigned int)ctx->req_channels
        : ((ctx->dir == BLOOD_AUDIO_DIR_OUTPUT) ? 2u : 1u);
    unsigned int rate = (ctx->req_rate != 0u)
        ? (unsigned int)ctx->req_rate
        : BLOOD_AUDIO_DEFAULT_RATE;
    int rate_dir = 0;
    uint64_t target_period = 0u;
    snd_pcm_uframes_t period = 0u;
    int period_dir = 0;
    snd_pcm_uframes_t hw_buf = 0u;

    err = api->hw_params_any(pcm, hw);
    if (err < 0) {
        rc = map_alsa_err(err, true, false);
        goto fail_hw;
    }
    err = api->hw_params_set_access(pcm, hw, BLOOD_SND_PCM_ACCESS_RW_INTERLEAVED);
    if (err < 0) {
        rc = map_alsa_err(err, true, false);
        goto fail_hw;
    }
    err = api->hw_params_set_format(pcm, hw, BLOOD_SND_PCM_FORMAT_FLOAT_NATIVE);
    if (err < 0) {
        /* Reset hw_params space: a failed ALSA setter may leave an empty format mask. */
        err = api->hw_params_any(pcm, hw);
        if (err < 0) {
            rc = map_alsa_err(err, true, false);
            goto fail_hw;
        }
        err = api->hw_params_set_access(pcm, hw, BLOOD_SND_PCM_ACCESS_RW_INTERLEAVED);
        if (err < 0) {
            rc = map_alsa_err(err, true, false);
            goto fail_hw;
        }
        err = api->hw_params_set_format(pcm, hw, BLOOD_SND_PCM_FORMAT_S16_NATIVE);
        if (err < 0) {
            rc = map_alsa_err(err, true, false);
            goto fail_hw;
        }
        is_s16 = true;
    }
    err = api->hw_params_set_channels_near(pcm, hw, &ch);
    if (err < 0) {
        rc = map_alsa_err(err, true, false);
        goto fail_hw;
    }
    if (ch == 0u || ch > BLOOD_AUDIO_MAX_CHANNELS) {
        rc = BLOOD_AUDIO_ERR_FORMAT;
        err = 0;
        goto fail_hw;
    }
    err = api->hw_params_set_rate_near(pcm, hw, &rate, &rate_dir);
    if (err < 0) {
        rc = map_alsa_err(err, true, false);
        goto fail_hw;
    }
    if (rate < BLOOD_AUDIO_MIN_RATE || rate > BLOOD_AUDIO_MAX_RATE) {
        rc = BLOOD_AUDIO_ERR_FORMAT;
        err = 0;
        goto fail_hw;
    }

    target_period = ((uint64_t)rate + 99u) / 100u; /* ~10 ms */
    if (target_period < BLOOD_AUDIO_MIN_PERIOD_FRAMES) {
        target_period = BLOOD_AUDIO_MIN_PERIOD_FRAMES;
    } else if (target_period > BLOOD_AUDIO_TARGET_MAX_PERIOD) {
        target_period = BLOOD_AUDIO_TARGET_MAX_PERIOD;
    }
    period = (snd_pcm_uframes_t)target_period;
    err = api->hw_params_set_period_size_near(pcm, hw, &period, &period_dir);
    if (err < 0) {
        rc = map_alsa_err(err, true, false);
        goto fail_hw;
    }
    hw_buf = (period <= (snd_pcm_uframes_t)BLOOD_AUDIO_MAX_PERIOD_FRAMES / 4u)
        ? (period * 4u)
        : (snd_pcm_uframes_t)BLOOD_AUDIO_MAX_PERIOD_FRAMES;
    if (hw_buf == 0u) {
        hw_buf = BLOOD_AUDIO_MIN_PERIOD_FRAMES;
    }
    err = api->hw_params_set_buffer_size_near(pcm, hw, &hw_buf);
    if (err < 0) {
        rc = map_alsa_err(err, true, false);
        goto fail_hw;
    }
    err = api->hw_params(pcm, hw);
    if (err < 0) {
        rc = map_alsa_err(err, true, false);
        goto fail_hw;
    }
    free(hw);
    hw = NULL;

    err = api->pcm_prepare(pcm);
    if (err < 0) {
        *out_os_err = neg_err_to_os_error(err);
        (void)api->pcm_close(pcm);
        return map_alsa_err(err, false, false);
    }

    uint32_t period_frames;
    if (period < BLOOD_AUDIO_MIN_PERIOD_FRAMES) {
        period_frames = BLOOD_AUDIO_MIN_PERIOD_FRAMES;
    } else if (period > BLOOD_AUDIO_MAX_PERIOD_FRAMES) {
        period_frames = BLOOD_AUDIO_MAX_PERIOD_FRAMES;
    } else {
        period_frames = (uint32_t)period;
    }

    void *raw = NULL;
    if (posix_memalign(&raw, 64u, sizeof(BloodAudioStream)) != 0 || raw == NULL) {
        (void)api->pcm_close(pcm);
        return BLOOD_AUDIO_ERR_BACKEND;
    }
    BloodAudioStream *s = (BloodAudioStream *)raw;
    memset(s, 0, sizeof(*s));
    s->api = ctx->api;
    s->pcm = pcm;
    s->stop_efd = -1;
    s->dir = ctx->dir;
    s->sample_rate = (uint32_t)rate;
    s->channels = (uint16_t)ch;
    s->is_s16 = is_s16;
    s->period_frames = period_frames;
    atomic_init(&s->closing, 0u);
    atomic_init(&s->paused, 0u);
    atomic_init(&s->state, BLOOD_AUDIO_STATE_RUNNING);
    atomic_init(&s->inflight_app_frames, 0u);

    if (pthread_mutex_init(&s->io_mu, NULL) != 0) {
        stream_destroy(s);
        return BLOOD_AUDIO_ERR_BACKEND;
    }
    s->io_mu_init = true;
    if (!cond_init_monotonic(&s->io_cv)) {
        stream_destroy(s);
        return BLOOD_AUDIO_ERR_BACKEND;
    }
    s->io_cv_init = true;

    uint64_t min_frames = ((uint64_t)rate * (uint64_t)ctx->buffer_ms + 999u) / 1000u;
    if (min_frames == 0u) {
        min_frames = 1u;
    }
    rc = blood_audio_ring_init(&s->ring, min_frames, (uint32_t)ch);
    if (rc != BLOOD_AUDIO_OK) {
        stream_destroy(s);
        return rc;
    }
    s->ring_init = true;

    rc = blood_audio_signal_init(&s->signal);
    if (rc != BLOOD_AUDIO_OK) {
        stream_destroy(s);
        return rc;
    }
    s->signal_init = true;

    s->stop_efd = eventfd(0u, EFD_NONBLOCK | EFD_CLOEXEC);
    if (s->stop_efd < 0) {
        *out_os_err = neg_err_to_os_error(-errno);
        stream_destroy(s);
        return BLOOD_AUDIO_ERR_BACKEND;
    }

    size_t scratch_samples = (size_t)period_frames * (size_t)ch;
    s->scratch_f32 = (float *)calloc(scratch_samples, sizeof(float));
    if (s->scratch_f32 == NULL) {
        stream_destroy(s);
        return BLOOD_AUDIO_ERR_BACKEND;
    }
    if (is_s16) {
        s->scratch_s16 = (int16_t *)calloc(scratch_samples, sizeof(int16_t));
        if (s->scratch_s16 == NULL) {
            stream_destroy(s);
            return BLOOD_AUDIO_ERR_BACKEND;
        }
    }

    *out_stream = s;
    return BLOOD_AUDIO_OK;

fail_hw:
    *out_os_err = neg_err_to_os_error(err);
    free(hw);
    (void)api->pcm_close(pcm);
    return rc;
}

static void *alsa_worker_main(void *arg) {
    (void)cancel_disable();
    BloodAudioOpenCtx *ctx = (BloodAudioOpenCtx *)arg;
    BloodAudioStream *stream = NULL;
    int32_t os_err = 0;
    int32_t status = open_alsa_stream(ctx, &stream, &os_err);

    (void)pthread_mutex_lock(&ctx->mu);
    if (ctx->abandoned) {
        (void)pthread_mutex_unlock(&ctx->mu);
        stream_destroy(stream);
        open_ctx_destroy(ctx);
        (void)atomic_fetch_sub_explicit(&g_orphaned_opens, 1u, memory_order_acq_rel);
        open_permit_release();
        return NULL;
    }
    ctx->status = status;
    ctx->os_error = os_err;
    ctx->stream = stream;
    ctx->open_done = true;
    (void)pthread_cond_signal(&ctx->cv);
    if (status != BLOOD_AUDIO_OK) {
        /* Caller joins this thread, destroys `ctx`, and releases the permit. */
        (void)pthread_mutex_unlock(&ctx->mu);
        return NULL;
    }
    while (!ctx->caller_released) {
        (void)pthread_cond_wait(&ctx->cv, &ctx->mu);
    }
    bool start_running = ctx->start_running;
    (void)pthread_mutex_unlock(&ctx->mu);

    if (!start_running) {
        stream_destroy(stream);
        (void)pthread_mutex_lock(&ctx->mu);
        bool ab = ctx->abandoned;
        ctx->abort_done = true;
        if (!ab) {
            (void)pthread_cond_signal(&ctx->cv);
        }
        (void)pthread_mutex_unlock(&ctx->mu);
        if (ab) {
            open_ctx_destroy(ctx);
            (void)atomic_fetch_sub_explicit(&g_orphaned_opens, 1u, memory_order_acq_rel);
            open_permit_release();
        }
        return NULL;
    }

    open_ctx_destroy(ctx);
    if (stream->dir == BLOOD_AUDIO_DIR_OUTPUT) {
        worker_run_playback(stream);
    } else {
        worker_run_capture(stream);
    }
    return NULL;
}

int32_t blood_audio_open(
    uint32_t dir,
    uint32_t req_rate,
    uint16_t req_channels,
    uint32_t buffer_ms,
    uint32_t open_timeout_ms,
    const uint8_t *device_id_ptr,
    size_t device_id_len,
    struct OpenInfo *out
) {
    if (out == NULL) {
        return BLOOD_AUDIO_ERR_INVALID;
    }
    memset(out, 0, sizeof(*out));

    if (dir != BLOOD_AUDIO_DIR_OUTPUT && dir != BLOOD_AUDIO_DIR_INPUT) {
        return BLOOD_AUDIO_ERR_INVALID;
    }
    if (req_rate > BLOOD_AUDIO_MAX_RATE || req_channels > BLOOD_AUDIO_MAX_CHANNELS) {
        return BLOOD_AUDIO_ERR_INVALID;
    }
    if (buffer_ms > BLOOD_AUDIO_MAX_BUFFER_MS || open_timeout_ms > BLOOD_AUDIO_MAX_OPEN_MS) {
        return BLOOD_AUDIO_ERR_INVALID;
    }
    if (device_id_ptr == NULL && device_id_len != 0u) {
        return BLOOD_AUDIO_ERR_INVALID;
    }

    bool is_default = blood_audio_is_default_device(device_id_ptr, device_id_len);
    if (!is_default) {
        if (device_id_len > BLOOD_AUDIO_MAX_DEVICE_ID) {
            return BLOOD_AUDIO_ERR_INVALID;
        }
        for (size_t i = 0u; i < device_id_len; i++) {
            if (device_id_ptr[i] == 0u) {
                return BLOOD_AUDIO_ERR_INVALID;
            }
        }
    }

    uint32_t eff_buf_ms = (buffer_ms != 0u)
        ? buffer_ms
        : ((dir == BLOOD_AUDIO_DIR_OUTPUT)
            ? BLOOD_AUDIO_DEFAULT_OUT_BUF_MS
            : BLOOD_AUDIO_DEFAULT_IN_BUF_MS);
    uint32_t eff_timeout_ms = (open_timeout_ms != 0u)
        ? open_timeout_ms
        : BLOOD_AUDIO_DEFAULT_OPEN_MS;

    struct timespec deadline;
    if (!compute_monotonic_deadline(eff_timeout_ms, &deadline)) {
        return BLOOD_AUDIO_ERR_BACKEND;
    }

    int old_cancel = cancel_disable();

    int32_t table_rc = BLOOD_AUDIO_OK;
    BloodAudioTable *table = table_get(&table_rc);
    if (table == NULL) {
        cancel_restore(old_cancel);
        return table_rc;
    }

    BloodAlsaApi api;
    if (!alsa_get_api(&api)) {
        cancel_restore(old_cancel);
        return BLOOD_AUDIO_ERR_UNSUPPORTED;
    }

    if (!open_permit_acquire()) {
        cancel_restore(old_cancel);
        return BLOOD_AUDIO_ERR_BUSY;
    }

    BloodAudioOpenCtx *ctx = (BloodAudioOpenCtx *)calloc(1u, sizeof(*ctx));
    if (ctx == NULL) {
        open_permit_release();
        cancel_restore(old_cancel);
        return BLOOD_AUDIO_ERR_BACKEND;
    }
    ctx->api = api;
    ctx->dir = dir;
    ctx->req_rate = req_rate;
    ctx->req_channels = req_channels;
    ctx->buffer_ms = eff_buf_ms;
    if (is_default) {
        memcpy(ctx->device_name, "default", sizeof("default"));
    } else if (device_id_len > 0u) {
        memcpy(ctx->device_name, device_id_ptr, device_id_len);
        ctx->device_name[device_id_len] = '\0';
    }

    if (pthread_mutex_init(&ctx->mu, NULL) != 0) {
        open_ctx_destroy(ctx);
        open_permit_release();
        cancel_restore(old_cancel);
        return BLOOD_AUDIO_ERR_BACKEND;
    }
    ctx->mu_init = true;

    if (!cond_init_monotonic(&ctx->cv)) {
        open_ctx_destroy(ctx);
        open_permit_release();
        cancel_restore(old_cancel);
        return BLOOD_AUDIO_ERR_BACKEND;
    }
    ctx->cv_init = true;

    pthread_t thread;
    if (pthread_create(&thread, NULL, alsa_worker_main, ctx) != 0) {
        open_ctx_destroy(ctx);
        open_permit_release();
        cancel_restore(old_cancel);
        return BLOOD_AUDIO_ERR_BACKEND;
    }

    int wait_rc = 0;
    (void)pthread_mutex_lock(&ctx->mu);
    while (!ctx->open_done) {
        wait_rc = pthread_cond_timedwait(&ctx->cv, &ctx->mu, &deadline);
        if (wait_rc == ETIMEDOUT || (wait_rc != 0 && wait_rc != EINTR)) {
            break;
        }
    }
    if (!ctx->open_done) {
        /* Transfer cleanup ownership of `ctx` and the reserved permit to the detached worker. */
        (void)atomic_fetch_add_explicit(&g_orphaned_opens, 1u, memory_order_acq_rel);
        ctx->abandoned = true;
        (void)pthread_mutex_unlock(&ctx->mu);
        int drc = pthread_detach(thread);
        (void)drc; /* Joinable thread is detached; if detach ever failed, do not block here. */
        cancel_restore(old_cancel);
        if (wait_rc == ETIMEDOUT) {
            return BLOOD_AUDIO_ERR_TIMEOUT;
        }
        out->os_error = (wait_rc > 0) ? (int32_t)wait_rc : 0;
        return BLOOD_AUDIO_ERR_BACKEND;
    }

    int32_t status = ctx->status;
    int32_t os_err = ctx->os_error;
    BloodAudioStream *stream = ctx->stream;
    (void)pthread_mutex_unlock(&ctx->mu);

    if (status != BLOOD_AUDIO_OK || stream == NULL) {
        (void)pthread_join(thread, NULL);
        open_ctx_destroy(ctx);
        open_permit_release();
        cancel_restore(old_cancel);
        out->os_error = os_err;
        return (status != BLOOD_AUDIO_OK) ? status : BLOOD_AUDIO_ERR_BACKEND;
    }

    /* Copy negotiated metadata and publish `worker` before exposing handle in `g_table`. */
    uint32_t sample_rate = stream->sample_rate;
    uint16_t channels = stream->channels;
    uint64_t capacity_frames = stream->ring.cap_frames;
    stream->worker = thread;

    uint64_t handle = 0u;
    int32_t alloc_rc = blood_audio_table_alloc(table, stream, stream_wake_close, &handle);

    (void)pthread_mutex_lock(&ctx->mu);
    ctx->start_running = (alloc_rc == BLOOD_AUDIO_OK);
    ctx->caller_released = true;
    (void)pthread_cond_signal(&ctx->cv);
    if (alloc_rc != BLOOD_AUDIO_OK) {
        while (!ctx->abort_done) {
            int awrc = pthread_cond_timedwait(&ctx->cv, &ctx->mu, &deadline);
            if (awrc == ETIMEDOUT || (awrc != 0 && awrc != EINTR)) {
                break;
            }
        }
        if (!ctx->abort_done) {
            (void)atomic_fetch_add_explicit(&g_orphaned_opens, 1u, memory_order_acq_rel);
            ctx->abandoned = true;
            (void)pthread_mutex_unlock(&ctx->mu);
            int drc = pthread_detach(thread);
            (void)drc;
            cancel_restore(old_cancel);
            return alloc_rc;
        }
        (void)pthread_mutex_unlock(&ctx->mu);
        (void)pthread_join(thread, NULL);
        open_ctx_destroy(ctx);
        open_permit_release();
        cancel_restore(old_cancel);
        return alloc_rc;
    }
    (void)pthread_mutex_unlock(&ctx->mu);
    open_permit_release();
    cancel_restore(old_cancel);

    out->handle = handle;
    out->sample_rate = sample_rate;
    out->channels = channels;
    out->pad = 0u;
    out->capacity_frames = capacity_frames;
    out->os_error = 0;
    out->pad2 = 0;
    return BLOOD_AUDIO_OK;
}

int32_t blood_audio_write(
    uint64_t handle,
    const float *samples_ptr,
    size_t samples_len,
    uint64_t timeout_ms,
    uint64_t *out_frames
) {
    if (out_frames != NULL) {
        *out_frames = 0u;
    }
    if (out_frames == NULL || (samples_ptr == NULL && samples_len > 0u)) {
        return BLOOD_AUDIO_ERR_INVALID;
    }
    uint64_t deadline_ms = blood_audio_deadline_ms(timeout_ms);
    int old_cancel = cancel_disable();

    int32_t table_rc = BLOOD_AUDIO_OK;
    BloodAudioTable *table = table_get(&table_rc);
    if (table == NULL) {
        cancel_restore(old_cancel);
        return table_rc;
    }

    void *payload = NULL;
    BloodAudioSlot *slot = NULL;
    int32_t rc = blood_audio_table_acquire(table, handle, &payload, &slot);
    if (rc != BLOOD_AUDIO_OK) {
        cancel_restore(old_cancel);
        return rc;
    }
    BloodAudioStream *s = (BloodAudioStream *)payload;

    if (s->dir != BLOOD_AUDIO_DIR_OUTPUT) {
        rc = BLOOD_AUDIO_ERR_INVALID;
        goto release;
    }
    size_t ch = (size_t)s->channels;
    if (ch == 0u || (samples_len % ch) != 0u) {
        rc = BLOOD_AUDIO_ERR_INVALID;
        goto release;
    }
    uint64_t total_frames = (uint64_t)(samples_len / ch);
    if (total_frames == 0u) {
        rc = BLOOD_AUDIO_OK;
        goto release;
    }

    rc = stream_io_lock_until(s, timeout_ms, deadline_ms, false);
    if (rc == BLOOD_AUDIO_ERR_TIMEOUT) {
        rc = (atomic_load_explicit(&s->state, memory_order_acquire) ==
              BLOOD_AUDIO_STATE_DISCONNECTED)
            ? BLOOD_AUDIO_ERR_DISCONNECTED
            : BLOOD_AUDIO_OK;
        goto release;
    }
    if (rc != BLOOD_AUDIO_OK) {
        goto release;
    }

    uint64_t written = 0u;
    for (;;) {
        if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
            rc = BLOOD_AUDIO_ERR_CLOSED;
            break;
        }
        if (atomic_load_explicit(&s->state, memory_order_acquire) == BLOOD_AUDIO_STATE_DISCONNECTED) {
            rc = BLOOD_AUDIO_ERR_DISCONNECTED;
            break;
        }
        written = blood_audio_ring_write_sanitized(&s->ring, samples_ptr, total_frames);
        if (written > 0u || timeout_ms == 0u) {
            rc = BLOOD_AUDIO_OK;
            break;
        }
        blood_audio_signal_arm(&s->signal);
        if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u ||
            atomic_load_explicit(&s->state, memory_order_acquire) == BLOOD_AUDIO_STATE_DISCONNECTED ||
            blood_audio_ring_available_write(&s->ring) > 0u) {
            blood_audio_signal_disarm(&s->signal);
            continue;
        }
        BloodAudioWaitResult wr = blood_audio_signal_wait_until_ms(&s->signal, deadline_ms);
        if (wr == BLOOD_AUDIO_WAIT_TIMEOUT) {
            if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
                rc = BLOOD_AUDIO_ERR_CLOSED;
            } else if (atomic_load_explicit(&s->state, memory_order_acquire) ==
                       BLOOD_AUDIO_STATE_DISCONNECTED) {
                rc = BLOOD_AUDIO_ERR_DISCONNECTED;
            } else {
                rc = BLOOD_AUDIO_OK;
            }
            break;
        }
        if (wr == BLOOD_AUDIO_WAIT_ERROR) {
            rc = BLOOD_AUDIO_ERR_BACKEND;
            break;
        }
    }
    stream_io_unlock(s);
    *out_frames = written;

release:
    blood_audio_table_release(table, slot);
    cancel_restore(old_cancel);
    return rc;
}

int32_t blood_audio_read(
    uint64_t handle,
    float *out_ptr,
    size_t out_len,
    uint64_t timeout_ms,
    uint64_t *out_frames
) {
    if (out_frames != NULL) {
        *out_frames = 0u;
    }
    if (out_frames == NULL || (out_ptr == NULL && out_len > 0u)) {
        return BLOOD_AUDIO_ERR_INVALID;
    }
    uint64_t deadline_ms = blood_audio_deadline_ms(timeout_ms);
    int old_cancel = cancel_disable();

    int32_t table_rc = BLOOD_AUDIO_OK;
    BloodAudioTable *table = table_get(&table_rc);
    if (table == NULL) {
        cancel_restore(old_cancel);
        return table_rc;
    }

    void *payload = NULL;
    BloodAudioSlot *slot = NULL;
    int32_t rc = blood_audio_table_acquire(table, handle, &payload, &slot);
    if (rc != BLOOD_AUDIO_OK) {
        cancel_restore(old_cancel);
        return rc;
    }
    BloodAudioStream *s = (BloodAudioStream *)payload;

    if (s->dir != BLOOD_AUDIO_DIR_INPUT) {
        rc = BLOOD_AUDIO_ERR_INVALID;
        goto release;
    }
    size_t ch = (size_t)s->channels;
    if (ch == 0u || (out_len % ch) != 0u) {
        rc = BLOOD_AUDIO_ERR_INVALID;
        goto release;
    }
    uint64_t want_frames = (uint64_t)(out_len / ch);
    if (want_frames == 0u) {
        rc = BLOOD_AUDIO_OK;
        goto release;
    }

    rc = stream_io_lock_until(s, timeout_ms, deadline_ms, false);
    if (rc == BLOOD_AUDIO_ERR_TIMEOUT) {
        rc = (atomic_load_explicit(&s->state, memory_order_acquire) ==
              BLOOD_AUDIO_STATE_DISCONNECTED)
            ? BLOOD_AUDIO_ERR_DISCONNECTED
            : BLOOD_AUDIO_OK;
        goto release;
    }
    if (rc != BLOOD_AUDIO_OK) {
        goto release;
    }

    uint64_t got = 0u;
    for (;;) {
        if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
            rc = BLOOD_AUDIO_ERR_CLOSED;
            break;
        }
        if (atomic_load_explicit(&s->state, memory_order_acquire) == BLOOD_AUDIO_STATE_DISCONNECTED) {
            rc = BLOOD_AUDIO_ERR_DISCONNECTED;
            break;
        }
        got = blood_audio_ring_read(&s->ring, out_ptr, want_frames);
        if (got > 0u || timeout_ms == 0u) {
            rc = BLOOD_AUDIO_OK;
            break;
        }
        blood_audio_signal_arm(&s->signal);
        if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u ||
            atomic_load_explicit(&s->state, memory_order_acquire) == BLOOD_AUDIO_STATE_DISCONNECTED ||
            blood_audio_ring_available_read(&s->ring) > 0u) {
            blood_audio_signal_disarm(&s->signal);
            continue;
        }
        BloodAudioWaitResult wr = blood_audio_signal_wait_until_ms(&s->signal, deadline_ms);
        if (wr == BLOOD_AUDIO_WAIT_TIMEOUT) {
            if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
                rc = BLOOD_AUDIO_ERR_CLOSED;
            } else if (atomic_load_explicit(&s->state, memory_order_acquire) ==
                       BLOOD_AUDIO_STATE_DISCONNECTED) {
                rc = BLOOD_AUDIO_ERR_DISCONNECTED;
            } else {
                rc = BLOOD_AUDIO_OK;
            }
            break;
        }
        if (wr == BLOOD_AUDIO_WAIT_ERROR) {
            rc = BLOOD_AUDIO_ERR_BACKEND;
            break;
        }
    }
    stream_io_unlock(s);
    *out_frames = got;

release:
    blood_audio_table_release(table, slot);
    cancel_restore(old_cancel);
    return rc;
}

int32_t blood_audio_drain(uint64_t handle, uint64_t timeout_ms) {
    uint64_t deadline_ms = blood_audio_deadline_ms(timeout_ms);
    int old_cancel = cancel_disable();

    int32_t table_rc = BLOOD_AUDIO_OK;
    BloodAudioTable *table = table_get(&table_rc);
    if (table == NULL) {
        cancel_restore(old_cancel);
        return table_rc;
    }

    void *payload = NULL;
    BloodAudioSlot *slot = NULL;
    int32_t rc = blood_audio_table_acquire(table, handle, &payload, &slot);
    if (rc != BLOOD_AUDIO_OK) {
        cancel_restore(old_cancel);
        return rc;
    }
    BloodAudioStream *s = (BloodAudioStream *)payload;

    if (s->dir != BLOOD_AUDIO_DIR_OUTPUT) {
        rc = BLOOD_AUDIO_ERR_INVALID;
        goto release;
    }
    if (atomic_load_explicit(&s->state, memory_order_acquire) == BLOOD_AUDIO_STATE_DISCONNECTED) {
        rc = BLOOD_AUDIO_ERR_DISCONNECTED;
        goto release;
    }
    if (atomic_load_explicit(&s->paused, memory_order_acquire) != 0u) {
        rc = BLOOD_AUDIO_ERR_INVALID;
        goto release;
    }

    /* Serialize with `write` so `s->signal` retains a single concurrent waiter; abort if paused. */
    rc = stream_io_lock_until(s, timeout_ms, deadline_ms, true);
    if (rc != BLOOD_AUDIO_OK) {
        goto release;
    }

    for (;;) {
        if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
            rc = BLOOD_AUDIO_ERR_CLOSED;
            break;
        }
        if (atomic_load_explicit(&s->state, memory_order_acquire) == BLOOD_AUDIO_STATE_DISCONNECTED) {
            rc = BLOOD_AUDIO_ERR_DISCONNECTED;
            break;
        }
        if (atomic_load_explicit(&s->paused, memory_order_acquire) != 0u) {
            rc = BLOOD_AUDIO_ERR_INVALID;
            break;
        }
        if (stream_is_drained(s)) {
            rc = BLOOD_AUDIO_OK;
            break;
        }
        if (timeout_ms == 0u) {
            rc = BLOOD_AUDIO_ERR_TIMEOUT;
            break;
        }
        blood_audio_signal_arm(&s->signal);
        if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u ||
            atomic_load_explicit(&s->state, memory_order_acquire) == BLOOD_AUDIO_STATE_DISCONNECTED ||
            atomic_load_explicit(&s->paused, memory_order_acquire) != 0u ||
            stream_is_drained(s)) {
            blood_audio_signal_disarm(&s->signal);
            continue;
        }
        BloodAudioWaitResult wr = blood_audio_signal_wait_until_ms(&s->signal, deadline_ms);
        if (wr == BLOOD_AUDIO_WAIT_TIMEOUT) {
            if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
                rc = BLOOD_AUDIO_ERR_CLOSED;
            } else if (atomic_load_explicit(&s->state, memory_order_acquire) ==
                       BLOOD_AUDIO_STATE_DISCONNECTED) {
                rc = BLOOD_AUDIO_ERR_DISCONNECTED;
            } else if (atomic_load_explicit(&s->paused, memory_order_acquire) != 0u) {
                rc = BLOOD_AUDIO_ERR_INVALID;
            } else if (stream_is_drained(s)) {
                rc = BLOOD_AUDIO_OK;
            } else {
                rc = BLOOD_AUDIO_ERR_TIMEOUT;
            }
            break;
        }
        if (wr == BLOOD_AUDIO_WAIT_ERROR) {
            rc = BLOOD_AUDIO_ERR_BACKEND;
            break;
        }
    }
    stream_io_unlock(s);

release:
    blood_audio_table_release(table, slot);
    cancel_restore(old_cancel);
    return rc;
}

int32_t blood_audio_set_paused(uint64_t handle, uint32_t paused) {
    int old_cancel = cancel_disable();
    int32_t table_rc = BLOOD_AUDIO_OK;
    BloodAudioTable *table = table_get(&table_rc);
    if (table == NULL) {
        cancel_restore(old_cancel);
        return table_rc;
    }

    void *payload = NULL;
    BloodAudioSlot *slot = NULL;
    int32_t rc = blood_audio_table_acquire(table, handle, &payload, &slot);
    if (rc != BLOOD_AUDIO_OK) {
        cancel_restore(old_cancel);
        return rc;
    }
    BloodAudioStream *s = (BloodAudioStream *)payload;

    if (s->dir != BLOOD_AUDIO_DIR_OUTPUT) {
        rc = BLOOD_AUDIO_ERR_INVALID;
    } else if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
        rc = BLOOD_AUDIO_ERR_CLOSED;
    } else if (atomic_load_explicit(&s->state, memory_order_acquire) ==
               BLOOD_AUDIO_STATE_DISCONNECTED) {
        rc = BLOOD_AUDIO_ERR_DISCONNECTED;
    } else {
        uint32_t flag = (paused != 0u) ? 1u : 0u;
        atomic_store_explicit(&s->paused, flag, memory_order_release);
        if (flag != 0u) {
            (void)pthread_mutex_lock(&s->io_mu);
            (void)pthread_cond_broadcast(&s->io_cv);
            (void)pthread_mutex_unlock(&s->io_mu);
        }
        blood_audio_signal_wake(&s->signal);
        rc = write_eventfd(s->stop_efd) ? BLOOD_AUDIO_OK : BLOOD_AUDIO_ERR_BACKEND;
    }

    blood_audio_table_release(table, slot);
    cancel_restore(old_cancel);
    return rc;
}

int32_t blood_audio_stats(uint64_t handle, struct RawStats *out) {
    if (out == NULL) {
        return BLOOD_AUDIO_ERR_INVALID;
    }
    memset(out, 0, sizeof(*out));

    int32_t table_rc = BLOOD_AUDIO_OK;
    BloodAudioTable *table = table_get(&table_rc);
    if (table == NULL) {
        return table_rc;
    }

    void *payload = NULL;
    BloodAudioSlot *slot = NULL;
    int32_t rc = blood_audio_table_acquire(table, handle, &payload, &slot);
    if (rc != BLOOD_AUDIO_OK) {
        return rc;
    }
    BloodAudioStream *s = (BloodAudioStream *)payload;

    uint64_t buffered = blood_audio_ring_buffered(&s->ring);
    if (buffered > s->ring.cap_frames) {
        buffered = s->ring.cap_frames;
    }
    out->buffered_frames = buffered;
    out->capacity_frames = s->ring.cap_frames;
    blood_audio_ring_counters(&s->ring, &out->dropped_frames, &out->xruns);
    if (s->dir == BLOOD_AUDIO_DIR_INPUT) {
        out->paused = BLOOD_AUDIO_STATS_FLAG_INPUT;
    } else {
        uint32_t p = atomic_load_explicit(&s->paused, memory_order_acquire);
        out->paused = (p != 0u) ? BLOOD_AUDIO_STATS_FLAG_PAUSED : 0u;
    }
    out->state = atomic_load_explicit(&s->state, memory_order_acquire);

    blood_audio_table_release(table, slot);
    return BLOOD_AUDIO_OK;
}

void blood_audio_close(uint64_t handle) {
    int old_cancel = cancel_disable();
    BloodAudioTable *table = table_get(NULL);
    if (table == NULL) {
        cancel_restore(old_cancel);
        return;
    }
    void *payload = NULL;
    BloodAudioSlot *slot = NULL;
    if (blood_audio_table_begin_close(table, handle, &payload, &slot) != BLOOD_AUDIO_OK) {
        cancel_restore(old_cancel);
        return;
    }
    BloodAudioStream *s = (BloodAudioStream *)payload;
    /* Only destroy `s` once worker termination is confirmed; avoid self-join deadlock or UAF. */
    if (!pthread_equal(pthread_self(), s->worker) && pthread_join(s->worker, NULL) == 0) {
        stream_destroy(s);
    }
    blood_audio_table_finish_close(table, slot);
    cancel_restore(old_cancel);
}

#endif /* !BLOOD_AUDIO_ABI_DECLS_ONLY */
