/* Windows shared-mode event-driven WASAPI backend for `audio.io.native`
 * (`pkg/audio/io/native/win/audio_win.c`).
 *
 * Design and invariants:
 * - Exports ONLY the 7 `blood_audio_*` C11 ABI symbols in production builds (everything else is
 *   `static`). When `BLOOD_AUDIO_TEST_HOOKS` is defined, additional `blood_audio_win_test_*`
 *   hooks expose the WASAPI PAL boundary so the full state machine compiles and runs under host
 *   C11 compilers and sanitizers (ASan/UBSan/LSan, TSan) without opening real audio hardware.
 * - ALL COM and WASAPI calls (`CoInitializeEx`, `CoCreateInstance`, endpoint queries, `Activate`,
 *   `GetMixFormat`, `CoTaskMemFree`, `Initialize`, `SetEventHandle`, `GetService`, `Start`,
 *   `Stop`, `GetBuffer`, `ReleaseBuffer`, `Release`, `CoUninitialize`) execute exclusively on
 *   each stream's dedicated worker thread (`_beginthreadex` with `COINIT_MULTITHREADED`). The
 *   caller's thread (which may be an STA UI thread) never invokes COM. `CoUninitialize` is called
 *   at worker exit only after every COM interface is released, and only when `CoInitializeEx`
 *   returned `S_OK` or `S_FALSE` (never on `RPC_E_CHANGED_MODE`).
 * - Bounded `open_timeout_ms`: the worker performs COM init, endpoint lookup, negotiation,
 *   silence pre-fill (playback), and `Start` while `blood_audio_open` waits on a monotonic
 *   condition variable up to `open_timeout_ms`. Timed-out opens (and timed-out post-`table_alloc`
 *   aborts) detach via `CloseHandle` — never `TerminateThread` — leaving cleanup, `Stop`, COM
 *   release, `CoUninitialize`, and permit release to the worker. An atomic pre-spawn permit cap
 *   (`BLOOD_AUDIO_MAX_ORPHANS` = 8) bounds concurrent in-flight plus orphaned opens.
 * - Shared-mode format support: `WAVE_FORMAT_IEEE_FLOAT` (32-bit), `WAVE_FORMAT_PCM` (16-bit),
 *   and `WAVE_FORMAT_EXTENSIBLE` (`cbSize >= 22`, IEEE float32 or PCM16, and
 *   `wValidBitsPerSample == 0 || wValidBitsPerSample == wBitsPerSample`) with verified
 *   `nBlockAlign == nChannels * (wBitsPerSample / 8)`. Reports the device's actual negotiated
 *   sample rate and channel count without silent resampling. S16 uses symmetric 32768 scaling
 *   with saturation and maps `NaN`/`+/-Inf` to `0`.
 * - Capture mitigations:
 *   1. Stale WASAPI events: every wake drains `while (GetNextPacketSize(&n) == S_OK && n > 0)`
 *      until `0` (with a bounded per-wake packet cap, `AUDCLNT_S_BUFFER_EMPTY` / zero-frame
 *      exit, and monotonic no-progress retry pacing). Empty wakes simply re-wait.
 *   2. Initial silent packets: when `AUDCLNT_BUFFERFLAGS_SILENT` is set, the driver buffer
 *      pointer is never read (even if non-NULL); `num_frames` of zero float32 frames are pushed
 *      into the capture ring (still tracking drop-newest overflow counts) and `ReleaseBuffer` is
 *      always called before continuing.
 *   3. `AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY` increments `xruns` without disconnecting.
 * - `blood_audio_drain` pairs `inflight_app_frames` (`BLOOD_AUDIO_INFLIGHT_READING` sentinel +
 *   `seq_cst` fence before ring dequeue, holding `total_got` until `ReleaseBuffer` succeeds) with
 *   ring occupancy (submission-only semantics, matching `audio_linux.c` and `audio_macos.m`: a
 *   failed `ReleaseBuffer` leaves `inflight_app_frames` non-zero and marks `DISCONNECTED` so
 *   `drain` never reports `OK` when WASAPI rejects the final submission). `blood_audio_set_paused`
 *   synchronizes with ring dequeue via a pure leaf `pause_mu` so newly written frames are never
 *   dequeued after pause returns, while `IAudioClient_Stop`/`Start` run asynchronously on the
 *   worker thread so a stalled driver cannot hang `set_paused` (which has no `timeout_ms`).
 * - `blood_audio_stats` returns `BLOOD_AUDIO_OK` with `state == BLOOD_AUDIO_STATE_DISCONNECTED`
 *   on live disconnected streams (never touching COM) and encodes direction/paused flags via
 *   `BLOOD_AUDIO_STATS_FLAG_{PAUSED,INPUT}` (`0x1` / `0x2`).
 * - Finite `timeout_ms` waits clamp individual OS wait chunks to `0x7FFFFFFEu` ms so finite
 *   values near `UINT32_MAX` are never mistaken for Win32 `INFINITE` (`0xFFFFFFFFu`).
 * - All 8 COM/WASAPI GUIDs are stored inline as `static const` structs to avoid `<initguid.h>`
 *   global-definition side effects and linker mismatches across MSVC/LLVM/MinGW toolchains.
 */
#if !defined(_WIN32) && !defined(BLOOD_AUDIO_TEST_HOOKS)
#error "pkg/audio/io/native/win/audio_win.c requires Windows (_WIN32) or BLOOD_AUDIO_TEST_HOOKS"
#endif

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include <windows.h>
#include <malloc.h>
#include <process.h>
#if !defined(BLOOD_AUDIO_TEST_HOOKS)
#include <objbase.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#endif
#elif defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#include <errno.h>
#include <pthread.h>
#include <time.h>
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <errno.h>
#include <pthread.h>
#include <time.h>
#endif

#include "audio_host_abi.h"
#include "audio_ring.h"
#include "audio_signal.h"
#include "audio_table.h"

#include <limits.h>
#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Portable mirror of Win32/COM/WASAPI numeric constants (verified via `_Static_assert` against
 * Windows SDK headers when compiling for `_WIN32` without `BLOOD_AUDIO_TEST_HOOKS`). */
#define BLOOD_HR_S_OK                                   0x00000000u
#define BLOOD_HR_S_FALSE                                0x00000001u
#define BLOOD_HR_AUDCLNT_S_BUFFER_EMPTY                 0x08890001u

#define BLOOD_HR_E_NOINTERFACE                          0x80004002u
#define BLOOD_HR_E_POINTER                              0x80004003u
#define BLOOD_HR_E_FAIL                                 0x80004005u
#define BLOOD_HR_RPC_E_CHANGED_MODE                     0x80010106u
#define BLOOD_HR_REGDB_E_CLASSNOTREG                    0x80040154u
#define BLOOD_HR_CO_E_NOTINITIALIZED                    0x800401F0u
#define BLOOD_HR_E_ACCESSDENIED                         0x80070005u
#define BLOOD_HR_E_OUTOFMEMORY                          0x8007000Eu
#define BLOOD_HR_E_INVALIDARG                           0x80070057u
#define BLOOD_HR_E_NOT_FOUND                            0x80070490u

#define BLOOD_HR_AUDCLNT_E_WRONG_ENDPOINT_TYPE          0x88890003u
#define BLOOD_HR_AUDCLNT_E_DEVICE_INVALIDATED           0x88890004u
#define BLOOD_HR_AUDCLNT_E_BUFFER_TOO_LARGE             0x88890006u
#define BLOOD_HR_AUDCLNT_E_UNSUPPORTED_FORMAT           0x88890008u
#define BLOOD_HR_AUDCLNT_E_DEVICE_IN_USE                0x8889000Au
#define BLOOD_HR_AUDCLNT_E_BUFFER_OPERATION_PENDING     0x8889000Bu
#define BLOOD_HR_AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED   0x8889000Eu
#define BLOOD_HR_AUDCLNT_E_ENDPOINT_CREATE_FAILED       0x8889000Fu
#define BLOOD_HR_AUDCLNT_E_SERVICE_NOT_RUNNING          0x88890010u
#define BLOOD_HR_AUDCLNT_E_EXCLUSIVE_MODE_ONLY          0x88890012u
#define BLOOD_HR_AUDCLNT_E_ENDPOINT_OFFLOAD_NOT_CAPABLE 0x88890022u
#define BLOOD_HR_AUDCLNT_E_RESOURCES_INVALIDATED        0x88890026u

#define BLOOD_HR_FROM_U32(u) ((int32_t)(u))
#define BLOOD_HR_SUCCEEDED(hr) ((int32_t)(hr) >= 0)

#define BLOOD_AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY 0x1u
#define BLOOD_AUDCLNT_BUFFERFLAGS_SILENT             0x2u
#define BLOOD_AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR    0x4u

#define BLOOD_WAVE_FORMAT_PCM        0x0001u
#define BLOOD_WAVE_FORMAT_IEEE_FLOAT 0x0003u
#define BLOOD_WAVE_FORMAT_EXTENSIBLE 0xFFFEu

#define BLOOD_WASAPI_FLOW_RENDER  0u
#define BLOOD_WASAPI_FLOW_CAPTURE 1u
#define BLOOD_WASAPI_FLOW_ALL     2u

/* Backend limits & defaults (matching `pkg/audio/io/io.blood` and `audio_linux.c`). */
#define BLOOD_AUDIO_DEFAULT_OUT_BUF_MS     100u
#define BLOOD_AUDIO_DEFAULT_IN_BUF_MS      2000u
#define BLOOD_AUDIO_DEFAULT_OPEN_MS        5000u
#define BLOOD_AUDIO_MAX_ORPHANS            8u
#define BLOOD_AUDIO_SCRATCH_FRAMES         4096u
#define BLOOD_AUDIO_MAX_HW_BUFFER_FRAMES   4194304u /* 4M frames; prevents byte-size overflow/OOM */
#define BLOOD_AUDIO_MIN_PERIOD_FRAMES      64u
#define BLOOD_AUDIO_MAX_PERIOD_FRAMES      65536u
#define BLOOD_AUDIO_MAX_BUFFER_100NS       ((int64_t)10000000) /* 1 s in 100-ns ticks */
#define BLOOD_AUDIO_WAIT_SAFETY_MS         250u
#define BLOOD_AUDIO_MAX_WAIT_CHUNK_MS      ((uint64_t)0x7FFFFFFEu)
#define BLOOD_AUDIO_MAX_PACKETS_PER_WAKE   64u
#define BLOOD_AUDIO_MAX_CONSEC_ERRORS      8u
#define BLOOD_AUDIO_FAST_STREAK_LIMIT      16u
#define BLOOD_AUDIO_MAX_PACE_MS            5u
#define BLOOD_AUDIO_PACE_WINDOW_NS         ((uint64_t)10000000u) /* 10 ms */
#define BLOOD_AUDIO_PACE_BLOCK_NS          ((uint64_t)1000000u)  /* 1 ms real wait resets batch */
#define BLOOD_AUDIO_INFLIGHT_READING       UINT32_MAX

_Static_assert(BLOOD_AUDIO_MAX_HW_BUFFER_FRAMES < BLOOD_AUDIO_INFLIGHT_READING,
               "inflight sentinel must be disjoint from hardware buffer frame counts");
_Static_assert((uint64_t)BLOOD_AUDIO_MAX_HW_BUFFER_FRAMES * (uint64_t)BLOOD_AUDIO_MAX_CHANNELS *
                   (uint64_t)sizeof(float) <= (uint64_t)SIZE_MAX,
               "max hardware buffer byte size fits in size_t");

typedef struct BloodAudioGuid {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t  data4[8];
} BloodAudioGuid;

/* Canonical Windows SDK GUIDs (mmdeviceapi.h, audioclient.h, ksmedia.h). */
static const BloodAudioGuid BLOOD_GUID_CLSID_MM_DEVICE_ENUMERATOR = {
    0xBCDE0395u, 0xE52Fu, 0x467Cu, { 0x8Eu, 0x3Du, 0xC4u, 0x57u, 0x92u, 0x91u, 0x69u, 0x2Eu }
};
static const BloodAudioGuid BLOOD_GUID_IID_IMM_DEVICE_ENUMERATOR = {
    0xA95664D2u, 0x9614u, 0x4F35u, { 0xA7u, 0x46u, 0xDEu, 0x8Du, 0xB6u, 0x36u, 0x17u, 0xE6u }
};
static const BloodAudioGuid BLOOD_GUID_IID_IMM_ENDPOINT = {
    0x1BE09788u, 0x6894u, 0x4089u, { 0x85u, 0x86u, 0x9Au, 0x2Au, 0x6Cu, 0x26u, 0x5Au, 0xC5u }
};
static const BloodAudioGuid BLOOD_GUID_IID_IAUDIO_CLIENT = {
    0x1CB9AD4Cu, 0xDBFAu, 0x4C32u, { 0xB1u, 0x78u, 0xC2u, 0xF5u, 0x68u, 0xA7u, 0x03u, 0xB2u }
};
static const BloodAudioGuid BLOOD_GUID_IID_IAUDIO_RENDER_CLIENT = {
    0xF294ACFCu, 0x3146u, 0x4483u, { 0xA7u, 0xBFu, 0xADu, 0xDCu, 0xA7u, 0xC2u, 0x60u, 0xE2u }
};
static const BloodAudioGuid BLOOD_GUID_IID_IAUDIO_CAPTURE_CLIENT = {
    0xC8ADBD64u, 0xE71Eu, 0x48A0u, { 0xA4u, 0xDEu, 0x18u, 0x5Cu, 0x39u, 0x5Cu, 0xD3u, 0x17u }
};
static const BloodAudioGuid BLOOD_GUID_SUBTYPE_PCM = {
    0x00000001u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u }
};
static const BloodAudioGuid BLOOD_GUID_SUBTYPE_IEEE_FLOAT = {
    0x00000003u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u }
};

#define BLOOD_AUDIO_GUID_COUNT 8u

typedef struct BloodWasapiMixFormat {
    uint16_t       format_tag;
    uint16_t       channels;
    uint32_t       sample_rate;
    uint16_t       block_align;
    uint16_t       bits_per_sample;
    uint16_t       cb_size;
    uint16_t       valid_bits_per_sample;
    uint32_t       channel_mask;
    BloodAudioGuid subformat;
} BloodWasapiMixFormat;

typedef struct BloodWasapiParsedFormat {
    uint32_t sample_rate;
    uint16_t channels;
    bool     is_s16;
} BloodWasapiParsedFormat;

typedef enum BloodWasapiObjKind {
    BLOOD_WASAPI_OBJ_ENUMERATOR = 0,
    BLOOD_WASAPI_OBJ_DEVICE     = 1,
    BLOOD_WASAPI_OBJ_CLIENT     = 2,
    BLOOD_WASAPI_OBJ_RENDER     = 3,
    BLOOD_WASAPI_OBJ_CAPTURE    = 4
} BloodWasapiObjKind;

typedef struct BloodWasapiOps {
    int32_t (*com_init)(bool *out_need_uninit);
    void (*com_uninit)(void);
    void (*co_task_mem_free)(void *ptr);
    int32_t (*create_enumerator)(void **out_enumerator);
    int32_t (*get_default_endpoint)(void *enumerator, uint32_t dir, void **out_device);
    int32_t (*get_device)(void *enumerator, const char *utf8_id, size_t utf8_len, void **out_device);
    int32_t (*device_get_data_flow)(void *device, uint32_t *out_flow);
    int32_t (*device_activate_client)(void *device, void **out_client);
    void (*release)(void *obj, uint32_t kind);
    int32_t (*client_get_mix_format)(void *client, void **out_raw_fmt, BloodWasapiMixFormat *out_info);
    int32_t (*client_get_device_period)(void *client, int64_t *out_default_100ns);
    int32_t (*client_initialize)(void *client, int64_t buffer_100ns, const void *raw_fmt);
    int32_t (*client_set_event_handle)(void *client, void *audio_event);
    int32_t (*client_get_buffer_size)(void *client, uint32_t *out_frames);
    int32_t (*client_get_current_padding)(void *client, uint32_t *out_frames);
    int32_t (*client_get_service)(void *client, uint32_t dir, void **out_service);
    int32_t (*client_start)(void *client);
    int32_t (*client_stop)(void *client);
    int32_t (*render_get_buffer)(void *render, uint32_t frames, uint8_t **out_data);
    int32_t (*render_release_buffer)(void *render, uint32_t frames, uint32_t flags);
    int32_t (*capture_get_next_packet_size)(void *capture, uint32_t *out_frames);
    int32_t (*capture_get_buffer)(
        void *capture, uint8_t **out_data, uint32_t *out_frames, uint32_t *out_flags);
    int32_t (*capture_release_buffer)(void *capture, uint32_t frames);
} BloodWasapiOps;

/* =========================================================================
 * OS concurrency, clock, event-pair, thread, and aligned-allocation PAL
 * ========================================================================= */

typedef enum OsWaitResult {
    OS_WAIT_SIGNALED = 0,
    OS_WAIT_TIMEOUT  = 1,
    OS_WAIT_ERROR    = 2
} OsWaitResult;

typedef enum OsEventResult {
    OS_EV_STOP    = 0,
    OS_EV_AUDIO   = 1,
    OS_EV_TIMEOUT = 2,
    OS_EV_ERROR   = 3
} OsEventResult;

static uint32_t clamp_wait_chunk_ms(uint64_t rem_ms, bool *out_full_wait) {
    if (rem_ms == BLOOD_AUDIO_TIMEOUT_INFINITE) {
        if (out_full_wait != NULL) {
            *out_full_wait = true;
        }
        return UINT32_MAX;
    }
    if (rem_ms > BLOOD_AUDIO_MAX_WAIT_CHUNK_MS) {
        if (out_full_wait != NULL) {
            *out_full_wait = false;
        }
        return (uint32_t)BLOOD_AUDIO_MAX_WAIT_CHUNK_MS;
    }
    if (out_full_wait != NULL) {
        *out_full_wait = true;
    }
    return (uint32_t)rem_ms;
}

#if defined(_WIN32)

typedef SRWLOCK            OsMutex;
typedef CONDITION_VARIABLE OsCond;

typedef struct OsThread {
    HANDLE handle;
    DWORD  tid;
} OsThread;

typedef struct OsEventPair {
    HANDLE stop_ev;
    HANDLE audio_ev;
} OsEventPair;

typedef unsigned (__stdcall *OsThreadEntry)(void *);
#define OS_THREAD_RET unsigned __stdcall
#define OS_THREAD_RETURN_ZERO return 0u

static void *os_aligned_alloc64(size_t size) {
    return _aligned_malloc(size, 64u);
}

static void os_aligned_free64(void *ptr) {
    _aligned_free(ptr);
}

static bool os_mutex_init(OsMutex *m) {
    InitializeSRWLock(m);
    return true;
}

static void os_mutex_destroy(OsMutex *m) {
    (void)m;
}

static void os_mutex_lock(OsMutex *m) {
    AcquireSRWLockExclusive(m);
}

static bool os_mutex_trylock(OsMutex *m) {
    return TryAcquireSRWLockExclusive(m) != 0;
}

static void os_mutex_unlock(OsMutex *m) {
    ReleaseSRWLockExclusive(m);
}

static bool os_cond_init(OsCond *c) {
    InitializeConditionVariable(c);
    return true;
}

static void os_cond_destroy(OsCond *c) {
    (void)c;
}

static void os_cond_signal(OsCond *c) {
    WakeConditionVariable(c);
}

static void os_cond_broadcast(OsCond *c) {
    WakeAllConditionVariable(c);
}

static OsWaitResult os_cond_wait_until_ms(OsCond *c, OsMutex *m, uint64_t deadline_ms) {
    for (;;) {
        uint64_t rem_ms = BLOOD_AUDIO_TIMEOUT_INFINITE;
        if (deadline_ms != BLOOD_AUDIO_TIMEOUT_INFINITE) {
            uint64_t now = blood_audio_now_ms();
            if (now >= deadline_ms) {
                return OS_WAIT_TIMEOUT;
            }
            rem_ms = deadline_ms - now;
        }
        bool full_wait = true;
        uint32_t chunk = clamp_wait_chunk_ms(rem_ms, &full_wait);
        DWORD wait_ms = (rem_ms == BLOOD_AUDIO_TIMEOUT_INFINITE) ? INFINITE : (DWORD)chunk;
        if (SleepConditionVariableSRW(c, m, wait_ms, 0u)) {
            return OS_WAIT_SIGNALED;
        }
        DWORD err = GetLastError();
        if (err == ERROR_TIMEOUT) {
            if (!full_wait) {
                continue;
            }
            return (deadline_ms == BLOOD_AUDIO_TIMEOUT_INFINITE)
                ? OS_WAIT_ERROR
                : OS_WAIT_TIMEOUT;
        }
        return OS_WAIT_ERROR;
    }
}

static bool os_events_init(OsEventPair *p) {
    p->stop_ev = NULL;
    p->audio_ev = NULL;
    p->stop_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (p->stop_ev == NULL) {
        return false;
    }
    p->audio_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (p->audio_ev == NULL) {
        (void)CloseHandle(p->stop_ev);
        p->stop_ev = NULL;
        return false;
    }
    return true;
}

static void os_events_destroy(OsEventPair *p) {
    if (p->audio_ev != NULL) {
        (void)CloseHandle(p->audio_ev);
        p->audio_ev = NULL;
    }
    if (p->stop_ev != NULL) {
        (void)CloseHandle(p->stop_ev);
        p->stop_ev = NULL;
    }
}

static void *os_events_audio_handle(OsEventPair *p) {
    return (void *)p->audio_ev;
}

static bool os_events_signal_stop(OsEventPair *p) {
    if (p == NULL || p->stop_ev == NULL) {
        return false;
    }
    return SetEvent(p->stop_ev) != 0;
}

static OsEventResult os_events_wait(OsEventPair *p, bool include_audio, uint32_t timeout_ms) {
    if (p == NULL || p->stop_ev == NULL || (include_audio && p->audio_ev == NULL)) {
        return OS_EV_ERROR;
    }
    DWORD wait_ms = (timeout_ms == UINT32_MAX)
        ? (DWORD)BLOOD_AUDIO_MAX_WAIT_CHUNK_MS
        : (DWORD)timeout_ms;
    HANDLE handles[2];
    handles[0] = p->stop_ev;
    handles[1] = p->audio_ev;
    DWORD count = include_audio ? 2u : 1u;
    DWORD rc = WaitForMultipleObjects(count, handles, FALSE, wait_ms);
    if (rc == WAIT_OBJECT_0) {
        return OS_EV_STOP;
    }
    if (include_audio && rc == WAIT_OBJECT_0 + 1u) {
        return OS_EV_AUDIO;
    }
    if (rc == WAIT_TIMEOUT) {
        return OS_EV_TIMEOUT;
    }
    return OS_EV_ERROR;
}

static bool os_thread_start(OsThread *t, OsThreadEntry entry, void *arg) {
    t->handle = NULL;
    t->tid = 0u;
    unsigned tid = 0u;
    uintptr_t h = _beginthreadex(NULL, 0u, entry, arg, 0u, &tid);
    if (h == 0u || h == (uintptr_t)-1) {
        return false;
    }
    t->handle = (HANDLE)h;
    t->tid = (DWORD)tid;
    return true;
}

static void os_thread_detach(OsThread *t) {
    if (t->handle != NULL) {
        (void)CloseHandle(t->handle);
        t->handle = NULL;
    }
}

static bool os_thread_is_current(const OsThread *t) {
    if (t->handle == NULL || GetCurrentThreadId() != t->tid) {
        return false;
    }
    /* Guards against Windows reusing a numeric TID after a disconnected worker exited. */
    return WaitForSingleObject(t->handle, 0u) == WAIT_TIMEOUT;
}

static bool os_thread_join(OsThread *t) {
    if (t->handle == NULL) {
        return false;
    }
    DWORD rc = WaitForSingleObject(t->handle, INFINITE);
    if (rc != WAIT_OBJECT_0) {
        return false;
    }
    (void)CloseHandle(t->handle);
    t->handle = NULL;
    return true;
}

static bool os_thread_try_join(OsThread *t) {
    if (t->handle == NULL) {
        return false;
    }
    if (WaitForSingleObject(t->handle, 0u) != WAIT_OBJECT_0) {
        return false;
    }
    (void)CloseHandle(t->handle);
    t->handle = NULL;
    return true;
}

static bool os_thread_join_until_ms(OsThread *t, uint64_t deadline_ms) {
    if (t->handle == NULL) {
        return false;
    }
    for (;;) {
        DWORD wait_ms = 0u;
        bool full_wait = true;
        if (deadline_ms == BLOOD_AUDIO_TIMEOUT_INFINITE) {
            wait_ms = INFINITE;
        } else {
            uint64_t now = blood_audio_now_ms();
            if (now >= deadline_ms) {
                wait_ms = 0u;
            } else {
                wait_ms = (DWORD)clamp_wait_chunk_ms(deadline_ms - now, &full_wait);
            }
        }
        DWORD rc = WaitForSingleObject(t->handle, wait_ms);
        if (rc == WAIT_OBJECT_0) {
            (void)CloseHandle(t->handle);
            t->handle = NULL;
            return true;
        }
        if (rc == WAIT_TIMEOUT && !full_wait) {
            continue;
        }
        return false;
    }
}

static INIT_ONCE g_qpc_once = INIT_ONCE_STATIC_INIT;
static uint64_t  g_qpc_freq = 0u;

static BOOL CALLBACK qpc_init_once_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    LARGE_INTEGER freq;
    if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
        g_qpc_freq = (uint64_t)freq.QuadPart;
    }
    return TRUE;
}

static uint64_t os_now_ns(void) {
    (void)InitOnceExecuteOnce(&g_qpc_once, qpc_init_once_cb, NULL, NULL);
    LARGE_INTEGER ctr;
    if (g_qpc_freq == 0u || !QueryPerformanceCounter(&ctr) || ctr.QuadPart <= 0) {
        uint64_t ms = (uint64_t)GetTickCount64();
        return (ms > UINT64_MAX / 1000000u) ? UINT64_MAX : (ms * 1000000u);
    }
    uint64_t ticks = (uint64_t)ctr.QuadPart;
    uint64_t sec = ticks / g_qpc_freq;
    uint64_t rem = ticks % g_qpc_freq;
    if (sec > UINT64_MAX / 1000000000u) {
        return UINT64_MAX;
    }
    uint64_t base = sec * 1000000000u;
    uint64_t frac = (rem <= UINT64_MAX / 1000000000u)
        ? ((rem * 1000000000u) / g_qpc_freq)
        : 0u;
    return (frac > UINT64_MAX - base) ? UINT64_MAX : (base + frac);
}

static INIT_ONCE       g_table_once = INIT_ONCE_STATIC_INIT;
static BloodAudioTable g_table;
static int32_t         g_table_init_rc = BLOOD_AUDIO_ERR_BACKEND;

static BOOL CALLBACK table_init_once_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    g_table_init_rc = blood_audio_table_init(&g_table);
    return TRUE;
}

static BloodAudioTable *table_get(int32_t *out_rc) {
    if (!InitOnceExecuteOnce(&g_table_once, table_init_once_cb, NULL, NULL)) {
        if (out_rc != NULL) {
            *out_rc = BLOOD_AUDIO_ERR_BACKEND;
        }
        return NULL;
    }
    if (out_rc != NULL) {
        *out_rc = g_table_init_rc;
    }
    return (g_table_init_rc == BLOOD_AUDIO_OK) ? &g_table : NULL;
}

#else /* POSIX PAL (used only when compiling with BLOOD_AUDIO_TEST_HOOKS) */

typedef pthread_mutex_t OsMutex;
typedef pthread_cond_t  OsCond;

typedef struct OsThread {
    pthread_t handle;
    bool      valid;
} OsThread;

typedef struct OsEventPair {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    bool            mu_init;
    bool            cv_init;
    bool            stop_set;
    bool            audio_set;
} OsEventPair;

typedef void *(*OsThreadEntry)(void *);
#define OS_THREAD_RET void *
#define OS_THREAD_RETURN_ZERO return NULL

static void *os_aligned_alloc64(size_t size) {
    void *raw = NULL;
    if (posix_memalign(&raw, 64u, size) != 0) {
        return NULL;
    }
    return raw;
}

static void os_aligned_free64(void *ptr) {
    free(ptr);
}

static bool os_mutex_init(OsMutex *m) {
    return pthread_mutex_init(m, NULL) == 0;
}

static void os_mutex_destroy(OsMutex *m) {
    (void)pthread_mutex_destroy(m);
}

static void os_mutex_lock(OsMutex *m) {
    (void)pthread_mutex_lock(m);
}

static bool os_mutex_trylock(OsMutex *m) {
    return pthread_mutex_trylock(m) == 0;
}

static void os_mutex_unlock(OsMutex *m) {
    (void)pthread_mutex_unlock(m);
}

static bool os_cond_init(OsCond *c) {
#if defined(__APPLE__)
    return pthread_cond_init(c, NULL) == 0;
#else
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr) != 0) {
        return false;
    }
    int crc = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    int irc = (crc == 0) ? pthread_cond_init(c, &attr) : crc;
    (void)pthread_condattr_destroy(&attr);
    return irc == 0;
#endif
}

static void os_cond_destroy(OsCond *c) {
    (void)pthread_cond_destroy(c);
}

static void os_cond_signal(OsCond *c) {
    (void)pthread_cond_signal(c);
}

static void os_cond_broadcast(OsCond *c) {
    (void)pthread_cond_broadcast(c);
}

#if !defined(__APPLE__)
static uintmax_t time_t_max_unsigned(void) {
    if (sizeof(time_t) >= sizeof(uintmax_t)) {
        return (~(uintmax_t)0u) >> 1;
    }
    return (((uintmax_t)1u) << (sizeof(time_t) * CHAR_BIT - 1u)) - 1u;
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
#endif

static OsWaitResult os_cond_wait_until_ms(OsCond *c, OsMutex *m, uint64_t deadline_ms) {
    for (;;) {
        if (deadline_ms == BLOOD_AUDIO_TIMEOUT_INFINITE) {
            int rc = pthread_cond_wait(c, m);
            if (rc == 0) {
                return OS_WAIT_SIGNALED;
            }
            if (rc == EINTR) {
                continue;
            }
            return OS_WAIT_ERROR;
        }
        uint64_t now = blood_audio_now_ms();
        if (now >= deadline_ms) {
            return OS_WAIT_TIMEOUT;
        }
        uint64_t rem_ms = deadline_ms - now;
        bool full_wait = true;
        uint32_t chunk = clamp_wait_chunk_ms(rem_ms, &full_wait);
        int rc;
#if defined(__APPLE__)
        struct timespec rel;
        rel.tv_sec = (time_t)(chunk / 1000u);
        rel.tv_nsec = (long)((chunk % 1000u) * 1000000u);
        rc = pthread_cond_timedwait_relative_np(c, m, &rel);
#else
        uint64_t step_deadline = (chunk > UINT64_MAX - now) ? UINT64_MAX : (now + (uint64_t)chunk);
        struct timespec ts;
        deadline_ms_to_timespec(step_deadline, &ts);
        rc = pthread_cond_timedwait(c, m, &ts);
#endif
        if (rc == 0) {
            return OS_WAIT_SIGNALED;
        }
        if (rc == EINTR) {
            continue;
        }
        if (rc == ETIMEDOUT) {
            if (!full_wait) {
                continue;
            }
            return OS_WAIT_TIMEOUT;
        }
        return OS_WAIT_ERROR;
    }
}

static bool os_events_init(OsEventPair *p) {
    memset(p, 0, sizeof(*p));
    if (!os_mutex_init(&p->mu)) {
        return false;
    }
    p->mu_init = true;
    if (!os_cond_init(&p->cv)) {
        os_mutex_destroy(&p->mu);
        p->mu_init = false;
        return false;
    }
    p->cv_init = true;
    return true;
}

static void os_events_destroy(OsEventPair *p) {
    if (p->cv_init) {
        os_cond_destroy(&p->cv);
        p->cv_init = false;
    }
    if (p->mu_init) {
        os_mutex_destroy(&p->mu);
        p->mu_init = false;
    }
}

static void *os_events_audio_handle(OsEventPair *p) {
    return (void *)p;
}

static bool os_events_signal_stop(OsEventPair *p) {
    if (p == NULL || !p->mu_init || !p->cv_init) {
        return false;
    }
    os_mutex_lock(&p->mu);
    p->stop_set = true;
    os_cond_signal(&p->cv);
    os_mutex_unlock(&p->mu);
    return true;
}

static OsEventResult os_events_wait(OsEventPair *p, bool include_audio, uint32_t timeout_ms) {
    if (p == NULL || !p->mu_init || !p->cv_init) {
        return OS_EV_ERROR;
    }
    uint32_t clamped = (timeout_ms == UINT32_MAX)
        ? (uint32_t)BLOOD_AUDIO_MAX_WAIT_CHUNK_MS
        : timeout_ms;
    uint64_t deadline_ms = (clamped == 0u) ? 0u : blood_audio_deadline_ms((uint64_t)clamped);
    OsEventResult res = OS_EV_TIMEOUT;
    os_mutex_lock(&p->mu);
    for (;;) {
        /* Matches WaitForMultipleObjects: lowest-index signaled event (stop) wins. */
        if (p->stop_set) {
            p->stop_set = false;
            res = OS_EV_STOP;
            break;
        }
        if (include_audio && p->audio_set) {
            p->audio_set = false;
            res = OS_EV_AUDIO;
            break;
        }
        if (clamped == 0u) {
            res = OS_EV_TIMEOUT;
            break;
        }
        OsWaitResult wr = os_cond_wait_until_ms(&p->cv, &p->mu, deadline_ms);
        if (wr == OS_WAIT_TIMEOUT) {
            if (p->stop_set) {
                p->stop_set = false;
                res = OS_EV_STOP;
            } else if (include_audio && p->audio_set) {
                p->audio_set = false;
                res = OS_EV_AUDIO;
            } else {
                res = OS_EV_TIMEOUT;
            }
            break;
        }
        if (wr == OS_WAIT_ERROR) {
            res = OS_EV_ERROR;
            break;
        }
    }
    os_mutex_unlock(&p->mu);
    return res;
}

static bool os_thread_start(OsThread *t, OsThreadEntry entry, void *arg) {
    t->valid = false;
    if (pthread_create(&t->handle, NULL, entry, arg) != 0) {
        return false;
    }
    t->valid = true;
    return true;
}

static void os_thread_detach(OsThread *t) {
    if (t->valid) {
        (void)pthread_detach(t->handle);
        t->valid = false;
    }
}

static bool os_thread_is_current(const OsThread *t) {
    return t->valid && pthread_equal(pthread_self(), t->handle) != 0;
}

static bool os_thread_join(OsThread *t) {
    if (!t->valid) {
        return false;
    }
    int rc = pthread_join(t->handle, NULL);
    if (rc != 0) {
        return false;
    }
    t->valid = false;
    return true;
}

static bool os_thread_try_join(OsThread *t) {
    (void)t;
    return false;
}

static bool os_thread_join_until_ms(OsThread *t, uint64_t deadline_ms) {
    (void)deadline_ms;
    /* Strict POSIX-2008 lacks pthread_timedjoin_np; this PAL is test-hook-only (never shipped on
     * Linux/macOS), and `com_uninit` has already completed before `open_done`/`abort_done`. */
    return os_thread_join(t);
}

static uint64_t os_now_ns(void) {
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

#endif /* _WIN32 */

/* =========================================================================
 * Real Windows COM / WASAPI PAL (compiled only on _WIN32 without test hooks)
 * ========================================================================= */

#if defined(_WIN32) && !defined(BLOOD_AUDIO_TEST_HOOKS)

#ifndef MB_ERR_INVALID_CHARS
#define MB_ERR_INVALID_CHARS 0x00000008u
#endif

_Static_assert(sizeof(HRESULT) == sizeof(int32_t), "HRESULT must be 32-bit");
_Static_assert(sizeof(DWORD) == sizeof(uint32_t), "DWORD must be 32-bit");
_Static_assert(sizeof(UINT32) == sizeof(uint32_t), "UINT32 must be 32-bit");
_Static_assert(sizeof(BYTE) == sizeof(uint8_t), "BYTE must be 8-bit");
_Static_assert(sizeof(REFERENCE_TIME) == sizeof(int64_t), "REFERENCE_TIME must be 64-bit");
_Static_assert(sizeof(wchar_t) == 2u, "Windows wchar_t must be 16-bit UTF-16");
_Static_assert(sizeof(GUID) == 16u, "GUID size");
_Static_assert(sizeof(WAVEFORMATEX) == 18u, "WAVEFORMATEX packed size");
_Static_assert(sizeof(WAVEFORMATEXTENSIBLE) == 40u, "WAVEFORMATEXTENSIBLE packed size");
_Static_assert((uint32_t)S_OK == BLOOD_HR_S_OK, "S_OK");
_Static_assert((uint32_t)S_FALSE == BLOOD_HR_S_FALSE, "S_FALSE");
_Static_assert((uint32_t)AUDCLNT_S_BUFFER_EMPTY == BLOOD_HR_AUDCLNT_S_BUFFER_EMPTY,
               "AUDCLNT_S_BUFFER_EMPTY");
_Static_assert((uint32_t)E_NOINTERFACE == BLOOD_HR_E_NOINTERFACE, "E_NOINTERFACE");
_Static_assert((uint32_t)E_POINTER == BLOOD_HR_E_POINTER, "E_POINTER");
_Static_assert((uint32_t)E_FAIL == BLOOD_HR_E_FAIL, "E_FAIL");
_Static_assert((uint32_t)RPC_E_CHANGED_MODE == BLOOD_HR_RPC_E_CHANGED_MODE, "RPC_E_CHANGED_MODE");
_Static_assert((uint32_t)REGDB_E_CLASSNOTREG == BLOOD_HR_REGDB_E_CLASSNOTREG,
               "REGDB_E_CLASSNOTREG");
_Static_assert((uint32_t)CO_E_NOTINITIALIZED == BLOOD_HR_CO_E_NOTINITIALIZED,
               "CO_E_NOTINITIALIZED");
_Static_assert((uint32_t)E_ACCESSDENIED == BLOOD_HR_E_ACCESSDENIED, "E_ACCESSDENIED");
_Static_assert((uint32_t)E_OUTOFMEMORY == BLOOD_HR_E_OUTOFMEMORY, "E_OUTOFMEMORY");
_Static_assert((uint32_t)E_INVALIDARG == BLOOD_HR_E_INVALIDARG, "E_INVALIDARG");
_Static_assert((0x80000000u | ((uint32_t)FACILITY_WIN32 << 16u) | (uint32_t)ERROR_NOT_FOUND) ==
                   BLOOD_HR_E_NOT_FOUND,
               "HRESULT_FROM_WIN32(ERROR_NOT_FOUND)");
_Static_assert((uint32_t)AUDCLNT_E_WRONG_ENDPOINT_TYPE == BLOOD_HR_AUDCLNT_E_WRONG_ENDPOINT_TYPE,
               "AUDCLNT_E_WRONG_ENDPOINT_TYPE");
_Static_assert((uint32_t)AUDCLNT_E_DEVICE_INVALIDATED == BLOOD_HR_AUDCLNT_E_DEVICE_INVALIDATED,
               "AUDCLNT_E_DEVICE_INVALIDATED");
_Static_assert((uint32_t)AUDCLNT_E_BUFFER_TOO_LARGE == BLOOD_HR_AUDCLNT_E_BUFFER_TOO_LARGE,
               "AUDCLNT_E_BUFFER_TOO_LARGE");
_Static_assert((uint32_t)AUDCLNT_E_UNSUPPORTED_FORMAT == BLOOD_HR_AUDCLNT_E_UNSUPPORTED_FORMAT,
               "AUDCLNT_E_UNSUPPORTED_FORMAT");
_Static_assert((uint32_t)AUDCLNT_E_DEVICE_IN_USE == BLOOD_HR_AUDCLNT_E_DEVICE_IN_USE,
               "AUDCLNT_E_DEVICE_IN_USE");
_Static_assert((uint32_t)AUDCLNT_E_BUFFER_OPERATION_PENDING ==
                   BLOOD_HR_AUDCLNT_E_BUFFER_OPERATION_PENDING,
               "AUDCLNT_E_BUFFER_OPERATION_PENDING");
_Static_assert((uint32_t)AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED ==
                   BLOOD_HR_AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED,
               "AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED");
_Static_assert((uint32_t)AUDCLNT_E_ENDPOINT_CREATE_FAILED ==
                   BLOOD_HR_AUDCLNT_E_ENDPOINT_CREATE_FAILED,
               "AUDCLNT_E_ENDPOINT_CREATE_FAILED");
_Static_assert((uint32_t)AUDCLNT_E_SERVICE_NOT_RUNNING == BLOOD_HR_AUDCLNT_E_SERVICE_NOT_RUNNING,
               "AUDCLNT_E_SERVICE_NOT_RUNNING");
_Static_assert((uint32_t)AUDCLNT_E_EXCLUSIVE_MODE_ONLY == BLOOD_HR_AUDCLNT_E_EXCLUSIVE_MODE_ONLY,
               "AUDCLNT_E_EXCLUSIVE_MODE_ONLY");
_Static_assert((uint32_t)AUDCLNT_E_ENDPOINT_OFFLOAD_NOT_CAPABLE ==
                   BLOOD_HR_AUDCLNT_E_ENDPOINT_OFFLOAD_NOT_CAPABLE,
               "AUDCLNT_E_ENDPOINT_OFFLOAD_NOT_CAPABLE");
_Static_assert((uint32_t)AUDCLNT_E_RESOURCES_INVALIDATED ==
                   BLOOD_HR_AUDCLNT_E_RESOURCES_INVALIDATED,
               "AUDCLNT_E_RESOURCES_INVALIDATED");
_Static_assert((uint32_t)AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY ==
                   BLOOD_AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY,
               "AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY");
_Static_assert((uint32_t)AUDCLNT_BUFFERFLAGS_SILENT == BLOOD_AUDCLNT_BUFFERFLAGS_SILENT,
               "AUDCLNT_BUFFERFLAGS_SILENT");
_Static_assert((uint32_t)AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR ==
                   BLOOD_AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR,
               "AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR");
_Static_assert(WAVE_FORMAT_PCM == BLOOD_WAVE_FORMAT_PCM, "WAVE_FORMAT_PCM");
_Static_assert(WAVE_FORMAT_IEEE_FLOAT == BLOOD_WAVE_FORMAT_IEEE_FLOAT, "WAVE_FORMAT_IEEE_FLOAT");
_Static_assert(WAVE_FORMAT_EXTENSIBLE == BLOOD_WAVE_FORMAT_EXTENSIBLE, "WAVE_FORMAT_EXTENSIBLE");
_Static_assert((uint32_t)eRender == BLOOD_WASAPI_FLOW_RENDER, "eRender");
_Static_assert((uint32_t)eCapture == BLOOD_WASAPI_FLOW_CAPTURE, "eCapture");
_Static_assert((uint32_t)eAll == BLOOD_WASAPI_FLOW_ALL, "eAll");

static GUID to_win_guid(const BloodAudioGuid *g) {
    GUID out;
    out.Data1 = (unsigned long)g->data1;
    out.Data2 = (unsigned short)g->data2;
    out.Data3 = (unsigned short)g->data3;
    memcpy(out.Data4, g->data4, 8u);
    return out;
}

static int32_t win_com_init(bool *out_need_uninit) {
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    *out_need_uninit = (hr == S_OK || hr == S_FALSE);
    return (int32_t)hr;
}

static void win_com_uninit(void) {
    CoUninitialize();
}

static void win_co_task_mem_free(void *ptr) {
    CoTaskMemFree(ptr);
}

static int32_t win_create_enumerator(void **out_enumerator) {
    *out_enumerator = NULL;
    GUID clsid = to_win_guid(&BLOOD_GUID_CLSID_MM_DEVICE_ENUMERATOR);
    GUID iid = to_win_guid(&BLOOD_GUID_IID_IMM_DEVICE_ENUMERATOR);
    void *obj = NULL;
    HRESULT hr = CoCreateInstance(&clsid, NULL, CLSCTX_INPROC_SERVER, &iid, &obj);
    if (FAILED(hr) || obj == NULL) {
        return FAILED(hr) ? (int32_t)hr : BLOOD_HR_FROM_U32(BLOOD_HR_E_FAIL);
    }
    *out_enumerator = obj;
    return (int32_t)hr;
}

static int32_t win_get_default_endpoint(void *enumerator, uint32_t dir, void **out_device) {
    *out_device = NULL;
    EDataFlow flow = (dir == BLOOD_AUDIO_DIR_OUTPUT) ? eRender : eCapture;
    IMMDevice *dev = NULL;
    HRESULT hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(
        (IMMDeviceEnumerator *)enumerator, flow, eConsole, &dev);
    if (FAILED(hr) || dev == NULL) {
        return FAILED(hr) ? (int32_t)hr : BLOOD_HR_FROM_U32(BLOOD_HR_E_FAIL);
    }
    *out_device = dev;
    return (int32_t)hr;
}

static int32_t win_get_device(
    void *enumerator, const char *utf8_id, size_t utf8_len, void **out_device
) {
    *out_device = NULL;
    if (utf8_id == NULL || utf8_len == 0u || utf8_len > BLOOD_AUDIO_MAX_DEVICE_ID) {
        return BLOOD_HR_FROM_U32(BLOOD_HR_E_INVALIDARG);
    }
    /* Every valid UTF-8 sequence expands to at most 1 UTF-16 code unit per input byte. */
    wchar_t wbuf[BLOOD_AUDIO_MAX_DEVICE_ID + 1u];
    int wlen = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8_id, (int)utf8_len, wbuf,
        (int)BLOOD_AUDIO_MAX_DEVICE_ID);
    if (wlen <= 0 || wlen > (int)BLOOD_AUDIO_MAX_DEVICE_ID) {
        return BLOOD_HR_FROM_U32(BLOOD_HR_E_INVALIDARG);
    }
    wbuf[wlen] = L'\0';
    IMMDevice *dev = NULL;
    HRESULT hr = IMMDeviceEnumerator_GetDevice((IMMDeviceEnumerator *)enumerator, wbuf, &dev);
    if (FAILED(hr) || dev == NULL) {
        return FAILED(hr) ? (int32_t)hr : BLOOD_HR_FROM_U32(BLOOD_HR_E_FAIL);
    }
    *out_device = dev;
    return (int32_t)hr;
}

static int32_t win_device_get_data_flow(void *device, uint32_t *out_flow) {
    *out_flow = 0u;
    GUID iid = to_win_guid(&BLOOD_GUID_IID_IMM_ENDPOINT);
    void *obj = NULL;
    HRESULT hr = IMMDevice_QueryInterface((IMMDevice *)device, &iid, &obj);
    if (FAILED(hr) || obj == NULL) {
        return FAILED(hr) ? (int32_t)hr : BLOOD_HR_FROM_U32(BLOOD_HR_E_FAIL);
    }
    IMMEndpoint *ep = (IMMEndpoint *)obj;
    EDataFlow flow = eRender;
    hr = IMMEndpoint_GetDataFlow(ep, &flow);
    IMMEndpoint_Release(ep);
    if (FAILED(hr)) {
        return (int32_t)hr;
    }
    *out_flow = (uint32_t)flow;
    return (int32_t)hr;
}

static int32_t win_device_activate_client(void *device, void **out_client) {
    *out_client = NULL;
    GUID iid = to_win_guid(&BLOOD_GUID_IID_IAUDIO_CLIENT);
    void *obj = NULL;
    HRESULT hr = IMMDevice_Activate((IMMDevice *)device, &iid, CLSCTX_INPROC_SERVER, NULL, &obj);
    if (FAILED(hr) || obj == NULL) {
        return FAILED(hr) ? (int32_t)hr : BLOOD_HR_FROM_U32(BLOOD_HR_E_FAIL);
    }
    *out_client = obj;
    return (int32_t)hr;
}

static void win_release(void *obj, uint32_t kind) {
    if (obj == NULL) {
        return;
    }
    switch ((BloodWasapiObjKind)kind) {
        case BLOOD_WASAPI_OBJ_ENUMERATOR:
            IMMDeviceEnumerator_Release((IMMDeviceEnumerator *)obj);
            break;
        case BLOOD_WASAPI_OBJ_DEVICE:
            IMMDevice_Release((IMMDevice *)obj);
            break;
        case BLOOD_WASAPI_OBJ_CLIENT:
            IAudioClient_Release((IAudioClient *)obj);
            break;
        case BLOOD_WASAPI_OBJ_RENDER:
            IAudioRenderClient_Release((IAudioRenderClient *)obj);
            break;
        case BLOOD_WASAPI_OBJ_CAPTURE:
            IAudioCaptureClient_Release((IAudioCaptureClient *)obj);
            break;
        default:
            break;
    }
}

static int32_t win_client_get_mix_format(
    void *client, void **out_raw_fmt, BloodWasapiMixFormat *out_info
) {
    *out_raw_fmt = NULL;
    memset(out_info, 0, sizeof(*out_info));
    WAVEFORMATEX *wfx = NULL;
    HRESULT hr = IAudioClient_GetMixFormat((IAudioClient *)client, &wfx);
    if (FAILED(hr) || wfx == NULL) {
        return FAILED(hr) ? (int32_t)hr : BLOOD_HR_FROM_U32(BLOOD_HR_E_FAIL);
    }
    WAVEFORMATEX hdr;
    memcpy(&hdr, wfx, sizeof(hdr));
    out_info->format_tag = (uint16_t)hdr.wFormatTag;
    out_info->channels = (uint16_t)hdr.nChannels;
    out_info->sample_rate = (uint32_t)hdr.nSamplesPerSec;
    out_info->block_align = (uint16_t)hdr.nBlockAlign;
    out_info->bits_per_sample = (uint16_t)hdr.wBitsPerSample;
    out_info->cb_size = (uint16_t)hdr.cbSize;
    if (hdr.wFormatTag == WAVE_FORMAT_EXTENSIBLE && hdr.cbSize >= 22u) {
        WAVEFORMATEXTENSIBLE ext;
        memcpy(&ext, wfx, sizeof(ext));
        out_info->valid_bits_per_sample = (uint16_t)ext.Samples.wValidBitsPerSample;
        out_info->channel_mask = (uint32_t)ext.dwChannelMask;
        out_info->subformat.data1 = (uint32_t)ext.SubFormat.Data1;
        out_info->subformat.data2 = (uint16_t)ext.SubFormat.Data2;
        out_info->subformat.data3 = (uint16_t)ext.SubFormat.Data3;
        memcpy(out_info->subformat.data4, ext.SubFormat.Data4, 8u);
    }
    *out_raw_fmt = wfx;
    return (int32_t)hr;
}

static int32_t win_client_get_device_period(void *client, int64_t *out_default_100ns) {
    *out_default_100ns = 0;
    REFERENCE_TIME def_period = 0;
    HRESULT hr = IAudioClient_GetDevicePeriod((IAudioClient *)client, &def_period, NULL);
    if (SUCCEEDED(hr)) {
        *out_default_100ns = (int64_t)def_period;
    }
    return (int32_t)hr;
}

static int32_t win_client_initialize(void *client, int64_t buffer_100ns, const void *raw_fmt) {
    DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_NOPERSIST;
    HRESULT hr = IAudioClient_Initialize(
        (IAudioClient *)client,
        AUDCLNT_SHAREMODE_SHARED,
        flags,
        (REFERENCE_TIME)buffer_100ns,
        0,
        (const WAVEFORMATEX *)raw_fmt,
        NULL);
    return (int32_t)hr;
}

static int32_t win_client_set_event_handle(void *client, void *audio_event) {
    return (int32_t)IAudioClient_SetEventHandle((IAudioClient *)client, (HANDLE)audio_event);
}

static int32_t win_client_get_buffer_size(void *client, uint32_t *out_frames) {
    UINT32 n = 0u;
    HRESULT hr = IAudioClient_GetBufferSize((IAudioClient *)client, &n);
    *out_frames = (uint32_t)n;
    return (int32_t)hr;
}

static int32_t win_client_get_current_padding(void *client, uint32_t *out_frames) {
    UINT32 n = 0u;
    HRESULT hr = IAudioClient_GetCurrentPadding((IAudioClient *)client, &n);
    *out_frames = (uint32_t)n;
    return (int32_t)hr;
}

static int32_t win_client_get_service(void *client, uint32_t dir, void **out_service) {
    *out_service = NULL;
    GUID iid = (dir == BLOOD_AUDIO_DIR_OUTPUT)
        ? to_win_guid(&BLOOD_GUID_IID_IAUDIO_RENDER_CLIENT)
        : to_win_guid(&BLOOD_GUID_IID_IAUDIO_CAPTURE_CLIENT);
    void *svc = NULL;
    HRESULT hr = IAudioClient_GetService((IAudioClient *)client, &iid, &svc);
    if (FAILED(hr) || svc == NULL) {
        return FAILED(hr) ? (int32_t)hr : BLOOD_HR_FROM_U32(BLOOD_HR_E_FAIL);
    }
    *out_service = svc;
    return (int32_t)hr;
}

static int32_t win_client_start(void *client) {
    return (int32_t)IAudioClient_Start((IAudioClient *)client);
}

static int32_t win_client_stop(void *client) {
    return (int32_t)IAudioClient_Stop((IAudioClient *)client);
}

static int32_t win_render_get_buffer(void *render, uint32_t frames, uint8_t **out_data) {
    BYTE *data = NULL;
    HRESULT hr = IAudioRenderClient_GetBuffer((IAudioRenderClient *)render, (UINT32)frames, &data);
    *out_data = (uint8_t *)data;
    return (int32_t)hr;
}

static int32_t win_render_release_buffer(void *render, uint32_t frames, uint32_t flags) {
    return (int32_t)IAudioRenderClient_ReleaseBuffer(
        (IAudioRenderClient *)render, (UINT32)frames, (DWORD)flags);
}

static int32_t win_capture_get_next_packet_size(void *capture, uint32_t *out_frames) {
    UINT32 n = 0u;
    HRESULT hr = IAudioCaptureClient_GetNextPacketSize((IAudioCaptureClient *)capture, &n);
    *out_frames = (uint32_t)n;
    return (int32_t)hr;
}

static int32_t win_capture_get_buffer(
    void *capture, uint8_t **out_data, uint32_t *out_frames, uint32_t *out_flags
) {
    BYTE *data = NULL;
    UINT32 n = 0u;
    DWORD flags = 0u;
    HRESULT hr = IAudioCaptureClient_GetBuffer(
        (IAudioCaptureClient *)capture, &data, &n, &flags, NULL, NULL);
    *out_data = (uint8_t *)data;
    *out_frames = (uint32_t)n;
    *out_flags = (uint32_t)flags;
    return (int32_t)hr;
}

static int32_t win_capture_release_buffer(void *capture, uint32_t frames) {
    return (int32_t)IAudioCaptureClient_ReleaseBuffer(
        (IAudioCaptureClient *)capture, (UINT32)frames);
}

static const BloodWasapiOps g_real_wasapi_ops = {
    .com_init = win_com_init,
    .com_uninit = win_com_uninit,
    .co_task_mem_free = win_co_task_mem_free,
    .create_enumerator = win_create_enumerator,
    .get_default_endpoint = win_get_default_endpoint,
    .get_device = win_get_device,
    .device_get_data_flow = win_device_get_data_flow,
    .device_activate_client = win_device_activate_client,
    .release = win_release,
    .client_get_mix_format = win_client_get_mix_format,
    .client_get_device_period = win_client_get_device_period,
    .client_initialize = win_client_initialize,
    .client_set_event_handle = win_client_set_event_handle,
    .client_get_buffer_size = win_client_get_buffer_size,
    .client_get_current_padding = win_client_get_current_padding,
    .client_get_service = win_client_get_service,
    .client_start = win_client_start,
    .client_stop = win_client_stop,
    .render_get_buffer = win_render_get_buffer,
    .render_release_buffer = win_render_release_buffer,
    .capture_get_next_packet_size = win_capture_get_next_packet_size,
    .capture_get_buffer = win_capture_get_buffer,
    .capture_release_buffer = win_capture_release_buffer
};

#endif /* _WIN32 && !BLOOD_AUDIO_TEST_HOOKS */

/* =========================================================================
 * Open permit cap, validation, HRESULT mapping, format parsing, S16 codecs
 * ========================================================================= */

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

static bool ops_is_complete(const BloodWasapiOps *ops) {
    return ops != NULL &&
           ops->com_init != NULL &&
           ops->com_uninit != NULL &&
           ops->co_task_mem_free != NULL &&
           ops->create_enumerator != NULL &&
           ops->get_default_endpoint != NULL &&
           ops->get_device != NULL &&
           ops->device_get_data_flow != NULL &&
           ops->device_activate_client != NULL &&
           ops->release != NULL &&
           ops->client_get_mix_format != NULL &&
           ops->client_get_device_period != NULL &&
           ops->client_initialize != NULL &&
           ops->client_set_event_handle != NULL &&
           ops->client_get_buffer_size != NULL &&
           ops->client_get_current_padding != NULL &&
           ops->client_get_service != NULL &&
           ops->client_start != NULL &&
           ops->client_stop != NULL &&
           ops->render_get_buffer != NULL &&
           ops->render_release_buffer != NULL &&
           ops->capture_get_next_packet_size != NULL &&
           ops->capture_get_buffer != NULL &&
           ops->capture_release_buffer != NULL;
}

#ifdef BLOOD_AUDIO_TEST_HOOKS
#if defined(_WIN32)
static SRWLOCK g_test_ops_mu = SRWLOCK_INIT;
#else
static pthread_mutex_t g_test_ops_mu = PTHREAD_MUTEX_INITIALIZER;
#endif
static BloodWasapiOps g_test_ops;
static bool           g_test_ops_set = false;

void blood_audio_win_test_set_ops(const BloodWasapiOps *ops);
void blood_audio_win_test_signal_event(void *audio_event);
int32_t blood_audio_win_test_map_hresult(int32_t hr, bool is_default, bool in_get_device);
bool blood_audio_win_test_parse_mix_format(
    const BloodWasapiMixFormat *mf, BloodWasapiParsedFormat *out);
int16_t blood_audio_win_test_f32_to_s16(float x);
float blood_audio_win_test_s16_to_f32(int16_t x);
uint32_t blood_audio_win_test_orphan_count(void);
uint32_t blood_audio_win_test_permit_count(void);
uint32_t blood_audio_win_test_clamp_wait_ms(uint64_t rem_ms, bool *out_full_wait);
bool blood_audio_win_test_get_guid(uint32_t idx, BloodAudioGuid *out);

void blood_audio_win_test_set_ops(const BloodWasapiOps *ops) {
    os_mutex_lock(&g_test_ops_mu);
    if (ops != NULL) {
        g_test_ops = *ops;
        g_test_ops_set = true;
    } else {
        memset(&g_test_ops, 0, sizeof(g_test_ops));
        g_test_ops_set = false;
    }
    os_mutex_unlock(&g_test_ops_mu);
}

void blood_audio_win_test_signal_event(void *audio_event) {
    if (audio_event == NULL) {
        return;
    }
#if defined(_WIN32)
    (void)SetEvent((HANDLE)audio_event);
#else
    OsEventPair *p = (OsEventPair *)audio_event;
    os_mutex_lock(&p->mu);
    p->audio_set = true;
    os_cond_signal(&p->cv);
    os_mutex_unlock(&p->mu);
#endif
}

uint32_t blood_audio_win_test_orphan_count(void) {
    return atomic_load_explicit(&g_orphaned_opens, memory_order_acquire);
}

uint32_t blood_audio_win_test_permit_count(void) {
    return atomic_load_explicit(&g_open_permits, memory_order_acquire);
}

uint32_t blood_audio_win_test_clamp_wait_ms(uint64_t rem_ms, bool *out_full_wait) {
    return clamp_wait_chunk_ms(rem_ms, out_full_wait);
}

bool blood_audio_win_test_get_guid(uint32_t idx, BloodAudioGuid *out) {
    if (out == NULL) {
        return false;
    }
    static const BloodAudioGuid *const table[BLOOD_AUDIO_GUID_COUNT] = {
        &BLOOD_GUID_CLSID_MM_DEVICE_ENUMERATOR,
        &BLOOD_GUID_IID_IMM_DEVICE_ENUMERATOR,
        &BLOOD_GUID_IID_IMM_ENDPOINT,
        &BLOOD_GUID_IID_IAUDIO_CLIENT,
        &BLOOD_GUID_IID_IAUDIO_RENDER_CLIENT,
        &BLOOD_GUID_IID_IAUDIO_CAPTURE_CLIENT,
        &BLOOD_GUID_SUBTYPE_PCM,
        &BLOOD_GUID_SUBTYPE_IEEE_FLOAT
    };
    if (idx >= BLOOD_AUDIO_GUID_COUNT) {
        return false;
    }
    *out = *table[idx];
    return true;
}
#endif /* BLOOD_AUDIO_TEST_HOOKS */

static bool wasapi_get_ops(BloodWasapiOps *out) {
#ifdef BLOOD_AUDIO_TEST_HOOKS
    BloodWasapiOps copy;
    bool set = false;
    os_mutex_lock(&g_test_ops_mu);
    if (g_test_ops_set) {
        copy = g_test_ops;
        set = true;
    }
    os_mutex_unlock(&g_test_ops_mu);
    if (!set || !ops_is_complete(&copy)) {
        return false;
    }
    *out = copy;
    return true;
#else
    if (!ops_is_complete(&g_real_wasapi_ops)) {
        return false;
    }
    *out = g_real_wasapi_ops;
    return true;
#endif
}

static bool is_disconnect_hresult(int32_t hr) {
    uint32_t u = (uint32_t)hr;
    return u == BLOOD_HR_AUDCLNT_E_DEVICE_INVALIDATED ||
           u == BLOOD_HR_AUDCLNT_E_SERVICE_NOT_RUNNING ||
           u == BLOOD_HR_AUDCLNT_E_ENDPOINT_CREATE_FAILED ||
           u == BLOOD_HR_AUDCLNT_E_RESOURCES_INVALIDATED;
}

static int32_t blood_audio_map_hresult(int32_t hr, bool is_default, bool in_get_device) {
    if (BLOOD_HR_SUCCEEDED(hr)) {
        return BLOOD_AUDIO_OK;
    }
    switch ((uint32_t)hr) {
        case BLOOD_HR_E_ACCESSDENIED:
            return BLOOD_AUDIO_ERR_PERMISSION;
        case BLOOD_HR_E_NOT_FOUND:
            return is_default ? BLOOD_AUDIO_ERR_NO_DEVICE : BLOOD_AUDIO_ERR_NOT_FOUND;
        case BLOOD_HR_AUDCLNT_E_WRONG_ENDPOINT_TYPE:
            return BLOOD_AUDIO_ERR_NOT_FOUND;
        case BLOOD_HR_AUDCLNT_E_DEVICE_INVALIDATED:
        case BLOOD_HR_AUDCLNT_E_SERVICE_NOT_RUNNING:
        case BLOOD_HR_AUDCLNT_E_ENDPOINT_CREATE_FAILED:
        case BLOOD_HR_AUDCLNT_E_RESOURCES_INVALIDATED:
            return BLOOD_AUDIO_ERR_DISCONNECTED;
        case BLOOD_HR_AUDCLNT_E_DEVICE_IN_USE:
        case BLOOD_HR_AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED:
        case BLOOD_HR_AUDCLNT_E_EXCLUSIVE_MODE_ONLY:
            return BLOOD_AUDIO_ERR_BUSY;
        case BLOOD_HR_AUDCLNT_E_UNSUPPORTED_FORMAT:
        case BLOOD_HR_AUDCLNT_E_ENDPOINT_OFFLOAD_NOT_CAPABLE:
            return BLOOD_AUDIO_ERR_FORMAT;
        case BLOOD_HR_E_INVALIDARG:
            return in_get_device ? BLOOD_AUDIO_ERR_NOT_FOUND : BLOOD_AUDIO_ERR_INVALID;
        case BLOOD_HR_E_POINTER:
            return BLOOD_AUDIO_ERR_INVALID;
        case BLOOD_HR_REGDB_E_CLASSNOTREG:
            return BLOOD_AUDIO_ERR_UNSUPPORTED;
        case BLOOD_HR_E_OUTOFMEMORY:
        default:
            return BLOOD_AUDIO_ERR_BACKEND;
    }
}

static bool guid_eq(const BloodAudioGuid *a, const BloodAudioGuid *b) {
    return a->data1 == b->data1 && a->data2 == b->data2 && a->data3 == b->data3 &&
           memcmp(a->data4, b->data4, 8u) == 0;
}

static bool parse_mix_format(const BloodWasapiMixFormat *mf, BloodWasapiParsedFormat *out) {
    if (mf == NULL || out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (mf->sample_rate < BLOOD_AUDIO_MIN_RATE || mf->sample_rate > BLOOD_AUDIO_MAX_RATE) {
        return false;
    }
    if (mf->channels == 0u || mf->channels > BLOOD_AUDIO_MAX_CHANNELS) {
        return false;
    }
    bool is_s16 = false;
    if (mf->format_tag == BLOOD_WAVE_FORMAT_IEEE_FLOAT) {
        if (mf->bits_per_sample != 32u) {
            return false;
        }
        is_s16 = false;
    } else if (mf->format_tag == BLOOD_WAVE_FORMAT_PCM) {
        if (mf->bits_per_sample != 16u) {
            return false;
        }
        is_s16 = true;
    } else if (mf->format_tag == BLOOD_WAVE_FORMAT_EXTENSIBLE) {
        if (mf->cb_size < 22u) {
            return false;
        }
        if (guid_eq(&mf->subformat, &BLOOD_GUID_SUBTYPE_IEEE_FLOAT)) {
            if (mf->bits_per_sample != 32u) {
                return false;
            }
            is_s16 = false;
        } else if (guid_eq(&mf->subformat, &BLOOD_GUID_SUBTYPE_PCM)) {
            if (mf->bits_per_sample != 16u) {
                return false;
            }
            is_s16 = true;
        } else {
            return false;
        }
        if (mf->valid_bits_per_sample != 0u &&
            mf->valid_bits_per_sample != mf->bits_per_sample) {
            return false;
        }
    } else {
        return false;
    }
    uint32_t bytes_per_sample = (uint32_t)(mf->bits_per_sample / 8u);
    uint32_t expected_align = (uint32_t)mf->channels * bytes_per_sample;
    if ((uint32_t)mf->block_align != expected_align) {
        return false;
    }
    out->sample_rate = mf->sample_rate;
    out->channels = mf->channels;
    out->is_s16 = is_s16;
    return true;
}

/* RFC 3629 UTF-8 validation rejecting NUL bytes, overlongs, UTF-16 surrogates, and > U+10FFFF. */
static bool is_valid_utf8_no_nul(const uint8_t *ptr, size_t len) {
    size_t i = 0u;
    while (i < len) {
        uint8_t b0 = ptr[i];
        if (b0 == 0u) {
            return false;
        }
        if (b0 < 0x80u) {
            i += 1u;
        } else if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1u >= len) {
                return false;
            }
            if ((ptr[i + 1u] & 0xC0u) != 0x80u) {
                return false;
            }
            i += 2u;
        } else if (b0 == 0xE0u) {
            if (i + 2u >= len) {
                return false;
            }
            uint8_t b1 = ptr[i + 1u];
            uint8_t b2 = ptr[i + 2u];
            if (b1 < 0xA0u || b1 > 0xBFu || (b2 & 0xC0u) != 0x80u) {
                return false;
            }
            i += 3u;
        } else if ((b0 >= 0xE1u && b0 <= 0xECu) || (b0 >= 0xEEu && b0 <= 0xEFu)) {
            if (i + 2u >= len) {
                return false;
            }
            if ((ptr[i + 1u] & 0xC0u) != 0x80u || (ptr[i + 2u] & 0xC0u) != 0x80u) {
                return false;
            }
            i += 3u;
        } else if (b0 == 0xEDu) {
            if (i + 2u >= len) {
                return false;
            }
            uint8_t b1 = ptr[i + 1u];
            uint8_t b2 = ptr[i + 2u];
            if (b1 < 0x80u || b1 > 0x9Fu || (b2 & 0xC0u) != 0x80u) {
                return false;
            }
            i += 3u;
        } else if (b0 == 0xF0u) {
            if (i + 3u >= len) {
                return false;
            }
            uint8_t b1 = ptr[i + 1u];
            uint8_t b2 = ptr[i + 2u];
            uint8_t b3 = ptr[i + 3u];
            if (b1 < 0x90u || b1 > 0xBFu || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) {
                return false;
            }
            i += 4u;
        } else if (b0 >= 0xF1u && b0 <= 0xF3u) {
            if (i + 3u >= len) {
                return false;
            }
            if ((ptr[i + 1u] & 0xC0u) != 0x80u || (ptr[i + 2u] & 0xC0u) != 0x80u ||
                (ptr[i + 3u] & 0xC0u) != 0x80u) {
                return false;
            }
            i += 4u;
        } else if (b0 == 0xF4u) {
            if (i + 3u >= len) {
                return false;
            }
            uint8_t b1 = ptr[i + 1u];
            uint8_t b2 = ptr[i + 2u];
            uint8_t b3 = ptr[i + 3u];
            if (b1 < 0x80u || b1 > 0x8Fu || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) {
                return false;
            }
            i += 4u;
        } else {
            return false;
        }
    }
    return true;
}

/* Symmetric 32768 scaling with saturation to [-32768, 32767] (matching `audio_linux.c`). */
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
    int32_t v = (scaled >= 0.0f) ? (int32_t)(scaled + 0.5f) : (int32_t)(scaled - 0.5f);
    if (v > 32767) {
        return 32767;
    }
    if (v < -32768) {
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

#ifdef BLOOD_AUDIO_TEST_HOOKS
int32_t blood_audio_win_test_map_hresult(int32_t hr, bool is_default, bool in_get_device) {
    return blood_audio_map_hresult(hr, is_default, in_get_device);
}

bool blood_audio_win_test_parse_mix_format(
    const BloodWasapiMixFormat *mf, BloodWasapiParsedFormat *out
) {
    return parse_mix_format(mf, out);
}

int16_t blood_audio_win_test_f32_to_s16(float x) {
    return f32_to_s16(x);
}

float blood_audio_win_test_s16_to_f32(int16_t x) {
    return s16_to_f32(x);
}
#endif /* BLOOD_AUDIO_TEST_HOOKS */

/* =========================================================================
 * Stream state, serialization, pacing, and worker loops
 * ========================================================================= */

/* Contains 64-byte aligned `BloodAudioRing` and `BloodAudioSignal`; allocate via
 * `os_aligned_alloc64` and free via `os_aligned_free64`. */
typedef struct BloodAudioStream {
    BloodAudioRing   ring;
    BloodAudioSignal signal;
    BloodWasapiOps   ops;
    OsThread         worker;
    OsEventPair      events;

    /* COM pointers and `started` are owned exclusively by the worker thread and released before
     * worker exit (before `CoUninitialize`). Never touch from caller threads or `stream_destroy`. */
    void            *client;
    void            *render;
    void            *capture;
    bool             started;

    uint32_t         dir;
    uint32_t         sample_rate;
    uint16_t         channels;
    bool             is_s16;
    uint32_t         buffer_frames;
    uint32_t         period_frames;
    uint32_t         scratch_frames;

    bool             ring_init;
    bool             signal_init;
    bool             events_init;
    bool             io_mu_init;
    bool             io_cv_init;
    bool             pause_mu_init;
    bool             io_busy;

    float           *scratch_f32;
    float           *scratch_zero;
    int16_t         *scratch_s16;

    /* Leaf lock (never held across blocking waits or worker calls) serializing `write`/`read`/
     * `drain` so SPSC and `BloodAudioSignal`'s single-waiter invariants hold. */
    OsMutex          io_mu;
    OsCond           io_cv;

    /* Pure leaf lock synchronizing `blood_audio_set_paused` with the worker's in-memory ring
     * dequeue so `set_paused(1)` cannot return before an in-progress dequeue sees `paused == 1`.
     * Never held across WASAPI/COM calls, `io_mu`, or `table->mu`. */
    OsMutex          pause_mu;

    _Alignas(64) _Atomic uint32_t closing;
    _Atomic uint32_t              paused;
    _Atomic uint32_t              state;
    _Atomic uint32_t              inflight_app_frames;
    /* 0 = none, 1 = self-close requested (worker destroys), 2 = worker passed epilogue. */
    _Atomic uint32_t              self_destroy;
    struct BloodAudioStream      *quarantine_next;
} BloodAudioStream;

/* Called exclusively on the worker thread (before `CoUninitialize`). */
static void stream_release_com(BloodAudioStream *s) {
    if (s == NULL) {
        return;
    }
    if (s->started && s->client != NULL) {
        (void)s->ops.client_stop(s->client);
        s->started = false;
    }
    if (s->render != NULL) {
        s->ops.release(s->render, (uint32_t)BLOOD_WASAPI_OBJ_RENDER);
        s->render = NULL;
    }
    if (s->capture != NULL) {
        s->ops.release(s->capture, (uint32_t)BLOOD_WASAPI_OBJ_CAPTURE);
        s->capture = NULL;
    }
    if (s->client != NULL) {
        /* Released before `events` are destroyed in `stream_destroy` (MSDN SetEventHandle rule). */
        s->ops.release(s->client, (uint32_t)BLOOD_WASAPI_OBJ_CLIENT);
        s->client = NULL;
    }
}

/* Frees non-COM stream resources after `stream_release_com` and worker thread termination. */
static void stream_destroy(BloodAudioStream *s) {
    if (s == NULL) {
        return;
    }
    if (s->events_init) {
        os_events_destroy(&s->events);
        s->events_init = false;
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
        os_cond_destroy(&s->io_cv);
        s->io_cv_init = false;
    }
    if (s->io_mu_init) {
        os_mutex_destroy(&s->io_mu);
        s->io_mu_init = false;
    }
    if (s->pause_mu_init) {
        os_mutex_destroy(&s->pause_mu);
        s->pause_mu_init = false;
    }
    free(s->scratch_f32);
    free(s->scratch_zero);
    free(s->scratch_s16);
    os_aligned_free64(s);
}

typedef struct ExitOrphan {
    OsThread thread;
    bool     occupied;
} ExitOrphan;

#if defined(_WIN32)
static SRWLOCK g_quarantine_mu = SRWLOCK_INIT;
#else
static pthread_mutex_t g_quarantine_mu = PTHREAD_MUTEX_INITIALIZER;
#endif
static BloodAudioStream *g_quarantine_head = NULL;
static _Atomic uint32_t  g_quarantine_count = 0u;
static ExitOrphan        g_exit_orphans[BLOOD_AUDIO_MAX_ORPHANS];

static void quarantine_reap(void) {
    BloodAudioStream *reaped_head = NULL;
    os_mutex_lock(&g_quarantine_mu);
    BloodAudioStream **link = &g_quarantine_head;
    while (*link != NULL) {
        BloodAudioStream *cand = *link;
        if (os_thread_try_join(&cand->worker)) {
            *link = cand->quarantine_next;
            cand->quarantine_next = reaped_head;
            reaped_head = cand;
            (void)atomic_fetch_sub_explicit(&g_quarantine_count, 1u, memory_order_acq_rel);
        } else {
            link = &cand->quarantine_next;
        }
    }
    os_mutex_unlock(&g_quarantine_mu);
    while (reaped_head != NULL) {
        BloodAudioStream *next = reaped_head->quarantine_next;
        stream_destroy(reaped_head);
        reaped_head = next;
    }
    for (uint32_t i = 0u; i < BLOOD_AUDIO_MAX_ORPHANS; i++) {
        bool reaped_exit = false;
        os_mutex_lock(&g_quarantine_mu);
        if (g_exit_orphans[i].occupied && os_thread_try_join(&g_exit_orphans[i].thread)) {
            g_exit_orphans[i].occupied = false;
            reaped_exit = true;
        }
        os_mutex_unlock(&g_quarantine_mu);
        if (reaped_exit) {
            (void)atomic_fetch_sub_explicit(&g_orphaned_opens, 1u, memory_order_acq_rel);
            open_permit_release();
        }
    }
}

static void quarantine_push(BloodAudioStream *s) {
    if (s == NULL) {
        return;
    }
    os_mutex_lock(&g_quarantine_mu);
    s->quarantine_next = g_quarantine_head;
    g_quarantine_head = s;
    (void)atomic_fetch_add_explicit(&g_quarantine_count, 1u, memory_order_acq_rel);
    os_mutex_unlock(&g_quarantine_mu);
}

/* Retains a failed/aborted open's worker thread handle when `os_thread_join_until_ms` times out
 * (e.g. stalled in `DLL_THREAD_DETACH`), keeping `g_open_permits` and `g_orphaned_opens` charged
 * until `quarantine_reap` confirms thread exit. Caller still holds the open permit on entry. */
static void exit_orphan_push(OsThread *thread) {
    bool stored = false;
    (void)atomic_fetch_add_explicit(&g_orphaned_opens, 1u, memory_order_acq_rel);
    os_mutex_lock(&g_quarantine_mu);
    for (uint32_t i = 0u; i < BLOOD_AUDIO_MAX_ORPHANS; i++) {
        if (!g_exit_orphans[i].occupied) {
            g_exit_orphans[i].thread = *thread;
            g_exit_orphans[i].occupied = true;
            stored = true;
            break;
        }
    }
    os_mutex_unlock(&g_quarantine_mu);
    if (!stored) {
        /* Permit cap (`BLOOD_AUDIO_MAX_ORPHANS`) prevents overflow; keep permit charged if full. */
        os_thread_detach(thread);
    }
}

static void stream_wake_close(void *payload) {
    BloodAudioStream *s = (BloodAudioStream *)payload;
    if (s == NULL) {
        return;
    }
    atomic_store_explicit(&s->closing, 1u, memory_order_release);
    if (s->io_mu_init && s->io_cv_init) {
        os_mutex_lock(&s->io_mu);
        os_cond_broadcast(&s->io_cv);
        os_mutex_unlock(&s->io_mu);
    }
    blood_audio_signal_wake(&s->signal);
    (void)os_events_signal_stop(&s->events);
}

static int32_t stream_io_lock_until(
    BloodAudioStream *s, uint64_t timeout_ms, uint64_t deadline_ms, bool abort_on_pause
) {
    if (timeout_ms == 0u) {
        if (!os_mutex_trylock(&s->io_mu)) {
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
        } else if (abort_on_pause &&
                   atomic_load_explicit(&s->paused, memory_order_acquire) != 0u) {
            rc = BLOOD_AUDIO_ERR_INVALID;
        } else if (s->io_busy) {
            rc = BLOOD_AUDIO_ERR_TIMEOUT;
        } else {
            s->io_busy = true;
            rc = BLOOD_AUDIO_OK;
        }
        os_mutex_unlock(&s->io_mu);
        return rc;
    }

    os_mutex_lock(&s->io_mu);
    int32_t rc = BLOOD_AUDIO_OK;
    bool timed_out = false;
    while (s->io_busy &&
           atomic_load_explicit(&s->closing, memory_order_acquire) == 0u &&
           !(abort_on_pause && atomic_load_explicit(&s->paused, memory_order_acquire) != 0u)) {
        OsWaitResult wr = os_cond_wait_until_ms(&s->io_cv, &s->io_mu, deadline_ms);
        if (wr == OS_WAIT_TIMEOUT) {
            timed_out = true;
            break;
        }
        if (wr == OS_WAIT_ERROR) {
            rc = BLOOD_AUDIO_ERR_BACKEND;
            break;
        }
    }
    if (rc == BLOOD_AUDIO_OK) {
        if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
            rc = BLOOD_AUDIO_ERR_CLOSED;
        } else if (abort_on_pause &&
                   atomic_load_explicit(&s->paused, memory_order_acquire) != 0u) {
            rc = BLOOD_AUDIO_ERR_INVALID;
        } else if (timed_out || s->io_busy) {
            rc = BLOOD_AUDIO_ERR_TIMEOUT;
        } else {
            s->io_busy = true;
        }
    }
    if (rc != BLOOD_AUDIO_OK && !s->io_busy) {
        os_cond_broadcast(&s->io_cv);
    }
    os_mutex_unlock(&s->io_mu);
    return rc;
}

static void stream_io_unlock(BloodAudioStream *s) {
    os_mutex_lock(&s->io_mu);
    s->io_busy = false;
    os_cond_broadcast(&s->io_cv);
    os_mutex_unlock(&s->io_mu);
}

static void stream_mark_disconnected(BloodAudioStream *s) {
    atomic_store_explicit(&s->state, BLOOD_AUDIO_STATE_DISCONNECTED, memory_order_release);
    blood_audio_signal_wake(&s->signal);
}

static bool stream_is_drained(const BloodAudioStream *s) {
    if (blood_audio_ring_buffered(&s->ring) != 0u) {
        return false;
    }
    atomic_thread_fence(memory_order_seq_cst);
    return atomic_load_explicit(&s->inflight_app_frames, memory_order_acquire) == 0u;
}

typedef struct WorkerPacer {
    uint64_t rate_window_ns;
    uint64_t rate_frames;
    uint64_t retry_window_ns;
    uint32_t retry_count;
} WorkerPacer;

static void pacer_reset(WorkerPacer *p) {
    memset(p, 0, sizeof(*p));
}

static bool worker_sleep_stop(BloodAudioStream *s, uint32_t ms) {
    if (ms == 0u) {
        return true;
    }
    return os_events_wait(&s->events, false, ms) != OS_EV_ERROR;
}

static bool pacer_on_retry(BloodAudioStream *s, WorkerPacer *p, uint64_t wait_elapsed_ns) {
    if (wait_elapsed_ns >= BLOOD_AUDIO_PACE_BLOCK_NS) {
        p->retry_window_ns = 0u;
        p->retry_count = 0u;
        return true;
    }
    uint64_t now = os_now_ns();
    if (p->retry_window_ns == 0u ||
        (now >= p->retry_window_ns && (now - p->retry_window_ns) >= BLOOD_AUDIO_PACE_WINDOW_NS)) {
        p->retry_window_ns = now;
        p->retry_count = 1u;
        return true;
    }
    p->retry_count++;
    if (p->retry_count < BLOOD_AUDIO_FAST_STREAK_LIMIT) {
        return true;
    }
    bool ok = worker_sleep_stop(s, 10u);
    p->retry_window_ns = os_now_ns();
    p->retry_count = 0u;
    return ok;
}

static bool pacer_on_frames(
    BloodAudioStream *s, WorkerPacer *p, uint64_t frames, uint64_t wait_elapsed_ns
) {
    if (wait_elapsed_ns >= BLOOD_AUDIO_PACE_BLOCK_NS) {
        pacer_reset(p);
        return true;
    }
    p->retry_window_ns = 0u;
    p->retry_count = 0u;

    uint64_t now = os_now_ns();
    if (p->rate_window_ns == 0u ||
        (now >= p->rate_window_ns && (now - p->rate_window_ns) >= BLOOD_AUDIO_PACE_WINDOW_NS)) {
        p->rate_window_ns = now;
        p->rate_frames = frames;
        return true;
    }
    p->rate_frames = (frames > UINT64_MAX - p->rate_frames) ? UINT64_MAX : (p->rate_frames + frames);
    uint64_t burst_frames = ((uint64_t)s->sample_rate * 20u + 999u) / 1000u; /* 2x RT / 10 ms */
    uint64_t four_periods = (uint64_t)s->period_frames * 4u;
    if (burst_frames < four_periods) {
        burst_frames = four_periods;
    }
    if (p->rate_frames <= burst_frames) {
        return true;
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
    bool ok = worker_sleep_stop(s, (uint32_t)sleep_ms);
    uint64_t after = os_now_ns();
    if (after >= p->rate_window_ns && (after - p->rate_window_ns) >= BLOOD_AUDIO_PACE_WINDOW_NS) {
        p->rate_window_ns = after;
        p->rate_frames = 0u;
    }
    return ok;
}

static bool handle_stream_hr(
    BloodAudioStream *s, int32_t hr, uint32_t *consec_errors, bool *out_disconnect
) {
    *out_disconnect = false;
    if (BLOOD_HR_SUCCEEDED(hr)) {
        return true;
    }
    if (is_disconnect_hresult(hr)) {
        *out_disconnect = true;
        return false;
    }
    (*consec_errors)++;
    if (*consec_errors >= BLOOD_AUDIO_MAX_CONSEC_ERRORS) {
        *out_disconnect = true;
        return false;
    }
    if (!worker_sleep_stop(s, 5u)) {
        *out_disconnect = true;
    }
    return false;
}

static void worker_run_playback(BloodAudioStream *s) {
    const BloodWasapiOps *ops = &s->ops;
    WorkerPacer pacer = { 0u, 0u, 0u, 0u };
    uint32_t consec_errors = 0u;
    size_t ch = (size_t)s->channels;
    size_t bps = s->is_s16 ? sizeof(int16_t) : sizeof(float);
    size_t frame_bytes = ch * bps;
    bool poll_now = false;

    for (;;) {
        if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
            return;
        }
        if (atomic_load_explicit(&s->paused, memory_order_acquire) != 0u) {
            if (s->started) {
                int32_t shr = ops->client_stop(s->client);
                if (!BLOOD_HR_SUCCEEDED(shr)) {
                    stream_mark_disconnected(s);
                    return;
                }
                s->started = false;
            }
            poll_now = false;
            pacer_reset(&pacer);
            if (!worker_sleep_stop(s, BLOOD_AUDIO_WAIT_SAFETY_MS)) {
                stream_mark_disconnected(s);
                return;
            }
            continue;
        }
        if (!s->started) {
            int32_t shr = ops->client_start(s->client);
            if (!BLOOD_HR_SUCCEEDED(shr)) {
                stream_mark_disconnected(s);
                return;
            }
            s->started = true;
            poll_now = true;
        }

        uint64_t wait_elapsed_ns = 0u;
        OsEventResult ev = OS_EV_AUDIO;
        if (poll_now) {
            poll_now = false;
            OsEventResult sev = os_events_wait(&s->events, false, 0u);
            if (sev == OS_EV_ERROR) {
                stream_mark_disconnected(s);
                return;
            }
            if (sev == OS_EV_STOP) {
                continue;
            }
        } else {
            uint64_t t0 = os_now_ns();
            ev = os_events_wait(&s->events, true, BLOOD_AUDIO_WAIT_SAFETY_MS);
            uint64_t t1 = os_now_ns();
            wait_elapsed_ns = (t1 >= t0) ? (t1 - t0) : 0u;
            if (ev == OS_EV_ERROR) {
                stream_mark_disconnected(s);
                return;
            }
            if (ev == OS_EV_STOP) {
                continue;
            }
        }

        if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
            return;
        }
        if (atomic_load_explicit(&s->paused, memory_order_acquire) != 0u) {
            continue;
        }

        uint32_t padding = 0u;
        int32_t hr = ops->client_get_current_padding(s->client, &padding);
        if (!BLOOD_HR_SUCCEEDED(hr)) {
            bool disc = false;
            (void)handle_stream_hr(s, hr, &consec_errors, &disc);
            if (disc) {
                stream_mark_disconnected(s);
                return;
            }
            continue;
        }
        if (padding > s->buffer_frames) {
            stream_mark_disconnected(s);
            return;
        }
        uint32_t avail = s->buffer_frames - padding;
        if (avail == 0u) {
            consec_errors = 0u;
            if (ev == OS_EV_AUDIO && !pacer_on_retry(s, &pacer, wait_elapsed_ns)) {
                stream_mark_disconnected(s);
                return;
            }
            continue;
        }

        /* Acquire WASAPI buffer BEFORE dequeuing from the ring so a failed `GetBuffer` never
         * drops or strands application frames. */
        uint8_t *dst = NULL;
        hr = ops->render_get_buffer(s->render, avail, &dst);
        if (!BLOOD_HR_SUCCEEDED(hr)) {
            bool disc = false;
            (void)handle_stream_hr(s, hr, &consec_errors, &disc);
            if (disc) {
                stream_mark_disconnected(s);
                return;
            }
            continue;
        }
        if (dst == NULL) {
            (void)ops->render_release_buffer(s->render, 0u, 0u);
            stream_mark_disconnected(s);
            return;
        }

        /* Re-check `closing` / `paused` and perform the in-memory ring dequeue under leaf
         * `pause_mu` so a concurrent `set_paused(1)` that already returned cannot have newly
         * written frames consumed here. */
        os_mutex_lock(&s->pause_mu);
        if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u ||
            atomic_load_explicit(&s->paused, memory_order_acquire) != 0u) {
            os_mutex_unlock(&s->pause_mu);
            int32_t rhr = ops->render_release_buffer(s->render, 0u, 0u);
            if (!BLOOD_HR_SUCCEEDED(rhr)) {
                stream_mark_disconnected(s);
                return;
            }
            continue;
        }

        /* Publish the non-zero reading sentinel + `seq_cst` fence BEFORE advancing
         * `ring.read_frame` so `drain` cannot see `buffered == 0 && inflight == 0`. */
        atomic_store_explicit(
            &s->inflight_app_frames, BLOOD_AUDIO_INFLIGHT_READING, memory_order_release);
        atomic_thread_fence(memory_order_seq_cst);

        uint32_t total_got = 0u;
        while (total_got < avail) {
            uint32_t rem = avail - total_got;
            uint32_t chunk = (rem > s->scratch_frames) ? s->scratch_frames : rem;
            uint64_t got = blood_audio_ring_read(&s->ring, s->scratch_f32, (uint64_t)chunk);
            if (got == 0u) {
                break;
            }
            uint32_t got32 = (uint32_t)got;
            size_t samples = (size_t)got32 * ch;
            uint8_t *out_ptr = dst + (size_t)total_got * frame_bytes;
            if (s->is_s16) {
                convert_f32_to_s16(s->scratch_s16, s->scratch_f32, samples);
                memcpy(out_ptr, s->scratch_s16, samples * sizeof(int16_t));
            } else {
                memcpy(out_ptr, s->scratch_f32, samples * sizeof(float));
            }
            total_got += got32;
            if (got32 < chunk) {
                break;
            }
        }
        atomic_store_explicit(&s->inflight_app_frames, total_got, memory_order_release);
        os_mutex_unlock(&s->pause_mu);

        uint32_t rel_flags = 0u;
        if (total_got == 0u) {
            rel_flags = BLOOD_AUDCLNT_BUFFERFLAGS_SILENT;
            blood_audio_atomic_add_sat(&s->ring.dropped_frames, (uint64_t)avail);
            blood_audio_atomic_add_sat(&s->ring.xruns, 1u);
        } else if (total_got < avail) {
            uint32_t missing = avail - total_got;
            memset(dst + (size_t)total_got * frame_bytes, 0, (size_t)missing * frame_bytes);
            blood_audio_atomic_add_sat(&s->ring.dropped_frames, (uint64_t)missing);
            blood_audio_atomic_add_sat(&s->ring.xruns, 1u);
        }

        /* Wake a blocked writer (when `total_got > 0`) or a `drain` waiter that armed while
         * observing `BLOOD_AUDIO_INFLIGHT_READING` (when `total_got == 0`, before a potentially
         * slow silent `ReleaseBuffer`). Issues zero syscalls when `signal.armed == 0`. */
        blood_audio_signal_wake(&s->signal);

        int32_t rhr = ops->render_release_buffer(s->render, avail, rel_flags);
        if (!BLOOD_HR_SUCCEEDED(rhr)) {
            /* Keep `inflight_app_frames` non-zero on failure so a racing `drain` cannot observe
             * `buffered == 0 && inflight == 0` while `state` is still `RUNNING`. */
            stream_mark_disconnected(s);
            return;
        }
        atomic_store_explicit(&s->inflight_app_frames, 0u, memory_order_release);
        /* Wake any `drain` waiter that observed either the sentinel or `total_got > 0`. */
        blood_audio_signal_wake(&s->signal);
        consec_errors = 0u;
        if (!pacer_on_frames(s, &pacer, (uint64_t)avail, wait_elapsed_ns)) {
            stream_mark_disconnected(s);
            return;
        }
    }
}

static uint64_t capture_push_zeros(BloodAudioStream *s, uint32_t num_frames) {
    uint64_t total_wrote = 0u;
    uint32_t rem = num_frames;
    while (rem > 0u) {
        uint32_t chunk = (rem > s->scratch_frames) ? s->scratch_frames : rem;
        uint64_t wrote = blood_audio_ring_write(&s->ring, s->scratch_zero, (uint64_t)chunk);
        total_wrote += wrote;
        if (wrote < (uint64_t)chunk) {
            break;
        }
        rem -= chunk;
    }
    return total_wrote;
}

static uint64_t capture_push_pcm(BloodAudioStream *s, const uint8_t *data, uint32_t num_frames) {
    size_t ch = (size_t)s->channels;
    size_t bps = s->is_s16 ? sizeof(int16_t) : sizeof(float);
    size_t frame_bytes = ch * bps;
    uint64_t total_wrote = 0u;
    uint32_t off = 0u;
    while (off < num_frames) {
        uint32_t rem = num_frames - off;
        uint32_t chunk = (rem > s->scratch_frames) ? s->scratch_frames : rem;
        size_t samples = (size_t)chunk * ch;
        const uint8_t *src_ptr = data + (size_t)off * frame_bytes;
        if (s->is_s16) {
            memcpy(s->scratch_s16, src_ptr, samples * sizeof(int16_t));
            convert_s16_to_f32(s->scratch_f32, s->scratch_s16, samples);
        } else {
            memcpy(s->scratch_f32, src_ptr, samples * sizeof(float));
        }
        uint64_t wrote = blood_audio_ring_write(&s->ring, s->scratch_f32, (uint64_t)chunk);
        total_wrote += wrote;
        if (wrote < (uint64_t)chunk) {
            break;
        }
        off += chunk;
    }
    return total_wrote;
}

static void worker_run_capture(BloodAudioStream *s) {
    const BloodWasapiOps *ops = &s->ops;
    WorkerPacer pacer = { 0u, 0u, 0u, 0u };
    uint32_t consec_errors = 0u;
    bool more_pending = false;

    for (;;) {
        if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
            return;
        }
        uint64_t wait_elapsed_ns = 0u;
        OsEventResult ev = OS_EV_AUDIO;
        if (more_pending) {
            more_pending = false;
            OsEventResult sev = os_events_wait(&s->events, false, 0u);
            if (sev == OS_EV_ERROR) {
                stream_mark_disconnected(s);
                return;
            }
            if (sev == OS_EV_STOP) {
                continue;
            }
        } else {
            uint64_t t0 = os_now_ns();
            ev = os_events_wait(&s->events, true, BLOOD_AUDIO_WAIT_SAFETY_MS);
            uint64_t t1 = os_now_ns();
            wait_elapsed_ns = (t1 >= t0) ? (t1 - t0) : 0u;
            if (ev == OS_EV_ERROR) {
                stream_mark_disconnected(s);
                return;
            }
            if (ev == OS_EV_STOP) {
                continue;
            }
        }

        uint32_t packets = 0u;
        uint64_t wake_frames = 0u;
        bool had_error = false;
        while (packets < BLOOD_AUDIO_MAX_PACKETS_PER_WAKE) {
            if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
                return;
            }
            uint32_t packet_frames = 0u;
            int32_t hr = ops->capture_get_next_packet_size(s->capture, &packet_frames);
            if (!BLOOD_HR_SUCCEEDED(hr)) {
                bool disc = false;
                (void)handle_stream_hr(s, hr, &consec_errors, &disc);
                if (disc) {
                    stream_mark_disconnected(s);
                    return;
                }
                had_error = true;
                break;
            }
            /* Stale-event mitigation: empty wake simply finishes draining and re-waits. */
            if (packet_frames == 0u) {
                consec_errors = 0u;
                break;
            }

            uint8_t *data = NULL;
            uint32_t num_frames = 0u;
            uint32_t flags = 0u;
            hr = ops->capture_get_buffer(s->capture, &data, &num_frames, &flags);
            if ((uint32_t)hr == BLOOD_HR_AUDCLNT_S_BUFFER_EMPTY) {
                consec_errors = 0u;
                break;
            }
            if (!BLOOD_HR_SUCCEEDED(hr)) {
                bool disc = false;
                (void)handle_stream_hr(s, hr, &consec_errors, &disc);
                if (disc) {
                    stream_mark_disconnected(s);
                    return;
                }
                had_error = true;
                break;
            }
            if (num_frames == 0u) {
                int32_t rhr = ops->capture_release_buffer(s->capture, 0u);
                if (!BLOOD_HR_SUCCEEDED(rhr)) {
                    stream_mark_disconnected(s);
                    return;
                }
                consec_errors = 0u;
                break;
            }
            if (num_frames > s->buffer_frames) {
                (void)ops->capture_release_buffer(s->capture, 0u);
                stream_mark_disconnected(s);
                return;
            }

            if ((flags & BLOOD_AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0u) {
                blood_audio_atomic_add_sat(&s->ring.xruns, 1u);
            }

            uint64_t wrote = 0u;
            if ((flags & BLOOD_AUDCLNT_BUFFERFLAGS_SILENT) != 0u) {
                /* Never read `data` when `SILENT` is set; contents are undefined (may be NULL). */
                wrote = capture_push_zeros(s, num_frames);
            } else {
                if (data == NULL) {
                    (void)ops->capture_release_buffer(s->capture, 0u);
                    stream_mark_disconnected(s);
                    return;
                }
                wrote = capture_push_pcm(s, data, num_frames);
            }
            if (wrote < (uint64_t)num_frames) {
                blood_audio_atomic_add_sat(&s->ring.dropped_frames, (uint64_t)num_frames - wrote);
                blood_audio_atomic_add_sat(&s->ring.xruns, 1u);
            }

            if (wrote > 0u) {
                /* Wake blocked readers immediately after publishing frames into the ring, before
                 * a potentially slow `ReleaseBuffer` call (readers never access `data`). */
                blood_audio_signal_wake(&s->signal);
            }
            int32_t rhr = ops->capture_release_buffer(s->capture, num_frames);
            if (!BLOOD_HR_SUCCEEDED(rhr)) {
                stream_mark_disconnected(s);
                return;
            }
            consec_errors = 0u;
            packets++;
            wake_frames += (uint64_t)num_frames;
        }

        if (had_error) {
            continue;
        }
        if (packets == BLOOD_AUDIO_MAX_PACKETS_PER_WAKE) {
            more_pending = true;
        }
        if (wake_frames > 0u) {
            if (!pacer_on_frames(s, &pacer, wake_frames, wait_elapsed_ns)) {
                stream_mark_disconnected(s);
                return;
            }
        } else if (ev == OS_EV_AUDIO) {
            if (!pacer_on_retry(s, &pacer, wait_elapsed_ns)) {
                stream_mark_disconnected(s);
                return;
            }
        }
    }
}

/* =========================================================================
 * Open context and worker entrypoint
 * ========================================================================= */

typedef struct BloodAudioOpenCtx {
    _Atomic uint32_t  refs; /* 2 (caller + worker); last unref destroys ctx */
    BloodWasapiOps    ops;
    uint32_t          dir;
    uint32_t          buffer_ms;
    bool              is_default;
    size_t            device_id_len;
    char              device_id[BLOOD_AUDIO_MAX_DEVICE_ID + 1u];

    OsMutex           mu;
    OsCond            cv;
    bool              mu_init;
    bool              cv_init;

    _Atomic uint32_t  abandoned_hint;
    bool              open_done;
    bool              abandoned;
    bool              caller_released;
    bool              start_running;
    bool              abort_done;
    uint64_t          done_ms;

    int32_t           status;
    int32_t           os_error;
    BloodAudioStream *stream;
} BloodAudioOpenCtx;

static void open_ctx_destroy(BloodAudioOpenCtx *ctx) {
    if (ctx == NULL) {
        return;
    }
    if (ctx->cv_init) {
        os_cond_destroy(&ctx->cv);
    }
    if (ctx->mu_init) {
        os_mutex_destroy(&ctx->mu);
    }
    free(ctx);
}

static void open_ctx_unref(BloodAudioOpenCtx *ctx) {
    if (ctx == NULL) {
        return;
    }
    if (atomic_fetch_sub_explicit(&ctx->refs, 1u, memory_order_acq_rel) == 1u) {
        open_ctx_destroy(ctx);
    }
}

static bool open_is_abandoned(const BloodAudioOpenCtx *ctx) {
    return atomic_load_explicit(&ctx->abandoned_hint, memory_order_acquire) != 0u;
}

static int32_t open_wasapi_stream(
    const BloodAudioOpenCtx *ctx, BloodAudioStream **out_stream, int32_t *out_os_err
) {
    *out_stream = NULL;
    *out_os_err = 0;

    const BloodWasapiOps *ops = &ctx->ops;
    void *enumerator = NULL;
    void *device = NULL;
    void *client = NULL;
    void *raw_fmt = NULL;
    BloodAudioStream *s = NULL;
    int32_t rc = BLOOD_AUDIO_OK;
    int32_t hr = 0;

    if (open_is_abandoned(ctx)) {
        rc = BLOOD_AUDIO_ERR_TIMEOUT;
        goto fail;
    }
    hr = ops->create_enumerator(&enumerator);
    if (!BLOOD_HR_SUCCEEDED(hr) || enumerator == NULL) {
        *out_os_err = hr;
        rc = BLOOD_HR_SUCCEEDED(hr)
            ? BLOOD_AUDIO_ERR_BACKEND
            : blood_audio_map_hresult(hr, ctx->is_default, false);
        goto fail;
    }

    if (open_is_abandoned(ctx)) {
        rc = BLOOD_AUDIO_ERR_TIMEOUT;
        goto fail;
    }
    if (ctx->is_default) {
        hr = ops->get_default_endpoint(enumerator, ctx->dir, &device);
    } else {
        hr = ops->get_device(enumerator, ctx->device_id, ctx->device_id_len, &device);
    }
    ops->release(enumerator, (uint32_t)BLOOD_WASAPI_OBJ_ENUMERATOR);
    enumerator = NULL;
    if (!BLOOD_HR_SUCCEEDED(hr) || device == NULL) {
        *out_os_err = hr;
        rc = BLOOD_HR_SUCCEEDED(hr)
            ? BLOOD_AUDIO_ERR_BACKEND
            : blood_audio_map_hresult(hr, ctx->is_default, !ctx->is_default);
        goto fail;
    }

    if (open_is_abandoned(ctx)) {
        rc = BLOOD_AUDIO_ERR_TIMEOUT;
        goto fail;
    }
    if (!ctx->is_default) {
        uint32_t actual_flow = 0u;
        hr = ops->device_get_data_flow(device, &actual_flow);
        if (!BLOOD_HR_SUCCEEDED(hr)) {
            *out_os_err = hr;
            rc = blood_audio_map_hresult(hr, false, false);
            goto fail;
        }
        uint32_t want_flow = (ctx->dir == BLOOD_AUDIO_DIR_OUTPUT)
            ? BLOOD_WASAPI_FLOW_RENDER
            : BLOOD_WASAPI_FLOW_CAPTURE;
        if (actual_flow != want_flow && actual_flow != BLOOD_WASAPI_FLOW_ALL) {
            rc = BLOOD_AUDIO_ERR_NOT_FOUND;
            goto fail;
        }
    }

    if (open_is_abandoned(ctx)) {
        rc = BLOOD_AUDIO_ERR_TIMEOUT;
        goto fail;
    }
    hr = ops->device_activate_client(device, &client);
    ops->release(device, (uint32_t)BLOOD_WASAPI_OBJ_DEVICE);
    device = NULL;
    if (!BLOOD_HR_SUCCEEDED(hr) || client == NULL) {
        *out_os_err = hr;
        rc = BLOOD_HR_SUCCEEDED(hr)
            ? BLOOD_AUDIO_ERR_BACKEND
            : blood_audio_map_hresult(hr, ctx->is_default, false);
        goto fail;
    }

    if (open_is_abandoned(ctx)) {
        rc = BLOOD_AUDIO_ERR_TIMEOUT;
        goto fail;
    }
    BloodWasapiMixFormat mix_info;
    memset(&mix_info, 0, sizeof(mix_info));
    hr = ops->client_get_mix_format(client, &raw_fmt, &mix_info);
    if (!BLOOD_HR_SUCCEEDED(hr) || raw_fmt == NULL) {
        *out_os_err = hr;
        rc = BLOOD_HR_SUCCEEDED(hr)
            ? BLOOD_AUDIO_ERR_BACKEND
            : blood_audio_map_hresult(hr, ctx->is_default, false);
        goto fail;
    }

    BloodWasapiParsedFormat parsed;
    if (!parse_mix_format(&mix_info, &parsed)) {
        rc = BLOOD_AUDIO_ERR_FORMAT;
        goto fail;
    }

    if (open_is_abandoned(ctx)) {
        rc = BLOOD_AUDIO_ERR_TIMEOUT;
        goto fail;
    }
    int64_t buf_100ns = 0;
    int64_t def_period = 0;
    hr = ops->client_get_device_period(client, &def_period);
    if (!BLOOD_HR_SUCCEEDED(hr)) {
        if (is_disconnect_hresult(hr)) {
            *out_os_err = hr;
            rc = BLOOD_AUDIO_ERR_DISCONNECTED;
            goto fail;
        }
        def_period = 0;
    }
    if (def_period > 0) {
        buf_100ns = (def_period > BLOOD_AUDIO_MAX_BUFFER_100NS)
            ? BLOOD_AUDIO_MAX_BUFFER_100NS
            : def_period;
    }

    if (open_is_abandoned(ctx)) {
        rc = BLOOD_AUDIO_ERR_TIMEOUT;
        goto fail;
    }
    /* Shared-mode event-driven WASAPI documents 0 for both hnsBufferDuration and hnsPeriodicity;
     * the audio engine chooses the endpoint buffer size (queried via GetBufferSize below). */
    hr = ops->client_initialize(client, 0, raw_fmt);
    ops->co_task_mem_free(raw_fmt);
    raw_fmt = NULL;
    if (!BLOOD_HR_SUCCEEDED(hr)) {
        *out_os_err = hr;
        rc = blood_audio_map_hresult(hr, ctx->is_default, false);
        goto fail;
    }

    if (open_is_abandoned(ctx)) {
        rc = BLOOD_AUDIO_ERR_TIMEOUT;
        goto fail;
    }
    uint32_t buffer_frames = 0u;
    hr = ops->client_get_buffer_size(client, &buffer_frames);
    if (!BLOOD_HR_SUCCEEDED(hr)) {
        *out_os_err = hr;
        rc = blood_audio_map_hresult(hr, ctx->is_default, false);
        goto fail;
    }
    if (buffer_frames == 0u || buffer_frames > BLOOD_AUDIO_MAX_HW_BUFFER_FRAMES) {
        rc = BLOOD_AUDIO_ERR_FORMAT;
        goto fail;
    }

    uint32_t period_frames = 0u;
    if (buf_100ns > 0) {
        uint64_t pf = ((uint64_t)parsed.sample_rate * (uint64_t)buf_100ns + 9999999u) / 10000000u;
        if (pf < BLOOD_AUDIO_MIN_PERIOD_FRAMES) {
            pf = BLOOD_AUDIO_MIN_PERIOD_FRAMES;
        } else if (pf > BLOOD_AUDIO_MAX_PERIOD_FRAMES) {
            pf = BLOOD_AUDIO_MAX_PERIOD_FRAMES;
        }
        period_frames = (uint32_t)pf;
    } else {
        uint32_t pf = buffer_frames;
        if (pf < BLOOD_AUDIO_MIN_PERIOD_FRAMES) {
            pf = BLOOD_AUDIO_MIN_PERIOD_FRAMES;
        } else if (pf > BLOOD_AUDIO_MAX_PERIOD_FRAMES) {
            pf = BLOOD_AUDIO_MAX_PERIOD_FRAMES;
        }
        period_frames = pf;
    }

    if (open_is_abandoned(ctx)) {
        rc = BLOOD_AUDIO_ERR_TIMEOUT;
        goto fail;
    }
    s = (BloodAudioStream *)os_aligned_alloc64(sizeof(*s));
    if (s == NULL) {
        rc = BLOOD_AUDIO_ERR_BACKEND;
        goto fail;
    }
    memset(s, 0, sizeof(*s));
    s->ops = ctx->ops;
    s->client = client;
    client = NULL; /* Ownership transferred to `s`. */
    s->dir = ctx->dir;
    s->sample_rate = parsed.sample_rate;
    s->channels = parsed.channels;
    s->is_s16 = parsed.is_s16;
    s->buffer_frames = buffer_frames;
    s->period_frames = period_frames;
    s->scratch_frames = BLOOD_AUDIO_SCRATCH_FRAMES;
    atomic_init(&s->closing, 0u);
    atomic_init(&s->paused, 0u);
    atomic_init(&s->state, BLOOD_AUDIO_STATE_RUNNING);
    atomic_init(&s->inflight_app_frames, 0u);
    atomic_init(&s->self_destroy, 0u);

    if (!os_mutex_init(&s->io_mu)) {
        rc = BLOOD_AUDIO_ERR_BACKEND;
        goto fail;
    }
    s->io_mu_init = true;
    if (!os_cond_init(&s->io_cv)) {
        rc = BLOOD_AUDIO_ERR_BACKEND;
        goto fail;
    }
    s->io_cv_init = true;
    if (!os_mutex_init(&s->pause_mu)) {
        rc = BLOOD_AUDIO_ERR_BACKEND;
        goto fail;
    }
    s->pause_mu_init = true;

    if (!os_events_init(&s->events)) {
        rc = BLOOD_AUDIO_ERR_BACKEND;
        goto fail;
    }
    s->events_init = true;

    uint64_t min_frames =
        ((uint64_t)parsed.sample_rate * (uint64_t)ctx->buffer_ms + 999u) / 1000u;
    if (min_frames == 0u) {
        min_frames = 1u;
    }
    rc = blood_audio_ring_init(&s->ring, min_frames, (uint32_t)parsed.channels);
    if (rc != BLOOD_AUDIO_OK) {
        goto fail;
    }
    s->ring_init = true;

    rc = blood_audio_signal_init(&s->signal);
    if (rc != BLOOD_AUDIO_OK) {
        goto fail;
    }
    s->signal_init = true;

    size_t scratch_samples = (size_t)s->scratch_frames * (size_t)parsed.channels;
    s->scratch_f32 = (float *)calloc(scratch_samples, sizeof(float));
    if (s->scratch_f32 == NULL) {
        rc = BLOOD_AUDIO_ERR_BACKEND;
        goto fail;
    }
    if (ctx->dir == BLOOD_AUDIO_DIR_INPUT) {
        s->scratch_zero = (float *)calloc(scratch_samples, sizeof(float));
        if (s->scratch_zero == NULL) {
            rc = BLOOD_AUDIO_ERR_BACKEND;
            goto fail;
        }
    }
    if (parsed.is_s16) {
        s->scratch_s16 = (int16_t *)calloc(scratch_samples, sizeof(int16_t));
        if (s->scratch_s16 == NULL) {
            rc = BLOOD_AUDIO_ERR_BACKEND;
            goto fail;
        }
    }

    if (open_is_abandoned(ctx)) {
        rc = BLOOD_AUDIO_ERR_TIMEOUT;
        goto fail;
    }
    hr = ops->client_set_event_handle(s->client, os_events_audio_handle(&s->events));
    if (!BLOOD_HR_SUCCEEDED(hr)) {
        *out_os_err = hr;
        rc = blood_audio_map_hresult(hr, ctx->is_default, false);
        goto fail;
    }

    if (open_is_abandoned(ctx)) {
        rc = BLOOD_AUDIO_ERR_TIMEOUT;
        goto fail;
    }
    void *service = NULL;
    hr = ops->client_get_service(s->client, ctx->dir, &service);
    if (!BLOOD_HR_SUCCEEDED(hr) || service == NULL) {
        *out_os_err = hr;
        rc = BLOOD_HR_SUCCEEDED(hr)
            ? BLOOD_AUDIO_ERR_BACKEND
            : blood_audio_map_hresult(hr, ctx->is_default, false);
        goto fail;
    }
    if (ctx->dir == BLOOD_AUDIO_DIR_OUTPUT) {
        s->render = service;
    } else {
        s->capture = service;
    }

    if (atomic_load_explicit(&ctx->abandoned_hint, memory_order_acquire) != 0u) {
        rc = BLOOD_AUDIO_ERR_TIMEOUT;
        goto fail;
    }

    /* Pre-fill playback buffer with digital silence before `Start` so event-driven WASAPI fires
     * promptly on the first period without counting a startup underrun. */
    if (ctx->dir == BLOOD_AUDIO_DIR_OUTPUT) {
        uint8_t *dst = NULL;
        hr = ops->render_get_buffer(s->render, buffer_frames, &dst);
        if (!BLOOD_HR_SUCCEEDED(hr)) {
            *out_os_err = hr;
            rc = blood_audio_map_hresult(hr, ctx->is_default, false);
            goto fail;
        }
        if (dst == NULL) {
            (void)ops->render_release_buffer(s->render, 0u, 0u);
            rc = BLOOD_AUDIO_ERR_BACKEND;
            goto fail;
        }
        hr = ops->render_release_buffer(s->render, buffer_frames, BLOOD_AUDCLNT_BUFFERFLAGS_SILENT);
        if (!BLOOD_HR_SUCCEEDED(hr)) {
            *out_os_err = hr;
            rc = blood_audio_map_hresult(hr, ctx->is_default, false);
            goto fail;
        }
    }

    if (atomic_load_explicit(&ctx->abandoned_hint, memory_order_acquire) != 0u) {
        rc = BLOOD_AUDIO_ERR_TIMEOUT;
        goto fail;
    }

    hr = ops->client_start(s->client);
    if (!BLOOD_HR_SUCCEEDED(hr)) {
        *out_os_err = hr;
        rc = blood_audio_map_hresult(hr, ctx->is_default, false);
        goto fail;
    }
    s->started = true;

    *out_stream = s;
    return BLOOD_AUDIO_OK;

fail:
    if (raw_fmt != NULL) {
        ops->co_task_mem_free(raw_fmt);
    }
    if (s != NULL) {
        stream_release_com(s);
        stream_destroy(s);
    }
    if (client != NULL) {
        ops->release(client, (uint32_t)BLOOD_WASAPI_OBJ_CLIENT);
    }
    if (device != NULL) {
        ops->release(device, (uint32_t)BLOOD_WASAPI_OBJ_DEVICE);
    }
    if (enumerator != NULL) {
        ops->release(enumerator, (uint32_t)BLOOD_WASAPI_OBJ_ENUMERATOR);
    }
    return rc;
}

static OS_THREAD_RET wasapi_worker_entry(void *arg) {
    BloodAudioOpenCtx *ctx = (BloodAudioOpenCtx *)arg;
    BloodWasapiOps ops = ctx->ops;
    bool com_need_uninit = false;
    BloodAudioStream *stream = NULL;
    int32_t os_err = 0;
    int32_t status = BLOOD_AUDIO_OK;

    if (open_is_abandoned(ctx)) {
        status = BLOOD_AUDIO_ERR_TIMEOUT;
    } else {
        int32_t com_hr = ops.com_init(&com_need_uninit);
        if ((uint32_t)com_hr != BLOOD_HR_S_OK && (uint32_t)com_hr != BLOOD_HR_S_FALSE) {
            /* Guard against a hook setting `out_need_uninit` on failure or `RPC_E_CHANGED_MODE`. */
            com_need_uninit = false;
            os_err = com_hr;
            status = BLOOD_AUDIO_ERR_BACKEND;
        } else {
            com_need_uninit = true;
            status = open_wasapi_stream(ctx, &stream, &os_err);
        }
    }

    if (status != BLOOD_AUDIO_OK) {
        /* Finish COM teardown BEFORE publishing `open_done` so a stalled `CoUninitialize` remains
         * covered by the caller's bounded `open_timeout_ms` wait. */
        stream_release_com(stream);
        stream_destroy(stream);
        stream = NULL;
        if (com_need_uninit) {
            ops.com_uninit();
            com_need_uninit = false;
        }
    }

    os_mutex_lock(&ctx->mu);
    if (ctx->abandoned) {
        os_mutex_unlock(&ctx->mu);
        stream_release_com(stream);
        stream_destroy(stream);
        if (com_need_uninit) {
            ops.com_uninit();
        }
        open_ctx_unref(ctx);
        (void)atomic_fetch_sub_explicit(&g_orphaned_opens, 1u, memory_order_acq_rel);
        open_permit_release();
        OS_THREAD_RETURN_ZERO;
    }
    ctx->status = status;
    ctx->os_error = os_err;
    ctx->stream = stream;
    ctx->done_ms = blood_audio_now_ms();
    ctx->open_done = true;
    os_cond_signal(&ctx->cv);
    if (status != BLOOD_AUDIO_OK) {
        os_mutex_unlock(&ctx->mu);
        open_ctx_unref(ctx);
        OS_THREAD_RETURN_ZERO;
    }
    while (!ctx->caller_released) {
        (void)os_cond_wait_until_ms(&ctx->cv, &ctx->mu, BLOOD_AUDIO_TIMEOUT_INFINITE);
    }
    bool start_running = ctx->start_running;
    os_mutex_unlock(&ctx->mu);

    if (!start_running) {
        stream_release_com(stream);
        stream_destroy(stream);
        if (com_need_uninit) {
            ops.com_uninit();
            com_need_uninit = false;
        }
        os_mutex_lock(&ctx->mu);
        bool ab = ctx->abandoned;
        ctx->abort_done = true;
        if (!ab) {
            os_cond_signal(&ctx->cv);
        }
        os_mutex_unlock(&ctx->mu);
        open_ctx_unref(ctx);
        if (ab) {
            (void)atomic_fetch_sub_explicit(&g_orphaned_opens, 1u, memory_order_acq_rel);
            open_permit_release();
        }
        OS_THREAD_RETURN_ZERO;
    }

    open_ctx_unref(ctx);
    if (stream->dir == BLOOD_AUDIO_DIR_OUTPUT) {
        worker_run_playback(stream);
    } else {
        worker_run_capture(stream);
    }
    stream_release_com(stream);
    if (com_need_uninit) {
        ops.com_uninit();
    }
    if (atomic_exchange_explicit(&stream->self_destroy, 2u, memory_order_acq_rel) == 1u) {
        stream_destroy(stream);
    }
    OS_THREAD_RETURN_ZERO;
}

/* =========================================================================
 * Exported 7-symbol `blood_audio_*` C11 ABI
 * ========================================================================= */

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
        if (!is_valid_utf8_no_nul(device_id_ptr, device_id_len)) {
            return BLOOD_AUDIO_ERR_INVALID;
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
    uint64_t deadline_ms = blood_audio_deadline_ms((uint64_t)eff_timeout_ms);

    int32_t table_rc = BLOOD_AUDIO_OK;
    quarantine_reap();
    if (atomic_load_explicit(&g_quarantine_count, memory_order_acquire) >= BLOOD_AUDIO_MAX_SLOTS) {
        return BLOOD_AUDIO_ERR_BUSY;
    }

    BloodAudioTable *table = table_get(&table_rc);
    if (table == NULL) {
        return table_rc;
    }

    BloodWasapiOps ops;
    if (!wasapi_get_ops(&ops)) {
        return BLOOD_AUDIO_ERR_UNSUPPORTED;
    }

    if (!open_permit_acquire()) {
        return BLOOD_AUDIO_ERR_BUSY;
    }

    BloodAudioOpenCtx *ctx = (BloodAudioOpenCtx *)calloc(1u, sizeof(*ctx));
    if (ctx == NULL) {
        open_permit_release();
        return BLOOD_AUDIO_ERR_BACKEND;
    }
    atomic_init(&ctx->refs, 2u);
    ctx->ops = ops;
    ctx->dir = dir;
    ctx->buffer_ms = eff_buf_ms;
    ctx->is_default = is_default;
    atomic_init(&ctx->abandoned_hint, 0u);
    if (!is_default && device_id_len > 0u) {
        memcpy(ctx->device_id, device_id_ptr, device_id_len);
        ctx->device_id[device_id_len] = '\0';
        ctx->device_id_len = device_id_len;
    }

    if (!os_mutex_init(&ctx->mu)) {
        open_ctx_destroy(ctx);
        open_permit_release();
        return BLOOD_AUDIO_ERR_BACKEND;
    }
    ctx->mu_init = true;

    if (!os_cond_init(&ctx->cv)) {
        open_ctx_destroy(ctx);
        open_permit_release();
        return BLOOD_AUDIO_ERR_BACKEND;
    }
    ctx->cv_init = true;

    OsThread thread;
    if (!os_thread_start(&thread, wasapi_worker_entry, ctx)) {
        open_ctx_destroy(ctx);
        open_permit_release();
        return BLOOD_AUDIO_ERR_BACKEND;
    }

    OsWaitResult wr = OS_WAIT_SIGNALED;
    os_mutex_lock(&ctx->mu);
    while (!ctx->open_done) {
        wr = os_cond_wait_until_ms(&ctx->cv, &ctx->mu, deadline_ms);
        if (wr == OS_WAIT_TIMEOUT || wr == OS_WAIT_ERROR) {
            break;
        }
    }
    if (!ctx->open_done) {
        (void)atomic_fetch_add_explicit(&g_orphaned_opens, 1u, memory_order_acq_rel);
        atomic_store_explicit(&ctx->abandoned_hint, 1u, memory_order_release);
        ctx->abandoned = true;
        os_mutex_unlock(&ctx->mu);
        os_thread_detach(&thread);
        open_ctx_unref(ctx);
        return (wr == OS_WAIT_TIMEOUT) ? BLOOD_AUDIO_ERR_TIMEOUT : BLOOD_AUDIO_ERR_BACKEND;
    }

    int32_t status = ctx->status;
    int32_t os_err = ctx->os_error;
    uint64_t done_ms = ctx->done_ms;
    BloodAudioStream *stream = ctx->stream;
    os_mutex_unlock(&ctx->mu);

    if (status != BLOOD_AUDIO_OK || stream == NULL) {
        if (os_thread_join_until_ms(&thread, deadline_ms)) {
            open_permit_release();
        } else {
            exit_orphan_push(&thread);
        }
        open_ctx_unref(ctx);
        if (deadline_ms != BLOOD_AUDIO_TIMEOUT_INFINITE && done_ms > deadline_ms) {
            return BLOOD_AUDIO_ERR_TIMEOUT;
        }
        out->os_error = os_err;
        return (status != BLOOD_AUDIO_OK) ? status : BLOOD_AUDIO_ERR_BACKEND;
    }

    uint32_t sample_rate = stream->sample_rate;
    uint16_t channels = stream->channels;
    uint64_t capacity_frames = stream->ring.cap_frames;
    stream->worker = thread;

    uint64_t handle = 0u;
    int32_t alloc_rc = (deadline_ms != BLOOD_AUDIO_TIMEOUT_INFINITE && done_ms > deadline_ms)
        ? BLOOD_AUDIO_ERR_TIMEOUT
        : blood_audio_table_alloc(table, stream, stream_wake_close, &handle);

    os_mutex_lock(&ctx->mu);
    ctx->start_running = (alloc_rc == BLOOD_AUDIO_OK);
    ctx->caller_released = true;
    os_cond_signal(&ctx->cv);
    if (alloc_rc != BLOOD_AUDIO_OK) {
        while (!ctx->abort_done) {
            OsWaitResult awr = os_cond_wait_until_ms(&ctx->cv, &ctx->mu, deadline_ms);
            if (awr == OS_WAIT_TIMEOUT || awr == OS_WAIT_ERROR) {
                break;
            }
        }
        if (!ctx->abort_done) {
            (void)atomic_fetch_add_explicit(&g_orphaned_opens, 1u, memory_order_acq_rel);
            ctx->abandoned = true;
            os_mutex_unlock(&ctx->mu);
            os_thread_detach(&thread);
            open_ctx_unref(ctx);
            return alloc_rc;
        }
        os_mutex_unlock(&ctx->mu);
        if (os_thread_join_until_ms(&thread, deadline_ms)) {
            open_permit_release();
        } else {
            exit_orphan_push(&thread);
        }
        open_ctx_unref(ctx);
        return alloc_rc;
    }
    os_mutex_unlock(&ctx->mu);
    open_ctx_unref(ctx);
    open_permit_release();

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
        if (atomic_load_explicit(&s->state, memory_order_acquire) ==
            BLOOD_AUDIO_STATE_DISCONNECTED) {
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
            atomic_load_explicit(&s->state, memory_order_acquire) ==
                BLOOD_AUDIO_STATE_DISCONNECTED ||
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
        if (atomic_load_explicit(&s->state, memory_order_acquire) ==
            BLOOD_AUDIO_STATE_DISCONNECTED) {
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
            atomic_load_explicit(&s->state, memory_order_acquire) ==
                BLOOD_AUDIO_STATE_DISCONNECTED ||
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
    return rc;
}

int32_t blood_audio_drain(uint64_t handle, uint64_t timeout_ms) {
    uint64_t deadline_ms = blood_audio_deadline_ms(timeout_ms);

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

    rc = stream_io_lock_until(s, timeout_ms, deadline_ms, true);
    if (rc == BLOOD_AUDIO_ERR_TIMEOUT) {
        if (atomic_load_explicit(&s->state, memory_order_acquire) ==
            BLOOD_AUDIO_STATE_DISCONNECTED) {
            rc = BLOOD_AUDIO_ERR_DISCONNECTED;
        }
        goto release;
    }
    if (rc != BLOOD_AUDIO_OK) {
        goto release;
    }

    for (;;) {
        if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
            rc = BLOOD_AUDIO_ERR_CLOSED;
            break;
        }
        if (atomic_load_explicit(&s->state, memory_order_acquire) ==
            BLOOD_AUDIO_STATE_DISCONNECTED) {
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
            atomic_load_explicit(&s->state, memory_order_acquire) ==
                BLOOD_AUDIO_STATE_DISCONNECTED ||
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
    return rc;
}

int32_t blood_audio_set_paused(uint64_t handle, uint32_t paused) {
    if (paused > 1u) {
        return BLOOD_AUDIO_ERR_INVALID;
    }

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

    if (s->dir != BLOOD_AUDIO_DIR_OUTPUT) {
        rc = BLOOD_AUDIO_ERR_INVALID;
    } else if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
        rc = BLOOD_AUDIO_ERR_CLOSED;
    } else if (atomic_load_explicit(&s->state, memory_order_acquire) ==
               BLOOD_AUDIO_STATE_DISCONNECTED) {
        rc = BLOOD_AUDIO_ERR_DISCONNECTED;
    } else {
        os_mutex_lock(&s->pause_mu);
        uint32_t prev = atomic_exchange_explicit(&s->paused, paused, memory_order_acq_rel);
        os_mutex_unlock(&s->pause_mu);
        if (paused != 0u) {
            os_mutex_lock(&s->io_mu);
            os_cond_broadcast(&s->io_cv);
            os_mutex_unlock(&s->io_mu);
        }
        blood_audio_signal_wake(&s->signal);
        if (prev != paused) {
            rc = os_events_signal_stop(&s->events) ? BLOOD_AUDIO_OK : BLOOD_AUDIO_ERR_BACKEND;
        } else {
            rc = BLOOD_AUDIO_OK;
        }
    }

    blood_audio_table_release(table, slot);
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
    BloodAudioTable *table = table_get(NULL);
    if (table == NULL) {
        return;
    }
    void *payload = NULL;
    BloodAudioSlot *slot = NULL;
    if (blood_audio_table_begin_close(table, handle, &payload, &slot) != BLOOD_AUDIO_OK) {
        return;
    }
    BloodAudioStream *s = (BloodAudioStream *)payload;
    if (os_thread_is_current(&s->worker)) {
        /* Reentrant close from the worker thread: hand off destruction unless already past the
         * epilogue (e.g. a TLS/DLL_THREAD_DETACH callback), in which case quarantine until exit. */
        uint32_t expected = 0u;
        if (atomic_compare_exchange_strong_explicit(
                &s->self_destroy, &expected, 1u, memory_order_acq_rel, memory_order_acquire)) {
            os_thread_detach(&s->worker);
        } else {
            quarantine_push(s);
        }
    } else if (os_thread_join(&s->worker)) {
        stream_destroy(s);
    } else {
        /* Retain handle/stream in intrusive quarantine list instead of freeing while active. */
        quarantine_push(s);
    }
    blood_audio_table_finish_close(table, slot);
    quarantine_reap();
}
