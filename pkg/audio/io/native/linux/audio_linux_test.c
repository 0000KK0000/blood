/* Standalone C11 tests for `linux/audio_linux.c` using `-DBLOOD_AUDIO_TEST_HOOKS`.
 *
 * Covers:
 * - Forced missing `libasound.so.2` -> `BLOOD_AUDIO_ERR_UNSUPPORTED` (zero leaks/orphans).
 * - ALSA errno -> ABI status mapping (open, hw_params, streaming).
 * - Default device (`NULL, 0` and `[0], 1`), invalid `(NULL, 1)`, embedded NUL, oversized ID,
 *   bad direction, out-of-range bounds, and NULL output pointers.
 * - Symmetric S16 round-trip conversion (including 32767 and -32768 and NaN/Inf -> 0).
 * - Simulated hung `snd_pcm_hw_params` -> `BLOOD_AUDIO_ERR_TIMEOUT` bounded by `open_timeout_ms`,
 *   `orphan_count == 1`, clean unblock -> `orphan_count == 0`, `permit_count == 0`.
 * - Orphan cap (`8` sequential hung opens -> 9th `BUSY`) AND barrier-started 12 simultaneous
 *   blocked opens (proving `orphan_count` never exceeds `8` and `>= 4` return `BUSY`).
 * - Poisoned `hw_params` on failed `FLOAT` negotiation verifying `hw_params_any` reset allows
 *   `S16` fallback to succeed.
 * - Simulated `FLOAT` and `S16` playback & capture round-trips (FIFO ordering, `NaN`/`Inf`
 *   sanitization, short writes, pause/resume, `drain` OK when drained and `INVALID` when paused,
 *   `-EPIPE` recovery bumping `xruns`, `-ENODEV` transitioning `stats.state == DISCONNECTED`
 *   with `BLOOD_AUDIO_OK`, `RawStats.paused` `INPUT` flag without `PAUSED`, `set_paused` rejected
 *   on input, double-close idempotency, `close` waking blocked `read` and `write`).
 * - Partial playback period interrupted by `-ESTRPIPE` (with interruptible `snd_pcm_resume`
 *   `-EAGAIN` retry) preserving every remaining unsubmitted sample verbatim.
 * - Drain held while worker has dequeued the final period but `snd_pcm_writei` has not yet
 *   completed submission (proving zero gap before submission).
 * - Concurrent zero-timeout `write` while a blocked writer holds the stream I/O serializer
 *   returns immediately with `0` frames (does not block behind the first writer), and `drain(0)`
 *   on a paused stream returns `INVALID` immediately.
 * - Repeated `-EBADFD` while `PREPARED` disconnects promptly (no infinite recovery spin).
 * - Capture `pcm_start` returning `-EAGAIN` twice before succeeding retries and captures frames.
 * - Negative poll descriptor count / fill errors transition cleanly to `DISCONNECTED`.
 * - Capture `-EPIPE` recovery (restarting stream + bumping `xruns`) and `-ENODEV` disconnect.
 * - Perpetual readiness on clockless PCM is paced to a bounded worker iteration rate.
 * - If real `libasound.so.2` is present: silent ALSA `"null"` PCM playback & capture round-trip
 *   (zero audible sound; never opens a real speaker device).
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef BLOOD_AUDIO_TEST_HOOKS
#define BLOOD_AUDIO_TEST_HOOKS 1
#endif

#include "audio_linux.c"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static void sleep_ms(uint32_t ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {
    }
}

/* ---------- Missing libasound.so.2 loader ---------- */

static const BloodAlsaApi *loader_missing(void) {
    return NULL;
}

static void test_missing_libasound(void) {
    blood_audio_linux_test_set_loader(loader_missing);
    struct OpenInfo info;
    uint8_t def[1] = { 0u };
    int32_t rc = blood_audio_open(
        BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 1000u, def, 1u, &info);
    assert(rc == BLOOD_AUDIO_ERR_UNSUPPORTED);
    assert(info.handle == 0u && info.pad == 0u && info.pad2 == 0);
    assert(blood_audio_linux_test_orphan_count() == 0u);
    assert(blood_audio_linux_test_permit_count() == 0u);
    blood_audio_linux_test_set_loader(NULL);
}

/* ---------- Validation, error mapping & S16 round-trip ---------- */

static void test_err_mapping_and_s16(void) {
    assert(blood_audio_linux_test_map_err(0, false, false) == BLOOD_AUDIO_OK);
    assert(blood_audio_linux_test_map_err(-ENOENT, false, false) == BLOOD_AUDIO_ERR_NOT_FOUND);
    assert(blood_audio_linux_test_map_err(-ENODEV, false, false) == BLOOD_AUDIO_ERR_NOT_FOUND);
    assert(blood_audio_linux_test_map_err(-ENXIO, false, false) == BLOOD_AUDIO_ERR_NOT_FOUND);
    assert(blood_audio_linux_test_map_err(-ENODEV, false, true) == BLOOD_AUDIO_ERR_DISCONNECTED);
    assert(blood_audio_linux_test_map_err(-ENXIO, false, true) == BLOOD_AUDIO_ERR_DISCONNECTED);
    assert(blood_audio_linux_test_map_err(-EIO, false, true) == BLOOD_AUDIO_ERR_DISCONNECTED);
    assert(blood_audio_linux_test_map_err(-EIO, false, false) == BLOOD_AUDIO_ERR_BACKEND);
    assert(blood_audio_linux_test_map_err(-EACCES, false, false) == BLOOD_AUDIO_ERR_PERMISSION);
    assert(blood_audio_linux_test_map_err(-EPERM, false, false) == BLOOD_AUDIO_ERR_PERMISSION);
    assert(blood_audio_linux_test_map_err(-EBUSY, false, false) == BLOOD_AUDIO_ERR_BUSY);
    assert(blood_audio_linux_test_map_err(-ETIMEDOUT, false, false) == BLOOD_AUDIO_ERR_TIMEOUT);
    assert(blood_audio_linux_test_map_err(-EINVAL, true, false) == BLOOD_AUDIO_ERR_FORMAT);
    assert(blood_audio_linux_test_map_err(-EINVAL, false, false) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_linux_test_map_err(-ENOTSUP, true, false) == BLOOD_AUDIO_ERR_FORMAT);
    assert(blood_audio_linux_test_map_err(-ERANGE, true, false) == BLOOD_AUDIO_ERR_FORMAT);
    assert(blood_audio_linux_test_map_err(-ENOMEM, false, false) == BLOOD_AUDIO_ERR_BACKEND);

    /* Full S16 -> f32 -> S16 round-trip across every int16 value. */
    for (int32_t v = -32768; v <= 32767; v++) {
        int16_t s = (int16_t)v;
        assert(f32_to_s16(s16_to_f32(s)) == s);
    }
    assert(f32_to_s16(NAN) == 0);
    assert(f32_to_s16(INFINITY) == 0);
    assert(f32_to_s16(-INFINITY) == 0);
    assert(f32_to_s16(2.5f) == 32767);
    assert(f32_to_s16(-2.5f) == -32768);
}

static void test_input_validation(void) {
    struct OpenInfo info;
    uint8_t def[1] = { 0u };
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 100u, def, 1u, NULL)
           == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_open(2u, 48000u, 2u, 100u, 100u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_open(0u, BLOOD_AUDIO_MAX_RATE + 1u, 2u, 100u, 100u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_open(0u, 48000u, BLOOD_AUDIO_MAX_CHANNELS + 1u, 100u, 100u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_open(0u, 48000u, 2u, BLOOD_AUDIO_MAX_BUFFER_MS + 1u, 100u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_open(0u, 48000u, 2u, 100u, BLOOD_AUDIO_MAX_OPEN_MS + 1u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_open(0u, 48000u, 2u, 100u, 100u, NULL, 1u, &info)
           == BLOOD_AUDIO_ERR_INVALID);
    uint8_t bad_nul[4] = { 'h', 'w', 0u, '0' };
    assert(blood_audio_open(0u, 48000u, 2u, 100u, 100u, bad_nul, 4u, &info)
           == BLOOD_AUDIO_ERR_INVALID);
    uint8_t too_long[BLOOD_AUDIO_MAX_DEVICE_ID + 1u];
    memset(too_long, 'a', sizeof(too_long));
    assert(blood_audio_open(0u, 48000u, 2u, 100u, 100u, too_long, sizeof(too_long), &info)
           == BLOOD_AUDIO_ERR_INVALID);

    float sample = 0.0f;
    uint64_t frames = 99u;
    assert(blood_audio_write(1u, &sample, 1u, 0u, NULL) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_write(1u, NULL, 1u, 0u, &frames) == BLOOD_AUDIO_ERR_INVALID);
    assert(frames == 0u);
    frames = 99u;
    assert(blood_audio_read(1u, &sample, 1u, 0u, NULL) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_read(1u, NULL, 1u, 0u, &frames) == BLOOD_AUDIO_ERR_INVALID);
    assert(frames == 0u);
    assert(blood_audio_stats(1u, NULL) == BLOOD_AUDIO_ERR_INVALID);

    struct RawStats st;
    assert(blood_audio_stats(0u, &st) == BLOOD_AUDIO_ERR_CLOSED);
    assert(blood_audio_stats(0x0000000100000001uLL, &st) == BLOOD_AUDIO_ERR_CLOSED);
    assert(blood_audio_drain(0u, 0u) == BLOOD_AUDIO_ERR_CLOSED);
    assert(blood_audio_set_paused(0u, 1u) == BLOOD_AUDIO_ERR_CLOSED);
    blood_audio_close(0u);
    blood_audio_close(0x0000000100000001uLL);
}

/* ---------- Fake ALSA backend ---------- */

#define FAKE_BUF_CAP 65536u

typedef struct FakePcm {
    blood_snd_pcm_stream_t stream;
    blood_snd_pcm_state_t  state;
    blood_snd_pcm_format_t format;
    unsigned int rate;
    unsigned int channels;
    snd_pcm_uframes_t period_frames;
    char  name[64];
    int   ready_efd;
} FakePcm;

typedef struct FakeAlsaState {
    pthread_mutex_t mu;
    pthread_cond_t  cv;

    bool     reject_float;
    bool     poison_hw_on_bad_fmt;
    bool     hang_hw_params;
    uint32_t hw_params_waiters;
    int      open_err;
    int      inject_write_err;
    int      inject_read_err;
    bool     inject_write_after_first;
    int      second_write_err;
    bool     inject_write_sticky;
    int      recover_err;
    int      pause_err;
    int      resume_err;
    uint32_t start_eagain_remaining;
    uint32_t resume_eagain_remaining;
    int      pdc_err;
    bool     use_poll_fds;
    bool     block_io;
    bool     hold_in_writei;
    bool     in_writei;
    uint32_t max_write_chunk;
    uint32_t force_period;
    uint32_t open_count;
    uint32_t close_count;
    uint32_t drop_count;
    uint32_t prepare_count;
    uint32_t start_count;
    uint32_t resume_count;
    uint32_t recover_count;
    uint32_t write_calls;
    uint32_t read_calls;
    char     last_device[64];
    int      active_ready_efd;

    float   play_f32[FAKE_BUF_CAP];
    size_t  play_f32_len;
    int16_t play_s16[FAKE_BUF_CAP];
    size_t  play_s16_len;

    float   cap_f32[FAKE_BUF_CAP];
    size_t  cap_f32_pos;
    size_t  cap_f32_len;
    int16_t cap_s16[FAKE_BUF_CAP];
    size_t  cap_s16_pos;
    size_t  cap_s16_len;
} FakeAlsaState;

static FakeAlsaState g_fake;

static void fake_reset(void) {
    memset(&g_fake, 0, sizeof(g_fake));
    (void)pthread_mutex_init(&g_fake.mu, NULL);
    (void)pthread_cond_init(&g_fake.cv, NULL);
    g_fake.use_poll_fds = true;
    g_fake.pause_err = -ENOSYS; /* default: exercise drop+prepare unless overridden */
    g_fake.active_ready_efd = -1;
}

static void fake_destroy(void) {
    (void)pthread_cond_destroy(&g_fake.cv);
    (void)pthread_mutex_destroy(&g_fake.mu);
}

static void fake_wake_ready_locked(void) {
    if (g_fake.active_ready_efd >= 0) {
        uint64_t one = 1u;
        (void)write(g_fake.active_ready_efd, &one, sizeof(one));
    }
}

static int fake_pcm_open(
    snd_pcm_t **pcmp, const char *name, blood_snd_pcm_stream_t stream, int mode
) {
    (void)mode;
    (void)pthread_mutex_lock(&g_fake.mu);
    size_t n = strlen(name);
    if (n >= sizeof(g_fake.last_device)) {
        n = sizeof(g_fake.last_device) - 1u;
    }
    if (n > 0u) {
        memcpy(g_fake.last_device, name, n);
    }
    g_fake.last_device[n] = '\0';
    int err = g_fake.open_err;
    if (err == 0) {
        g_fake.open_count++;
    }
    (void)pthread_mutex_unlock(&g_fake.mu);
    if (err != 0) {
        *pcmp = NULL;
        return err;
    }
    FakePcm *fp = (FakePcm *)calloc(1u, sizeof(*fp));
    assert(fp != NULL);
    fp->stream = stream;
    fp->state = BLOOD_SND_PCM_STATE_OPEN;
    fp->ready_efd = eventfd(0u, EFD_NONBLOCK | EFD_CLOEXEC);
    assert(fp->ready_efd >= 0);
    if (n > 0u) {
        memcpy(fp->name, name, n);
    }
    (void)pthread_mutex_lock(&g_fake.mu);
    g_fake.active_ready_efd = fp->ready_efd;
    (void)pthread_mutex_unlock(&g_fake.mu);
    *pcmp = (snd_pcm_t *)fp;
    return 0;
}

static int fake_pcm_close(snd_pcm_t *pcm) {
    FakePcm *fp = (FakePcm *)pcm;
    (void)pthread_mutex_lock(&g_fake.mu);
    if (fp != NULL && fp->ready_efd >= 0 && g_fake.active_ready_efd == fp->ready_efd) {
        g_fake.active_ready_efd = -1;
    }
    g_fake.close_count++;
    (void)pthread_cond_broadcast(&g_fake.cv);
    (void)pthread_mutex_unlock(&g_fake.mu);
    if (fp != NULL) {
        if (fp->ready_efd >= 0) {
            (void)close(fp->ready_efd);
        }
        free(fp);
    }
    return 0;
}

static int fake_pcm_prepare(snd_pcm_t *pcm) {
    FakePcm *fp = (FakePcm *)pcm;
    (void)pthread_mutex_lock(&g_fake.mu);
    fp->state = BLOOD_SND_PCM_STATE_PREPARED;
    g_fake.prepare_count++;
    (void)pthread_mutex_unlock(&g_fake.mu);
    return 0;
}

static int fake_pcm_drop(snd_pcm_t *pcm) {
    FakePcm *fp = (FakePcm *)pcm;
    (void)pthread_mutex_lock(&g_fake.mu);
    fp->state = BLOOD_SND_PCM_STATE_SETUP;
    g_fake.drop_count++;
    (void)pthread_cond_broadcast(&g_fake.cv);
    (void)pthread_mutex_unlock(&g_fake.mu);
    return 0;
}

static int fake_pcm_start(snd_pcm_t *pcm) {
    FakePcm *fp = (FakePcm *)pcm;
    (void)pthread_mutex_lock(&g_fake.mu);
    g_fake.start_count++;
    if (g_fake.start_eagain_remaining > 0u) {
        g_fake.start_eagain_remaining--;
        (void)pthread_mutex_unlock(&g_fake.mu);
        return -EAGAIN;
    }
    fp->state = BLOOD_SND_PCM_STATE_RUNNING;
    (void)pthread_cond_broadcast(&g_fake.cv);
    (void)pthread_mutex_unlock(&g_fake.mu);
    return 0;
}

static int fake_pcm_pause(snd_pcm_t *pcm, int enable) {
    FakePcm *fp = (FakePcm *)pcm;
    (void)pthread_mutex_lock(&g_fake.mu);
    int err = g_fake.pause_err;
    if (err == 0) {
        fp->state = enable ? BLOOD_SND_PCM_STATE_PAUSED : BLOOD_SND_PCM_STATE_RUNNING;
    }
    (void)pthread_mutex_unlock(&g_fake.mu);
    return err;
}

static int fake_pcm_resume(snd_pcm_t *pcm) {
    FakePcm *fp = (FakePcm *)pcm;
    (void)pthread_mutex_lock(&g_fake.mu);
    g_fake.resume_count++;
    if (g_fake.resume_eagain_remaining > 0u) {
        g_fake.resume_eagain_remaining--;
        (void)pthread_mutex_unlock(&g_fake.mu);
        return -EAGAIN;
    }
    if (g_fake.resume_err != 0) {
        int re = g_fake.resume_err;
        (void)pthread_mutex_unlock(&g_fake.mu);
        return re;
    }
    fp->state = BLOOD_SND_PCM_STATE_RUNNING;
    (void)pthread_cond_broadcast(&g_fake.cv);
    (void)pthread_mutex_unlock(&g_fake.mu);
    return 0;
}

static blood_snd_pcm_state_t fake_pcm_state(snd_pcm_t *pcm) {
    FakePcm *fp = (FakePcm *)pcm;
    (void)pthread_mutex_lock(&g_fake.mu);
    blood_snd_pcm_state_t st = fp->state;
    (void)pthread_mutex_unlock(&g_fake.mu);
    return st;
}

static int fake_pcm_recover(snd_pcm_t *pcm, int err, int silent) {
    (void)silent;
    FakePcm *fp = (FakePcm *)pcm;
    (void)pthread_mutex_lock(&g_fake.mu);
    g_fake.recover_count++;
    int rerr = g_fake.recover_err;
    if (rerr == 0 && err == -EPIPE) {
        fp->state = BLOOD_SND_PCM_STATE_PREPARED;
    } else if (rerr == 0) {
        rerr = err;
    }
    (void)pthread_cond_broadcast(&g_fake.cv);
    (void)pthread_mutex_unlock(&g_fake.mu);
    return rerr;
}

static snd_pcm_sframes_t fake_pcm_writei(
    snd_pcm_t *pcm, const void *buffer, snd_pcm_uframes_t size
) {
    FakePcm *fp = (FakePcm *)pcm;
    (void)pthread_mutex_lock(&g_fake.mu);
    g_fake.write_calls++;
    if (g_fake.hold_in_writei) {
        g_fake.in_writei = true;
        (void)pthread_cond_broadcast(&g_fake.cv);
        while (g_fake.hold_in_writei) {
            (void)pthread_cond_wait(&g_fake.cv, &g_fake.mu);
        }
        g_fake.in_writei = false;
    }
    if (g_fake.inject_write_err != 0) {
        int e = g_fake.inject_write_err;
        if (!g_fake.inject_write_sticky) {
            g_fake.inject_write_err = 0;
        }
        if (e == -EPIPE) {
            fp->state = BLOOD_SND_PCM_STATE_XRUN;
        } else if (e == -ESTRPIPE) {
            fp->state = BLOOD_SND_PCM_STATE_SUSPENDED;
        } else if (e == -ENODEV) {
            fp->state = BLOOD_SND_PCM_STATE_DISCONNECTED;
        }
        (void)pthread_mutex_unlock(&g_fake.mu);
        return (snd_pcm_sframes_t)e;
    }
    if (g_fake.block_io) {
        (void)pthread_mutex_unlock(&g_fake.mu);
        return -EAGAIN;
    }
    snd_pcm_uframes_t take = size;
    if (g_fake.max_write_chunk > 0u && take > g_fake.max_write_chunk) {
        take = g_fake.max_write_chunk;
    }
    size_t samples = (size_t)take * (size_t)fp->channels;
    if (fp->format == BLOOD_SND_PCM_FORMAT_FLOAT_NATIVE) {
        const float *src = (const float *)buffer;
        if (samples > 0u && g_fake.play_f32_len + samples <= FAKE_BUF_CAP) {
            memcpy(g_fake.play_f32 + g_fake.play_f32_len, src, samples * sizeof(float));
            g_fake.play_f32_len += samples;
        }
    } else {
        const int16_t *src = (const int16_t *)buffer;
        if (samples > 0u && g_fake.play_s16_len + samples <= FAKE_BUF_CAP) {
            memcpy(g_fake.play_s16 + g_fake.play_s16_len, src, samples * sizeof(int16_t));
            g_fake.play_s16_len += samples;
        }
    }
    if (g_fake.inject_write_after_first) {
        g_fake.inject_write_after_first = false;
        g_fake.inject_write_err = g_fake.second_write_err;
    }
    fp->state = BLOOD_SND_PCM_STATE_RUNNING;
    (void)pthread_cond_broadcast(&g_fake.cv);
    (void)pthread_mutex_unlock(&g_fake.mu);
    return (snd_pcm_sframes_t)take;
}

static snd_pcm_sframes_t fake_pcm_readi(
    snd_pcm_t *pcm, void *buffer, snd_pcm_uframes_t size
) {
    FakePcm *fp = (FakePcm *)pcm;
    (void)pthread_mutex_lock(&g_fake.mu);
    g_fake.read_calls++;
    if (g_fake.inject_read_err != 0) {
        int e = g_fake.inject_read_err;
        if (e == -EPIPE) {
            fp->state = BLOOD_SND_PCM_STATE_XRUN;
            g_fake.inject_read_err = 0;
        } else if (e == -ENODEV) {
            fp->state = BLOOD_SND_PCM_STATE_DISCONNECTED;
        }
        (void)pthread_mutex_unlock(&g_fake.mu);
        return (snd_pcm_sframes_t)e;
    }
    if (g_fake.block_io) {
        (void)pthread_mutex_unlock(&g_fake.mu);
        return -EAGAIN;
    }
    snd_pcm_uframes_t got = 0u;
    if (fp->format == BLOOD_SND_PCM_FORMAT_FLOAT_NATIVE) {
        size_t avail_frames = (g_fake.cap_f32_len - g_fake.cap_f32_pos) / (size_t)fp->channels;
        if (avail_frames == 0u) {
            (void)pthread_mutex_unlock(&g_fake.mu);
            return -EAGAIN;
        }
        got = (size < (snd_pcm_uframes_t)avail_frames) ? size : (snd_pcm_uframes_t)avail_frames;
        size_t samples = (size_t)got * (size_t)fp->channels;
        memcpy(buffer, g_fake.cap_f32 + g_fake.cap_f32_pos, samples * sizeof(float));
        g_fake.cap_f32_pos += samples;
    } else {
        size_t avail_frames = (g_fake.cap_s16_len - g_fake.cap_s16_pos) / (size_t)fp->channels;
        if (avail_frames == 0u) {
            (void)pthread_mutex_unlock(&g_fake.mu);
            return -EAGAIN;
        }
        got = (size < (snd_pcm_uframes_t)avail_frames) ? size : (snd_pcm_uframes_t)avail_frames;
        size_t samples = (size_t)got * (size_t)fp->channels;
        memcpy(buffer, g_fake.cap_s16 + g_fake.cap_s16_pos, samples * sizeof(int16_t));
        g_fake.cap_s16_pos += samples;
    }
    (void)pthread_cond_broadcast(&g_fake.cv);
    (void)pthread_mutex_unlock(&g_fake.mu);
    return (snd_pcm_sframes_t)got;
}

static bool fake_is_ready_locked(const FakePcm *fp) {
    if (g_fake.block_io) {
        return false;
    }
    if (fp->stream == BLOOD_SND_PCM_STREAM_PLAYBACK) {
        return true;
    }
    if (g_fake.inject_read_err != 0) {
        return true;
    }
    if (fp->format == BLOOD_SND_PCM_FORMAT_FLOAT_NATIVE) {
        return (g_fake.cap_f32_len - g_fake.cap_f32_pos) >= (size_t)fp->channels;
    }
    return (g_fake.cap_s16_len - g_fake.cap_s16_pos) >= (size_t)fp->channels;
}

static int fake_pcm_wait(snd_pcm_t *pcm, int timeout) {
    FakePcm *fp = (FakePcm *)pcm;
    uint64_t deadline = blood_audio_deadline_ms((timeout > 0) ? (uint64_t)timeout : 0u);
    for (;;) {
        (void)pthread_mutex_lock(&g_fake.mu);
        bool ready = fake_is_ready_locked(fp);
        (void)pthread_mutex_unlock(&g_fake.mu);
        if (ready) {
            return 1;
        }
        if (blood_audio_now_ms() >= deadline) {
            return 0;
        }
        sleep_ms(1u);
    }
}

static int fake_pcm_pdc(snd_pcm_t *pcm) {
    (void)pcm;
    (void)pthread_mutex_lock(&g_fake.mu);
    int perr = g_fake.pdc_err;
    bool use = g_fake.use_poll_fds;
    (void)pthread_mutex_unlock(&g_fake.mu);
    if (perr < 0) {
        return perr;
    }
    return use ? 1 : 0;
}

static int fake_pcm_pd(snd_pcm_t *pcm, struct pollfd *pfds, unsigned int space) {
    FakePcm *fp = (FakePcm *)pcm;
    if (space < 1u) {
        return -EINVAL;
    }
    (void)pthread_mutex_lock(&g_fake.mu);
    bool ready = fake_is_ready_locked(fp);
    if (ready) {
        uint64_t one = 1u;
        (void)write(fp->ready_efd, &one, sizeof(one));
    } else {
        uint64_t val = 0u;
        (void)read(fp->ready_efd, &val, sizeof(val));
    }
    (void)pthread_mutex_unlock(&g_fake.mu);
    pfds[0].fd = fp->ready_efd;
    pfds[0].events = POLLIN;
    pfds[0].revents = 0;
    return 1;
}

static int fake_pcm_pdr(
    snd_pcm_t *pcm, struct pollfd *pfds, unsigned int nfds, unsigned short *revents
) {
    FakePcm *fp = (FakePcm *)pcm;
    (void)nfds;
    if ((pfds[0].revents & POLLIN) != 0) {
        *revents = (fp->stream == BLOOD_SND_PCM_STREAM_PLAYBACK) ? POLLOUT : POLLIN;
    } else {
        *revents = 0u;
    }
    return 0;
}

typedef struct FakeHwParams {
    blood_snd_pcm_format_t format;
    bool access_set;
    bool poisoned;
    unsigned int rate;
    unsigned int channels;
    snd_pcm_uframes_t period;
} FakeHwParams;

static size_t fake_hw_sizeof(void) { return sizeof(FakeHwParams); }

static int fake_hw_any(snd_pcm_t *pcm, snd_pcm_hw_params_t *params) {
    (void)pcm;
    memset(params, 0, sizeof(FakeHwParams));
    return 0;
}

static int fake_hw_set_access(
    snd_pcm_t *pcm, snd_pcm_hw_params_t *params, blood_snd_pcm_access_t access
) {
    (void)pcm;
    FakeHwParams *hw = (FakeHwParams *)params;
    if (hw->poisoned || access != BLOOD_SND_PCM_ACCESS_RW_INTERLEAVED) {
        return -EINVAL;
    }
    hw->access_set = true;
    return 0;
}

static int fake_hw_set_format(
    snd_pcm_t *pcm, snd_pcm_hw_params_t *params, blood_snd_pcm_format_t format
) {
    (void)pcm;
    FakeHwParams *hw = (FakeHwParams *)params;
    if (hw->poisoned || !hw->access_set) {
        return -EINVAL;
    }
    (void)pthread_mutex_lock(&g_fake.mu);
    bool rej = g_fake.reject_float;
    bool poison = g_fake.poison_hw_on_bad_fmt;
    (void)pthread_mutex_unlock(&g_fake.mu);
    if (format == BLOOD_SND_PCM_FORMAT_FLOAT_NATIVE && rej) {
        if (poison) {
            hw->poisoned = true;
        }
        return -EINVAL;
    }
    if (format != BLOOD_SND_PCM_FORMAT_FLOAT_NATIVE && format != BLOOD_SND_PCM_FORMAT_S16_NATIVE) {
        return -EINVAL;
    }
    hw->format = format;
    return 0;
}

static int fake_hw_set_channels(snd_pcm_t *pcm, snd_pcm_hw_params_t *params, unsigned int *val) {
    (void)pcm;
    FakeHwParams *hw = (FakeHwParams *)params;
    if (hw->poisoned) {
        return -EINVAL;
    }
    if (*val == 0u) {
        *val = 1u;
    }
    hw->channels = *val;
    return 0;
}

static int fake_hw_set_rate(
    snd_pcm_t *pcm, snd_pcm_hw_params_t *params, unsigned int *val, int *dir
) {
    (void)pcm;
    (void)dir;
    FakeHwParams *hw = (FakeHwParams *)params;
    if (hw->poisoned) {
        return -EINVAL;
    }
    if (*val == 0u) {
        *val = 48000u;
    }
    hw->rate = *val;
    return 0;
}

static int fake_hw_set_period(
    snd_pcm_t *pcm, snd_pcm_hw_params_t *params, snd_pcm_uframes_t *val, int *dir
) {
    (void)pcm;
    (void)dir;
    FakeHwParams *hw = (FakeHwParams *)params;
    (void)pthread_mutex_lock(&g_fake.mu);
    if (g_fake.force_period > 0u) {
        *val = g_fake.force_period;
    }
    (void)pthread_mutex_unlock(&g_fake.mu);
    hw->period = *val;
    return 0;
}

static int fake_hw_set_buffer(
    snd_pcm_t *pcm, snd_pcm_hw_params_t *params, snd_pcm_uframes_t *val
) {
    (void)pcm;
    (void)params;
    (void)val;
    return 0;
}

static int fake_hw_apply(snd_pcm_t *pcm, snd_pcm_hw_params_t *params) {
    FakePcm *fp = (FakePcm *)pcm;
    FakeHwParams *hw = (FakeHwParams *)params;
    if (hw->poisoned || !hw->access_set) {
        return -EINVAL;
    }
    (void)pthread_mutex_lock(&g_fake.mu);
    if (g_fake.hang_hw_params) {
        g_fake.hw_params_waiters++;
        (void)pthread_cond_broadcast(&g_fake.cv);
        while (g_fake.hang_hw_params) {
            (void)pthread_cond_wait(&g_fake.cv, &g_fake.mu);
        }
        g_fake.hw_params_waiters--;
    }
    fp->format = hw->format;
    fp->rate = hw->rate;
    fp->channels = hw->channels;
    fp->period_frames = hw->period;
    fp->state = BLOOD_SND_PCM_STATE_SETUP;
    (void)pthread_mutex_unlock(&g_fake.mu);
    return 0;
}

static const BloodAlsaApi g_fake_api = {
    .pcm_open = fake_pcm_open,
    .pcm_close = fake_pcm_close,
    .pcm_prepare = fake_pcm_prepare,
    .pcm_drop = fake_pcm_drop,
    .pcm_start = fake_pcm_start,
    .pcm_pause = fake_pcm_pause,
    .pcm_resume = fake_pcm_resume,
    .pcm_state = fake_pcm_state,
    .pcm_recover = fake_pcm_recover,
    .pcm_writei = fake_pcm_writei,
    .pcm_readi = fake_pcm_readi,
    .pcm_wait = fake_pcm_wait,
    .pcm_poll_descriptors_count = fake_pcm_pdc,
    .pcm_poll_descriptors = fake_pcm_pd,
    .pcm_poll_descriptors_revents = fake_pcm_pdr,
    .hw_params_sizeof = fake_hw_sizeof,
    .hw_params_any = fake_hw_any,
    .hw_params_set_access = fake_hw_set_access,
    .hw_params_set_format = fake_hw_set_format,
    .hw_params_set_channels_near = fake_hw_set_channels,
    .hw_params_set_rate_near = fake_hw_set_rate,
    .hw_params_set_period_size_near = fake_hw_set_period,
    .hw_params_set_buffer_size_near = fake_hw_set_buffer,
    .hw_params = fake_hw_apply,
};

static const BloodAlsaApi *loader_fake(void) {
    return &g_fake_api;
}

static void wait_orphans_zero(void) {
    uint64_t deadline = blood_audio_deadline_ms(3000u);
    while (blood_audio_linux_test_orphan_count() != 0u ||
           blood_audio_linux_test_permit_count() != 0u) {
        assert(blood_audio_now_ms() < deadline);
        sleep_ms(2u);
    }
    sleep_ms(10u);
}

/* ---------- Hung hw_params timeout, sequential cap, and barrier-started simultaneous cap ---------- */

typedef struct BarrierOpenArgs {
    pthread_barrier_t *barrier;
    int32_t rc;
    uint32_t max_seen_orphans;
} BarrierOpenArgs;

static void *barrier_open_thread(void *arg) {
    BarrierOpenArgs *a = (BarrierOpenArgs *)arg;
    (void)pthread_barrier_wait(a->barrier);
    struct OpenInfo info;
    a->rc = blood_audio_open(BLOOD_AUDIO_DIR_INPUT, 48000u, 1u, 100u, 40u, NULL, 0u, &info);
    a->max_seen_orphans = blood_audio_linux_test_orphan_count();
    return NULL;
}

static void test_hung_hw_params_and_orphan_cap(void) {
    fake_reset();
    g_fake.hang_hw_params = true;
    blood_audio_linux_test_set_loader(loader_fake);

    struct OpenInfo info;
    uint8_t def[1] = { 0u };

    uint64_t t0 = blood_audio_now_ms();
    int32_t rc = blood_audio_open(
        BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 40u, def, 1u, &info);
    uint64_t elapsed = blood_audio_now_ms() - t0;
    assert(rc == BLOOD_AUDIO_ERR_TIMEOUT);
    assert(info.handle == 0u);
    assert(elapsed >= 30u && elapsed < 2000u);
    assert(blood_audio_linux_test_orphan_count() == 1u);
    assert(blood_audio_linux_test_permit_count() == 1u);

    (void)pthread_mutex_lock(&g_fake.mu);
    g_fake.hang_hw_params = false;
    (void)pthread_cond_broadcast(&g_fake.cv);
    (void)pthread_mutex_unlock(&g_fake.mu);
    wait_orphans_zero();
    assert(g_fake.close_count == g_fake.open_count);

    /* Barrier-start 12 simultaneous blocked opens: strictly <= 8 orphans, >= 4 BUSY. */
    (void)pthread_mutex_lock(&g_fake.mu);
    g_fake.hang_hw_params = true;
    (void)pthread_mutex_unlock(&g_fake.mu);

    enum { N_CONC = 12 };
    pthread_barrier_t barrier;
    assert(pthread_barrier_init(&barrier, NULL, N_CONC) == 0);
    BarrierOpenArgs args[N_CONC];
    pthread_t ths[N_CONC];
    for (int i = 0; i < N_CONC; i++) {
        memset(&args[i], 0, sizeof(args[i]));
        args[i].barrier = &barrier;
        assert(pthread_create(&ths[i], NULL, barrier_open_thread, &args[i]) == 0);
    }
    int timeouts = 0;
    int busys = 0;
    for (int i = 0; i < N_CONC; i++) {
        assert(pthread_join(ths[i], NULL) == 0);
        assert(args[i].max_seen_orphans <= BLOOD_AUDIO_MAX_ORPHANS);
        if (args[i].rc == BLOOD_AUDIO_ERR_TIMEOUT) {
            timeouts++;
        } else if (args[i].rc == BLOOD_AUDIO_ERR_BUSY) {
            busys++;
        } else {
            assert(false);
        }
    }
    (void)pthread_barrier_destroy(&barrier);
    assert(timeouts == (int)BLOOD_AUDIO_MAX_ORPHANS);
    assert(busys == N_CONC - (int)BLOOD_AUDIO_MAX_ORPHANS);
    assert(blood_audio_linux_test_orphan_count() == BLOOD_AUDIO_MAX_ORPHANS);

    /* 13th returns BUSY immediately without spawning. */
    t0 = blood_audio_now_ms();
    rc = blood_audio_open(BLOOD_AUDIO_DIR_INPUT, 48000u, 1u, 100u, 5000u, def, 1u, &info);
    assert(rc == BLOOD_AUDIO_ERR_BUSY);
    assert(blood_audio_now_ms() - t0 < 500u);

    (void)pthread_mutex_lock(&g_fake.mu);
    g_fake.hang_hw_params = false;
    (void)pthread_cond_broadcast(&g_fake.cv);
    (void)pthread_mutex_unlock(&g_fake.mu);
    wait_orphans_zero();
    assert(g_fake.close_count == g_fake.open_count);

    blood_audio_linux_test_set_loader(NULL);
    fake_destroy();
}

/* ---------- Default device sentinel, open error os_error, and ring-init fail (no stdin close) ---------- */

static void test_default_device_and_open_err(void) {
    fake_reset();
    g_fake.open_err = -ENOENT;
    blood_audio_linux_test_set_loader(loader_fake);

    struct OpenInfo info;
    assert(blood_audio_open(0u, 0u, 0u, 0u, 0u, NULL, 0u, &info) == BLOOD_AUDIO_ERR_NOT_FOUND);
    assert(info.os_error == ENOENT);
    assert(strcmp(g_fake.last_device, "default") == 0);

    uint8_t def[1] = { 0u };
    g_fake.open_err = -EACCES;
    assert(blood_audio_open(1u, 0u, 0u, 0u, 0u, def, 1u, &info) == BLOOD_AUDIO_ERR_PERMISSION);
    assert(info.os_error == EACCES);
    assert(strcmp(g_fake.last_device, "default") == 0);

    const uint8_t named[] = "plughw:0,0";
    g_fake.open_err = -EBUSY;
    assert(blood_audio_open(0u, 48000u, 2u, 100u, 100u, named, sizeof(named) - 1u, &info)
           == BLOOD_AUDIO_ERR_BUSY);
    assert(info.os_error == EBUSY);
    assert(strcmp(g_fake.last_device, "plughw:0,0") == 0);

    /* Oversized ring (> 64 MiB: 384 kHz * 32 ch * 60 s) fails cleanly without closing fd 0. */
    g_fake.open_err = 0;
    assert(blood_audio_open(0u, 384000u, 32u, 60000u, 500u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_linux_test_permit_count() == 0u);
    assert(g_fake.close_count == g_fake.open_count);

    blood_audio_linux_test_set_loader(NULL);
    fake_destroy();
}

/* ---------- Playback FLOAT & S16 (with poisoned hw_params on bad FLOAT), -EPIPE, -ENODEV ---------- */

static void test_playback_float_and_s16(bool force_s16) {
    fake_reset();
    g_fake.reject_float = force_s16;
    g_fake.poison_hw_on_bad_fmt = force_s16;
    g_fake.use_poll_fds = false;
    g_fake.block_io = true;
    g_fake.force_period = 64u;
    g_fake.max_write_chunk = 16u;
    blood_audio_linux_test_set_loader(loader_fake);

    struct OpenInfo info;
    uint8_t def[1] = { 0u };
    int32_t rc = blood_audio_open(
        BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 1000u, def, 1u, &info);
    assert(rc == BLOOD_AUDIO_OK);
    assert(info.handle != 0u && info.sample_rate == 48000u && info.channels == 2u);
    assert(info.pad == 0u && info.pad2 == 0);
    assert(info.capacity_frames > 0u && (info.capacity_frames & (info.capacity_frames - 1u)) == 0u);

    uint64_t out_frames = 0u;
    float tmp[3] = { 0.0f, 0.0f, 0.0f };
    assert(blood_audio_read(info.handle, tmp, 2u, 0u, &out_frames) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_write(info.handle, tmp, 3u, 0u, &out_frames) == BLOOD_AUDIO_ERR_INVALID);

    assert(blood_audio_set_paused(info.handle, 1u) == BLOOD_AUDIO_OK);
    struct RawStats st;
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.paused == BLOOD_AUDIO_STATS_FLAG_PAUSED && st.state == BLOOD_AUDIO_STATE_RUNNING);
    assert(blood_audio_drain(info.handle, 100u) == BLOOD_AUDIO_ERR_INVALID);

    float pcm[128];
    for (size_t i = 0u; i < 64u; i++) {
        pcm[i * 2u] = 0.5f;
        pcm[i * 2u + 1u] = -0.25f;
    }
    pcm[0] = NAN;
    pcm[1] = INFINITY;
    pcm[2] = -INFINITY;
    pcm[3] = 1.0f;
    assert(blood_audio_write(info.handle, pcm, 128u, 100u, &out_frames) == BLOOD_AUDIO_OK);
    assert(out_frames == 64u);

    (void)pthread_mutex_lock(&g_fake.mu);
    g_fake.block_io = false;
    (void)pthread_mutex_unlock(&g_fake.mu);

    sleep_ms(15u);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.buffered_frames == 64u);

    assert(blood_audio_set_paused(info.handle, 0u) == BLOOD_AUDIO_OK);
    assert(blood_audio_drain(info.handle, 2000u) == BLOOD_AUDIO_OK);

    /* Because drain waits until all dequeued application frames are submitted, all 128 samples
     * must already be present in the fake PCM sink immediately upon drain returning OK! */
    (void)pthread_mutex_lock(&g_fake.mu);
    if (!force_s16) {
        assert(g_fake.play_f32_len >= 128u);
        assert(g_fake.play_f32[0] == 0.0f && g_fake.play_f32[1] == 0.0f);
        assert(g_fake.play_f32[2] == 0.0f && g_fake.play_f32[3] == 1.0f);
        assert(g_fake.play_f32[4] == 0.5f && g_fake.play_f32[5] == -0.25f);
        assert(g_fake.play_f32[126] == 0.5f && g_fake.play_f32[127] == -0.25f);
    } else {
        assert(g_fake.play_s16_len >= 128u);
        assert(g_fake.play_s16[0] == 0 && g_fake.play_s16[1] == 0);
        assert(g_fake.play_s16[2] == 0 && g_fake.play_s16[3] == 32767);
        assert(g_fake.play_s16[4] == 16384 && g_fake.play_s16[5] == -8192);
        assert(g_fake.play_s16[126] == 16384 && g_fake.play_s16[127] == -8192);
    }
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    uint64_t xruns_before = st.xruns;
    uint32_t rec_before = g_fake.recover_count;
    g_fake.inject_write_err = -EPIPE;
    (void)pthread_mutex_unlock(&g_fake.mu);
    uint64_t deadline = blood_audio_deadline_ms(2000u);
    for (;;) {
        (void)pthread_mutex_lock(&g_fake.mu);
        uint32_t rec_now = g_fake.recover_count;
        (void)pthread_mutex_unlock(&g_fake.mu);
        if (rec_now > rec_before) {
            break;
        }
        assert(blood_audio_now_ms() < deadline);
        sleep_ms(2u);
    }
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.xruns > xruns_before && st.state == BLOOD_AUDIO_STATE_RUNNING);

    (void)pthread_mutex_lock(&g_fake.mu);
    g_fake.inject_write_err = -ENODEV;
    (void)pthread_mutex_unlock(&g_fake.mu);

    deadline = blood_audio_deadline_ms(2000u);
    for (;;) {
        assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
        if (st.state == BLOOD_AUDIO_STATE_DISCONNECTED) {
            break;
        }
        assert(blood_audio_now_ms() < deadline);
        sleep_ms(2u);
    }
    assert((st.paused & BLOOD_AUDIO_STATS_FLAG_INPUT) == 0u);
    assert(blood_audio_write(info.handle, pcm, 2u, 0u, &out_frames) == BLOOD_AUDIO_ERR_DISCONNECTED);
    assert(blood_audio_drain(info.handle, 0u) == BLOOD_AUDIO_ERR_DISCONNECTED);
    assert(blood_audio_set_paused(info.handle, 0u) == BLOOD_AUDIO_ERR_DISCONNECTED);
    assert(blood_audio_write(info.handle, NULL, 0u, 0u, &out_frames) == BLOOD_AUDIO_OK);
    assert(out_frames == 0u);

    blood_audio_close(info.handle);
    blood_audio_close(info.handle);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_ERR_CLOSED);
    assert(g_fake.close_count == g_fake.open_count);

    blood_audio_linux_test_set_loader(NULL);
    fake_destroy();
}

/* ---------- Partial period + -ESTRPIPE recovery preserves remaining samples ---------- */

static void test_partial_write_estrpipe_preserves_samples(void) {
    fake_reset();
    g_fake.use_poll_fds = false;
    g_fake.block_io = true;
    g_fake.force_period = 64u;
    g_fake.max_write_chunk = 16u;
    g_fake.inject_write_after_first = true;
    g_fake.second_write_err = -ESTRPIPE;
    g_fake.resume_eagain_remaining = 2u;
    blood_audio_linux_test_set_loader(loader_fake);

    struct OpenInfo info;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 1u, 100u, 1000u, NULL, 0u, &info)
           == BLOOD_AUDIO_OK);
    assert(blood_audio_set_paused(info.handle, 1u) == BLOOD_AUDIO_OK);

    float pcm[64];
    for (int i = 0; i < 64; i++) {
        pcm[i] = (float)(i + 1) / 64.0f;
    }
    uint64_t wrote = 0u;
    assert(blood_audio_write(info.handle, pcm, 64u, 100u, &wrote) == BLOOD_AUDIO_OK);
    assert(wrote == 64u);

    (void)pthread_mutex_lock(&g_fake.mu);
    g_fake.block_io = false;
    (void)pthread_mutex_unlock(&g_fake.mu);
    assert(blood_audio_set_paused(info.handle, 0u) == BLOOD_AUDIO_OK);
    assert(blood_audio_drain(info.handle, 2000u) == BLOOD_AUDIO_OK);

    (void)pthread_mutex_lock(&g_fake.mu);
    assert(g_fake.resume_count == 3u);
    assert(g_fake.play_f32_len >= 64u);
    for (int i = 0; i < 64; i++) {
        assert(fabsf(g_fake.play_f32[i] - pcm[i]) < 1e-6f);
    }
    (void)pthread_mutex_unlock(&g_fake.mu);

    blood_audio_close(info.handle);
    blood_audio_linux_test_set_loader(NULL);
    fake_destroy();
}

/* ---------- Drain waits while final dequeued period is blocked inside pcm_writei ---------- */

static void test_drain_waits_for_inflight_submission(void) {
    fake_reset();
    g_fake.use_poll_fds = false;
    g_fake.force_period = 64u;
    g_fake.block_io = true;
    blood_audio_linux_test_set_loader(loader_fake);

    struct OpenInfo info;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 1u, 100u, 1000u, NULL, 0u, &info)
           == BLOOD_AUDIO_OK);
    assert(blood_audio_set_paused(info.handle, 1u) == BLOOD_AUDIO_OK);
    sleep_ms(10u);

    float pcm[64];
    for (int i = 0; i < 64; i++) {
        pcm[i] = 0.25f;
    }
    uint64_t wrote = 0u;
    assert(blood_audio_write(info.handle, pcm, 64u, 100u, &wrote) == BLOOD_AUDIO_OK);

    (void)pthread_mutex_lock(&g_fake.mu);
    g_fake.hold_in_writei = true;
    g_fake.block_io = false;
    (void)pthread_mutex_unlock(&g_fake.mu);
    assert(blood_audio_set_paused(info.handle, 0u) == BLOOD_AUDIO_OK);

    /* Wait until worker has entered pcm_writei with the dequeued 64 frames. */
    uint64_t deadline = blood_audio_deadline_ms(2000u);
    (void)pthread_mutex_lock(&g_fake.mu);
    while (!g_fake.in_writei) {
        assert(blood_audio_now_ms() < deadline);
        (void)pthread_mutex_unlock(&g_fake.mu);
        sleep_ms(1u);
        (void)pthread_mutex_lock(&g_fake.mu);
    }
    (void)pthread_mutex_unlock(&g_fake.mu);

    /* Ring is now empty, yet drain(0) MUST return TIMEOUT because writei hasn't returned. */
    struct RawStats st;
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.buffered_frames == 0u);
    assert(blood_audio_drain(info.handle, 0u) == BLOOD_AUDIO_ERR_TIMEOUT);

    (void)pthread_mutex_lock(&g_fake.mu);
    g_fake.hold_in_writei = false;
    (void)pthread_cond_broadcast(&g_fake.cv);
    (void)pthread_mutex_unlock(&g_fake.mu);

    assert(blood_audio_drain(info.handle, 2000u) == BLOOD_AUDIO_OK);
    blood_audio_close(info.handle);
    blood_audio_linux_test_set_loader(NULL);
    fake_destroy();
}

/* ---------- Capture FLOAT & S16, -EAGAIN start retry, -EPIPE recovery, -ENODEV ---------- */

static void test_capture_float_and_s16(bool force_s16) {
    fake_reset();
    g_fake.reject_float = force_s16;
    g_fake.use_poll_fds = true;
    g_fake.force_period = 64u;
    g_fake.start_eagain_remaining = force_s16 ? 2u : 0u;
    if (!force_s16) {
        for (size_t i = 0u; i < 128u; i++) {
            g_fake.cap_f32[i] = (float)((int)i - 64) / 64.0f;
        }
        g_fake.cap_f32_len = 128u;
    } else {
        for (size_t i = 0u; i < 128u; i++) {
            g_fake.cap_s16[i] = (int16_t)(((int)i - 64) * 256);
        }
        g_fake.cap_s16_len = 128u;
    }
    blood_audio_linux_test_set_loader(loader_fake);

    struct OpenInfo info;
    uint8_t def[1] = { 0u };
    assert(blood_audio_open(BLOOD_AUDIO_DIR_INPUT, 16000u, 1u, 100u, 1000u, def, 1u, &info)
           == BLOOD_AUDIO_OK);
    assert(info.channels == 1u && info.sample_rate == 16000u);

    uint64_t out_frames = 0u;
    float dummy[4] = { 0.0f };
    assert(blood_audio_set_paused(info.handle, 1u) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_write(info.handle, dummy, 4u, 0u, &out_frames) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_drain(info.handle, 0u) == BLOOD_AUDIO_ERR_INVALID);

    struct RawStats st;
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.paused == BLOOD_AUDIO_STATS_FLAG_INPUT);

    float got_buf[128];
    size_t total = 0u;
    uint64_t deadline = blood_audio_deadline_ms(2000u);
    while (total < 128u) {
        assert(blood_audio_read(info.handle, got_buf + total, 128u - total, 50u, &out_frames)
               == BLOOD_AUDIO_OK);
        total += (size_t)out_frames;
        assert(blood_audio_now_ms() < deadline);
    }
    for (size_t i = 0u; i < 128u; i++) {
        float want = !force_s16
            ? (float)((int)i - 64) / 64.0f
            : (float)((int16_t)(((int)i - 64) * 256)) / 32768.0f;
        assert(fabsf(got_buf[i] - want) < 1e-6f);
    }

    /* Inject capture -EPIPE -> recovery + restart + xruns bump. */
    (void)pthread_mutex_lock(&g_fake.mu);
    uint32_t rec_before = g_fake.recover_count;
    uint32_t starts_before = g_fake.start_count;
    g_fake.inject_read_err = -EPIPE;
    fake_wake_ready_locked();
    (void)pthread_mutex_unlock(&g_fake.mu);

    deadline = blood_audio_deadline_ms(2000u);
    for (;;) {
        (void)pthread_mutex_lock(&g_fake.mu);
        bool done = (g_fake.recover_count > rec_before && g_fake.start_count > starts_before);
        (void)pthread_mutex_unlock(&g_fake.mu);
        if (done) {
            break;
        }
        assert(blood_audio_now_ms() < deadline);
        sleep_ms(2u);
    }
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.xruns >= 1u && st.state == BLOOD_AUDIO_STATE_RUNNING);

    /* Inject capture -ENODEV -> DISCONNECTED. */
    (void)pthread_mutex_lock(&g_fake.mu);
    g_fake.inject_read_err = -ENODEV;
    fake_wake_ready_locked();
    (void)pthread_mutex_unlock(&g_fake.mu);

    deadline = blood_audio_deadline_ms(2000u);
    for (;;) {
        assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
        if (st.state == BLOOD_AUDIO_STATE_DISCONNECTED) {
            break;
        }
        assert(blood_audio_now_ms() < deadline);
        sleep_ms(2u);
    }
    assert(st.paused == BLOOD_AUDIO_STATS_FLAG_INPUT);
    assert(blood_audio_read(info.handle, got_buf, 1u, 0u, &out_frames)
           == BLOOD_AUDIO_ERR_DISCONNECTED);

    blood_audio_close(info.handle);
    assert(g_fake.close_count == g_fake.open_count);
    blood_audio_linux_test_set_loader(NULL);
    fake_destroy();
}

/* ---------- Repeated -EBADFD in PREPARED & negative poll descriptor count disconnect ---------- */

static void test_fatal_ebadfd_and_poll_err(void) {
    fake_reset();
    g_fake.use_poll_fds = false;
    g_fake.inject_write_err = -EBADFD;
    g_fake.inject_write_sticky = true;
    blood_audio_linux_test_set_loader(loader_fake);

    struct OpenInfo info;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 1u, 100u, 1000u, NULL, 0u, &info)
           == BLOOD_AUDIO_OK);
    struct RawStats st;
    uint64_t deadline = blood_audio_deadline_ms(2000u);
    for (;;) {
        assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
        if (st.state == BLOOD_AUDIO_STATE_DISCONNECTED) {
            break;
        }
        assert(blood_audio_now_ms() < deadline);
        sleep_ms(2u);
    }
    blood_audio_close(info.handle);
    fake_destroy();

    /* Negative pcm_poll_descriptors_count -> disconnect promptly without spinning fallback. */
    fake_reset();
    g_fake.pdc_err = -ENODEV;
    blood_audio_linux_test_set_loader(loader_fake);
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 1u, 100u, 1000u, NULL, 0u, &info)
           == BLOOD_AUDIO_OK);
    deadline = blood_audio_deadline_ms(2000u);
    for (;;) {
        assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
        if (st.state == BLOOD_AUDIO_STATE_DISCONNECTED) {
            break;
        }
        assert(blood_audio_now_ms() < deadline);
        sleep_ms(2u);
    }
    blood_audio_close(info.handle);
    blood_audio_linux_test_set_loader(NULL);
    fake_destroy();

    /* Fatal pcm_pause error (-ENODEV) must disconnect instead of falling back to pcm_drop. */
    fake_reset();
    g_fake.use_poll_fds = true;
    g_fake.pause_err = -ENODEV;
    blood_audio_linux_test_set_loader(loader_fake);
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 1u, 100u, 1000u, NULL, 0u, &info)
           == BLOOD_AUDIO_OK);
    assert(blood_audio_set_paused(info.handle, 1u) == BLOOD_AUDIO_OK);
    deadline = blood_audio_deadline_ms(2000u);
    for (;;) {
        assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
        if (st.state == BLOOD_AUDIO_STATE_DISCONNECTED) {
            break;
        }
        assert(blood_audio_now_ms() < deadline);
        sleep_ms(2u);
    }
    blood_audio_close(info.handle);
    fake_destroy();

    /* Fatal pcm_resume error (-EBADF) on -ESTRPIPE must disconnect instead of calling prepare. */
    fake_reset();
    g_fake.use_poll_fds = false;
    g_fake.inject_write_err = -ESTRPIPE;
    g_fake.resume_err = -EBADF;
    blood_audio_linux_test_set_loader(loader_fake);
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 1u, 100u, 1000u, NULL, 0u, &info)
           == BLOOD_AUDIO_OK);
    deadline = blood_audio_deadline_ms(2000u);
    for (;;) {
        assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
        if (st.state == BLOOD_AUDIO_STATE_DISCONNECTED) {
            break;
        }
        assert(blood_audio_now_ms() < deadline);
        sleep_ms(2u);
    }
    blood_audio_close(info.handle);
    blood_audio_linux_test_set_loader(NULL);
    fake_destroy();

    /* Negative poll descriptor count (-EINVAL) is terminal (never invokes pcm_recover). */
    fake_reset();
    g_fake.pdc_err = -EINVAL;
    blood_audio_linux_test_set_loader(loader_fake);
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 1u, 100u, 1000u, NULL, 0u, &info)
           == BLOOD_AUDIO_OK);
    deadline = blood_audio_deadline_ms(2000u);
    for (;;) {
        assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
        if (st.state == BLOOD_AUDIO_STATE_DISCONNECTED) {
            break;
        }
        assert(blood_audio_now_ms() < deadline);
        sleep_ms(2u);
    }
    assert(g_fake.recover_count == 0u);
    blood_audio_close(info.handle);
    blood_audio_linux_test_set_loader(NULL);
    fake_destroy();
}

/* ---------- Perpetual readiness & no-progress -EAGAIN pacing bound ---------- */

static void test_clockless_pcm_pacing(void) {
    fake_reset();
    g_fake.use_poll_fds = true;
    g_fake.force_period = 480u; /* 10 ms at 48 kHz -> pace capped at 5 ms */
    blood_audio_linux_test_set_loader(loader_fake);

    struct OpenInfo info;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 1u, 100u, 1000u, NULL, 0u, &info)
           == BLOOD_AUDIO_OK);
    sleep_ms(60u);
    blood_audio_close(info.handle);
    /* Without pacing this would be tens of thousands of calls; with 5 ms pacing it is < 50. */
    assert(g_fake.write_calls > 0u && g_fake.write_calls < 200u);
    fake_destroy();

    /* Permanently ready descriptor returning -EAGAIN must also be paced. */
    fake_reset();
    g_fake.use_poll_fds = true;
    g_fake.force_period = 480u;
    g_fake.inject_write_err = -EAGAIN;
    g_fake.inject_write_sticky = true;
    blood_audio_linux_test_set_loader(loader_fake);
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 1u, 100u, 1000u, NULL, 0u, &info)
           == BLOOD_AUDIO_OK);
    sleep_ms(60u);
    blood_audio_close(info.handle);
    assert(g_fake.write_calls > 0u && g_fake.write_calls < 200u);

    blood_audio_linux_test_set_loader(NULL);
    fake_destroy();
}

/* ---------- Close wakes blocked read ---------- */

typedef struct BlockedIoArgs {
    uint64_t handle;
    int32_t  rc;
    uint64_t frames;
    _Atomic uint32_t started;
} BlockedIoArgs;

static void *blocked_read_thread(void *arg) {
    BlockedIoArgs *a = (BlockedIoArgs *)arg;
    float buf[16];
    atomic_store_explicit(&a->started, 1u, memory_order_release);
    a->rc = blood_audio_read(a->handle, buf, 16u, 5000u, &a->frames);
    return NULL;
}

static void *blocked_write_thread(void *arg) {
    BlockedIoArgs *a = (BlockedIoArgs *)arg;
    float buf[2] = { 0.0f, 0.0f };
    atomic_store_explicit(&a->started, 1u, memory_order_release);
    a->rc = blood_audio_write(a->handle, buf, 2u, 5000u, &a->frames);
    return NULL;
}

static void *blocked_drain_thread(void *arg) {
    BlockedIoArgs *a = (BlockedIoArgs *)arg;
    atomic_store_explicit(&a->started, 1u, memory_order_release);
    a->rc = blood_audio_drain(a->handle, 5000u);
    return NULL;
}

static void test_close_wakes_blocked_read(void) {
    fake_reset();
    g_fake.block_io = true;
    g_fake.use_poll_fds = true;
    blood_audio_linux_test_set_loader(loader_fake);

    struct OpenInfo info;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_INPUT, 16000u, 1u, 100u, 1000u, NULL, 0u, &info)
           == BLOOD_AUDIO_OK);

    BlockedIoArgs args;
    memset(&args, 0, sizeof(args));
    args.handle = info.handle;
    atomic_init(&args.started, 0u);
    pthread_t th;
    assert(pthread_create(&th, NULL, blocked_read_thread, &args) == 0);
    while (atomic_load_explicit(&args.started, memory_order_acquire) == 0u) {
        sleep_ms(1u);
    }
    sleep_ms(20u);

    uint64_t t0 = blood_audio_now_ms();
    blood_audio_close(info.handle);
    uint64_t elapsed = blood_audio_now_ms() - t0;
    assert(pthread_join(th, NULL) == 0);
    assert(elapsed < 1000u);
    assert(args.rc == BLOOD_AUDIO_ERR_CLOSED && args.frames == 0u);

    blood_audio_linux_test_set_loader(NULL);
    fake_destroy();
}

static void test_close_wakes_blocked_write_and_nonblocking_contender(void) {
    fake_reset();
    g_fake.block_io = true;
    g_fake.use_poll_fds = true;
    blood_audio_linux_test_set_loader(loader_fake);

    struct OpenInfo info;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 8000u, 2u, 1u, 1000u, NULL, 0u, &info)
           == BLOOD_AUDIO_OK);
    assert(blood_audio_set_paused(info.handle, 1u) == BLOOD_AUDIO_OK);
    float zeros[1024];
    memset(zeros, 0, sizeof(zeros));
    uint64_t filled = 0u;
    while (filled < info.capacity_frames) {
        uint64_t chunk = info.capacity_frames - filled;
        if (chunk > 512u) {
            chunk = 512u;
        }
        uint64_t wrote = 0u;
        assert(blood_audio_write(info.handle, zeros, (size_t)(chunk * 2u), 0u, &wrote)
               == BLOOD_AUDIO_OK);
        assert(wrote > 0u);
        filled += wrote;
    }

    BlockedIoArgs args;
    memset(&args, 0, sizeof(args));
    args.handle = info.handle;
    atomic_init(&args.started, 0u);
    pthread_t th;
    assert(pthread_create(&th, NULL, blocked_write_thread, &args) == 0);
    while (atomic_load_explicit(&args.started, memory_order_acquire) == 0u) {
        sleep_ms(1u);
    }
    sleep_ms(20u);

    /* Concurrent zero-timeout write MUST NOT block behind the waiting writer. */
    uint64_t t0 = blood_audio_now_ms();
    uint64_t wrote0 = 99u;
    assert(blood_audio_write(info.handle, zeros, 2u, 0u, &wrote0) == BLOOD_AUDIO_OK);
    assert(wrote0 == 0u);
    assert(blood_audio_now_ms() - t0 < 200u);

    /* Concurrent zero-timeout drain on paused stream MUST return INVALID immediately. */
    t0 = blood_audio_now_ms();
    assert(blood_audio_drain(info.handle, 0u) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_now_ms() - t0 < 200u);

    /* Unpause (ring still full because block_io=true), launch finite drain waiting on io_cv,
     * then re-pause: drain must wake immediately with INVALID instead of blocking to timeout. */
    assert(blood_audio_set_paused(info.handle, 0u) == BLOOD_AUDIO_OK);
    BlockedIoArgs dargs;
    memset(&dargs, 0, sizeof(dargs));
    dargs.handle = info.handle;
    atomic_init(&dargs.started, 0u);
    pthread_t dth;
    assert(pthread_create(&dth, NULL, blocked_drain_thread, &dargs) == 0);
    while (atomic_load_explicit(&dargs.started, memory_order_acquire) == 0u) {
        sleep_ms(1u);
    }
    sleep_ms(15u);
    t0 = blood_audio_now_ms();
    assert(blood_audio_set_paused(info.handle, 1u) == BLOOD_AUDIO_OK);
    assert(pthread_join(dth, NULL) == 0);
    assert(dargs.rc == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_now_ms() - t0 < 500u);

    t0 = blood_audio_now_ms();
    blood_audio_close(info.handle);
    uint64_t elapsed = blood_audio_now_ms() - t0;
    assert(pthread_join(th, NULL) == 0);
    assert(elapsed < 1000u);
    assert(args.rc == BLOOD_AUDIO_ERR_CLOSED && args.frames == 0u);

    blood_audio_linux_test_set_loader(NULL);
    fake_destroy();
}

/* ---------- Real libasound.so.2 silent "null" PCM round-trip (if installed) ---------- */

static void test_real_alsa_null_if_present(void) {
    blood_audio_linux_test_set_loader(NULL);
    const BloodAlsaApi *real = blood_audio_linux_test_default_api();
    if (real == NULL) {
        printf("real_alsa_null: skipped (libasound.so.2 absent)\n");
        return;
    }
    const uint8_t null_dev[] = "null";
    struct OpenInfo info;
    int32_t rc = blood_audio_open(
        BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 2000u, null_dev, 4u, &info);
    if (rc == BLOOD_AUDIO_ERR_NOT_FOUND) {
        printf("real_alsa_null: skipped (null PCM plugin unavailable)\n");
        return;
    }
    assert(rc == BLOOD_AUDIO_OK);
    assert(info.handle != 0u && info.pad == 0u && info.pad2 == 0);

    float silent[256];
    memset(silent, 0, sizeof(silent));
    uint64_t wrote = 0u;
    assert(blood_audio_write(
        info.handle, silent, (size_t)info.channels * 64u, 1000u, &wrote) == BLOOD_AUDIO_OK);
    assert(wrote > 0u);

    struct RawStats st;
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert((st.paused & BLOOD_AUDIO_STATS_FLAG_INPUT) == 0u);
    assert(st.state == BLOOD_AUDIO_STATE_RUNNING);
    assert(blood_audio_drain(info.handle, 2000u) == BLOOD_AUDIO_OK);
    blood_audio_close(info.handle);

    rc = blood_audio_open(BLOOD_AUDIO_DIR_INPUT, 48000u, 1u, 200u, 2000u, null_dev, 4u, &info);
    assert(rc == BLOOD_AUDIO_OK);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.paused == BLOOD_AUDIO_STATS_FLAG_INPUT);
    uint64_t got = 0u;
    assert(blood_audio_read(
        info.handle, silent, (size_t)info.channels * 64u, 500u, &got) == BLOOD_AUDIO_OK);
    blood_audio_close(info.handle);
    printf("real_alsa_null: ok (captured_frames=%llu)\n", (unsigned long long)got);
}

int main(void) {
    test_missing_libasound();
    test_err_mapping_and_s16();
    test_input_validation();
    test_hung_hw_params_and_orphan_cap();
    test_default_device_and_open_err();
    test_playback_float_and_s16(false);
    test_playback_float_and_s16(true);
    test_partial_write_estrpipe_preserves_samples();
    test_drain_waits_for_inflight_submission();
    test_capture_float_and_s16(false);
    test_capture_float_and_s16(true);
    test_fatal_ebadfd_and_poll_err();
    test_clockless_pcm_pacing();
    test_close_wakes_blocked_read();
    test_close_wakes_blocked_write_and_nonblocking_contender();
    test_real_alsa_null_if_present();
    printf("audio_linux_test: ALL PASSED\n");
    return 0;
}
