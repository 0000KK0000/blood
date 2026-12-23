/* macOS CoreAudio (AUHAL) + AVFoundation backend for `audio.io.native`
 * (`pkg/audio/io/native/mac/audio_macos.m`).
 *
 * Must be compiled with `-fobjc-arc` and linked against AudioToolbox, AVFoundation, CoreAudio,
 * and CoreFoundation.
 *
 * Hard real-time callback safety:
 * - Both the output render callback (`mac_render_callback`) and input capture callback
 *   (`mac_input_callback`) are plain `static OSStatus` C functions receiving a raw unowned
 *   `BloodAudioStream *`. `BloodAudioStream` holds zero Objective-C object pointers.
 * - Both RT callbacks perform zero Objective-C message sends, zero ARC retain/release calls,
 *   zero `@autoreleasepool` scopes, zero heap allocations, zero mutex locks, and zero blocking
 *   syscalls. They touch only lock-free C11 atomics, the pre-allocated `BloodAudioRing`,
 *   pre-allocated scratch buffers, and `blood_audio_signal_wake` (`semaphore_signal`).
 * - If `AudioOutputUnitStop`, `AudioUnitUninitialize`, or `AudioComponentInstanceDispose` fails
 *   during teardown, callback quiescence is not assumed: `s->closing` is set, listeners are
 *   removed/unregistered, and the stream (plus its ring, signal, and scratch buffers) is
 *   quarantined rather than freed to prevent callback use-after-free.
 *
 * TCC & silence invariants:
 * - Capture checks microphone authorization strictly read-only via
 *   `+[AVCaptureDevice authorizationStatusForMediaType:]` (inside `@autoreleasepool`) before
 *   looking up a device or instantiating any `AudioUnit`. `Denied`, `Restricted`, `NotDetermined`,
 *   and any unknown status return `BLOOD_AUDIO_ERR_PERMISSION` without ever popping a TCC dialog.
 * - Explicit device UIDs are resolved via `kAudioHardwarePropertyTranslateUIDToDevice` and checked
 *   for liveness and direction channel support before instantiating any `AudioUnit`.
 *
 * Concurrency & teardown invariants:
 * - Opens run on a detached POSIX helper thread bounded by `open_timeout_ms` using
 *   `CLOCK_MONOTONIC` + `pthread_cond_timedwait_relative_np` (macOS lacks
 *   `pthread_condattr_setclock`). Abandonment and the absolute deadline are checked before every
 *   blocking CoreAudio phase. A mutex-synchronized `starting` / `abandoned` gate prevents entering
 *   `AudioOutputUnitStart` after a timeout; if a timeout races after the helper has already
 *   committed to entering `AudioOutputUnitStart`, the helper immediately stops and destroys the
 *   unit once it returns. `stream_destroy` stops the unit before potentially blocking listener
 *   removal, and quarantines (with bounded non-RT retry on later opens/closes) any stream whose
 *   stop/uninitialize/dispose fails.
 *   Timed-out opens and timed-out post-`table_alloc` aborts detach without `pthread_cancel` or
 *   unbounded `pthread_join`. An atomic pre-spawn permit counter caps concurrent in-flight plus
 *   orphaned opens at `BLOOD_AUDIO_MAX_ORPHANS` (8).
 * - CoreAudio property listeners (`DeviceIsAlive`, `ServiceRestarted`, `NominalSampleRate`,
 *   `StreamConfiguration`) receive a unique monotonic `uint64_t` token cast to `void *`, resolved
 *   in a static mutex-guarded listener table (`g_listeners`). Listeners never hold `g_listener_mu`
 *   across CoreAudio IPC calls, and `stream_destroy` removes listeners before unregistering the
 *   token (queuing retryable removal failures without retaining the stream pointer).
 * - `write`, `read`, and `drain` share a deadline-aware, close-, disconnect-, and
 *   pause-interruptible leaf serializer (`io_mu` / `io_cv` / `io_busy`) preserving SPSC and
 *   `BloodAudioSignal`'s single-waiter invariant. Pause is level-triggered (matching
 *   `linux/audio_linux.c` and `audio.io`'s contract: `drain` fails `INVALID` while paused).
 * - `drain` waits until both `ring` occupancy and `inflight_app_frames` reach `0`, paired with a
 *   `seq_cst` reading sentinel in `mac_render_callback` so `drain` cannot observe an empty gap
 *   while the final slice is still being copied into `ioData`.
 */
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif

#if !__has_feature(objc_arc)
#error "pkg/audio/io/native/mac/audio_macos.m must be compiled with -fobjc-arc"
#endif

#include "audio_host_abi.h"
#include "audio_ring.h"
#include "audio_signal.h"
#include "audio_table.h"

#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioToolbox.h>
#import <CoreAudio/CoreAudio.h>
#import <CoreFoundation/CoreFoundation.h>

#include <dispatch/dispatch.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

_Static_assert(sizeof(uintptr_t) >= sizeof(uint64_t), "64-bit pointer required for macOS listener token");
_Static_assert(sizeof(OSStatus) == sizeof(int32_t), "OSStatus must be 32-bit signed");

#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 120000
#define BLOOD_AUDIO_ELEMENT_MAIN kAudioObjectPropertyElementMain
#else
#define BLOOD_AUDIO_ELEMENT_MAIN kAudioObjectPropertyElementMaster
#endif

#define BLOOD_AUDIO_DEFAULT_RATE            48000u
#define BLOOD_AUDIO_DEFAULT_OUT_BUF_MS      100u
#define BLOOD_AUDIO_DEFAULT_IN_BUF_MS       2000u
#define BLOOD_AUDIO_DEFAULT_OPEN_MS         5000u
#define BLOOD_AUDIO_MAX_ORPHANS             8u
#define BLOOD_AUDIO_LISTENER_CAP            (BLOOD_AUDIO_MAX_SLOTS + BLOOD_AUDIO_MAX_ORPHANS)
#define BLOOD_AUDIO_MAX_LISTENERS_PER_STR   4u
#define BLOOD_AUDIO_PENDING_REMOVAL_CAP     512u
#define BLOOD_AUDIO_MAX_QUARANTINED         16u
#define BLOOD_AUDIO_LISTENER_MAX_RETRIES    5u
#define BLOOD_AUDIO_LISTENER_RETRY_BASE_MS  15u
#define BLOOD_AUDIO_LISTENER_MAX_WORKERS    8u
#define BLOOD_AUDIO_DEFAULT_SLICE_FRAMES    4096u
#define BLOOD_AUDIO_MIN_SLICE_FRAMES        64u
#define BLOOD_AUDIO_MAX_SLICE_FRAMES        65536u
#define BLOOD_AUDIO_OUT_CHUNK_FRAMES        4096u
#define BLOOD_AUDIO_MAX_STREAM_CFG_BYTES    ((UInt32)1048576u)
#define BLOOD_AUDIO_MAX_CONSEC_RENDER_ERRS  64u
#define BLOOD_AUDIO_INFLIGHT_READING        UINT32_MAX

/* Plain C dispatch table for CoreAudio / AudioToolbox / AVFoundation calls so unit tests can
 * exercise the complete lifecycle, RT callbacks, listeners, and timeouts deterministically. */
typedef struct BloodMacApi {
    AVAuthorizationStatus (*av_audio_auth_status)(void);
    OSStatus (*object_get_data)(
        AudioObjectID inObjectID,
        const AudioObjectPropertyAddress *inAddress,
        UInt32 inQualifierDataSize,
        const void *inQualifierData,
        UInt32 *ioDataSize,
        void *outData);
    OSStatus (*object_get_data_size)(
        AudioObjectID inObjectID,
        const AudioObjectPropertyAddress *inAddress,
        UInt32 inQualifierDataSize,
        const void *inQualifierData,
        UInt32 *outDataSize);
    Boolean (*object_has_property)(
        AudioObjectID inObjectID,
        const AudioObjectPropertyAddress *inAddress);
    OSStatus (*object_add_listener)(
        AudioObjectID inObjectID,
        const AudioObjectPropertyAddress *inAddress,
        AudioObjectPropertyListenerProc inListener,
        void *inClientData);
    OSStatus (*object_remove_listener)(
        AudioObjectID inObjectID,
        const AudioObjectPropertyAddress *inAddress,
        AudioObjectPropertyListenerProc inListener,
        void *inClientData);
    AudioComponent (*comp_find_next)(
        AudioComponent inComponent,
        const AudioComponentDescription *inDesc);
    OSStatus (*comp_instance_new)(
        AudioComponent inComponent,
        AudioComponentInstance *outInstance);
    OSStatus (*comp_instance_dispose)(AudioComponentInstance inInstance);
    OSStatus (*unit_set_property)(
        AudioUnit inUnit,
        AudioUnitPropertyID inID,
        AudioUnitScope inScope,
        AudioUnitElement inElement,
        const void *inData,
        UInt32 inDataSize);
    OSStatus (*unit_get_property)(
        AudioUnit inUnit,
        AudioUnitPropertyID inID,
        AudioUnitScope inScope,
        AudioUnitElement inElement,
        void *outData,
        UInt32 *ioDataSize);
    OSStatus (*unit_initialize)(AudioUnit inUnit);
    OSStatus (*unit_uninitialize)(AudioUnit inUnit);
    OSStatus (*unit_start)(AudioUnit inUnit);
    OSStatus (*unit_stop)(AudioUnit inUnit);
    OSStatus (*unit_render)(
        AudioUnit inUnit,
        AudioUnitRenderActionFlags *ioActionFlags,
        const AudioTimeStamp *inTimeStamp,
        UInt32 inOutputBusNumber,
        UInt32 inNumberFrames,
        AudioBufferList *ioData);
} BloodMacApi;

/* Read-only TCC status query; never prompts the user for microphone access. */
static AVAuthorizationStatus mac_default_av_auth_status(void) {
    @autoreleasepool {
        return [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio];
    }
}

static const BloodMacApi *mac_default_api(void) {
    static const BloodMacApi k_default = {
        .av_audio_auth_status = mac_default_av_auth_status,
        .object_get_data = AudioObjectGetPropertyData,
        .object_get_data_size = AudioObjectGetPropertyDataSize,
        .object_has_property = AudioObjectHasProperty,
        .object_add_listener = AudioObjectAddPropertyListener,
        .object_remove_listener = AudioObjectRemovePropertyListener,
        .comp_find_next = AudioComponentFindNext,
        .comp_instance_new = AudioComponentInstanceNew,
        .comp_instance_dispose = AudioComponentInstanceDispose,
        .unit_set_property = AudioUnitSetProperty,
        .unit_get_property = AudioUnitGetProperty,
        .unit_initialize = AudioUnitInitialize,
        .unit_uninitialize = AudioUnitUninitialize,
        .unit_start = AudioOutputUnitStart,
        .unit_stop = AudioOutputUnitStop,
        .unit_render = AudioUnitRender,
    };
    return &k_default;
}

static int32_t map_av_auth_status(AVAuthorizationStatus auth_status) {
    if (auth_status == AVAuthorizationStatusAuthorized) {
        return BLOOD_AUDIO_OK;
    }
    /* Denied, Restricted, NotDetermined (never prompt), and unknown values fail closed. */
    return BLOOD_AUDIO_ERR_PERMISSION;
}

static int32_t map_osstatus(OSStatus os_st, bool in_format, bool in_stream, bool is_default) {
    if (os_st == noErr) {
        return BLOOD_AUDIO_OK;
    }
    switch (os_st) {
        case kAudioHardwareBadDeviceError:
        case kAudioHardwareBadObjectError:
        case kAudioHardwareBadStreamError:
            if (in_stream) {
                return BLOOD_AUDIO_ERR_DISCONNECTED;
            }
            return is_default ? BLOOD_AUDIO_ERR_NO_DEVICE : BLOOD_AUDIO_ERR_NOT_FOUND;
        case kAudioHardwareNotRunningError:
            return in_stream ? BLOOD_AUDIO_ERR_DISCONNECTED : BLOOD_AUDIO_ERR_BACKEND;
        case kAudioHardwareIllegalOperationError:
            return in_stream ? BLOOD_AUDIO_ERR_DISCONNECTED : BLOOD_AUDIO_ERR_INVALID;
        case kAudioHardwareUnknownPropertyError:
        case kAudioHardwareUnsupportedOperationError:
        case kAudioUnitErr_InvalidProperty:
        case kAudioUnitErr_PropertyNotWritable:
        case kAudio_UnimplementedError:
            return in_format ? BLOOD_AUDIO_ERR_FORMAT : BLOOD_AUDIO_ERR_UNSUPPORTED;
        case kAudioHardwareBadPropertySizeError:
        case kAudioUnitErr_InvalidParameter:
        case kAudioUnitErr_InvalidScope:
        case kAudioUnitErr_InvalidElement:
        case kAudioUnitErr_TooManyFramesToProcess:
        case kAudioUnitErr_InvalidOfflineRender:
            return BLOOD_AUDIO_ERR_INVALID;
        case kAudioUnitErr_InvalidPropertyValue:
        case kAudio_ParamError:
            return in_format ? BLOOD_AUDIO_ERR_FORMAT : BLOOD_AUDIO_ERR_INVALID;
        case kAudioDeviceUnsupportedFormatError:
        case kAudioUnitErr_FormatNotSupported:
            return BLOOD_AUDIO_ERR_FORMAT;
        case kAudioDevicePermissionsError: /* CoreAudio '!hog': device locked exclusively. */
        case kAudioHardwareNotReadyError:
        case kAudioUnitErr_CannotDoInCurrentContext:
            return BLOOD_AUDIO_ERR_BUSY;
        case kAudioComponentErr_NotPermitted:
        case kAudio_FilePermissionError:
        case kAudioUnitErr_Unauthorized:
            return BLOOD_AUDIO_ERR_PERMISSION;
        case kAudioUnitErr_NoConnection:
            return BLOOD_AUDIO_ERR_DISCONNECTED;
        case kAudio_FileNotFoundError:
            return BLOOD_AUDIO_ERR_NOT_FOUND;
        case kAudioUnitErr_FailedInitialization:
        case kAudioUnitErr_Uninitialized:
        case kAudio_MemFullError:
        default:
            return BLOOD_AUDIO_ERR_BACKEND;
    }
}

/* Narrow allowlist of transient render errors; all other errors (including unauthorized,
 * invalid scope/element, bad device, no connection, uninitialized) disconnect immediately so
 * blocked readers can never hang forever. */
static bool is_transient_render_osstatus(OSStatus os_st) {
    return os_st == kAudioUnitErr_CannotDoInCurrentContext ||
           os_st == kAudioHardwareNotReadyError ||
           os_st == kAudioUnitErr_TooManyFramesToProcess;
}

static bool is_fatal_device_osstatus(OSStatus os_st) {
    switch (os_st) {
        case kAudioHardwareBadDeviceError:
        case kAudioHardwareBadObjectError:
        case kAudioHardwareBadStreamError:
        case kAudioHardwareNotRunningError:
        case kAudioHardwareIllegalOperationError:
        case kAudioDeviceUnsupportedFormatError:
            return true;
        default:
            return false;
    }
}

static bool is_gone_object_osstatus(OSStatus os_st) {
    return os_st == kAudioHardwareBadObjectError ||
           os_st == kAudioHardwareBadDeviceError ||
           os_st == kAudioHardwareBadStreamError ||
           os_st == kAudioHardwareUnknownPropertyError;
}

static bool is_retryable_format_osstatus(OSStatus os_st) {
    return os_st == kAudioUnitErr_FormatNotSupported ||
           os_st == kAudioDeviceUnsupportedFormatError ||
           os_st == kAudioUnitErr_InvalidPropertyValue ||
           os_st == kAudio_ParamError;
}

static int cancel_disable(void) {
    int old_state = PTHREAD_CANCEL_ENABLE;
    (void)pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_state);
    return old_state;
}

static void cancel_restore(int old_state) {
    int ignored = 0;
    (void)pthread_setcancelstate(old_state, &ignored);
}

static uint64_t now_monotonic_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    uint64_t sec = (ts.tv_sec > 0) ? (uint64_t)ts.tv_sec : 0u;
    uint64_t nsec = (ts.tv_nsec > 0) ? (uint64_t)ts.tv_nsec : 0u;
    if (sec > UINT64_MAX / 1000000000u) {
        return UINT64_MAX - 1u;
    }
    uint64_t base = sec * 1000000000u;
    if (nsec >= (UINT64_MAX - 1u) - base) {
        return UINT64_MAX - 1u;
    }
    return base + nsec;
}

static bool deadline_expired(const _Atomic uint32_t *abandoned_flag, uint64_t deadline_ns) {
    if (abandoned_flag != NULL &&
        atomic_load_explicit(abandoned_flag, memory_order_acquire) != 0u) {
        return true;
    }
    return deadline_ns != UINT64_MAX && now_monotonic_ns() >= deadline_ns;
}

/* Computes an absolute `CLOCK_MONOTONIC` nanosecond deadline. `UINT64_MAX` is reserved for
 * `BLOOD_AUDIO_TIMEOUT_INFINITE`; finite deadlines saturate at `UINT64_MAX - 1`. */
static uint64_t deadline_ns_from_ms(uint64_t timeout_ms) {
    if (timeout_ms == BLOOD_AUDIO_TIMEOUT_INFINITE) {
        return UINT64_MAX;
    }
    uint64_t now = now_monotonic_ns();
    if (timeout_ms >= (UINT64_MAX - 1u) / 1000000u) {
        return UINT64_MAX - 1u;
    }
    uint64_t add = timeout_ms * 1000000u;
    if (add >= (UINT64_MAX - 1u) - now) {
        return UINT64_MAX - 1u;
    }
    return now + add;
}

/* Monotonic condvar wait using Darwin's `pthread_cond_timedwait_relative_np` so wall-clock jumps
 * cannot stall or prematurely expire waits. Caller must hold `mu`. */
static int cond_timedwait_until_ns(pthread_cond_t *cv, pthread_mutex_t *mu, uint64_t deadline_ns) {
    if (deadline_ns == UINT64_MAX) {
        return pthread_cond_wait(cv, mu);
    }
    uint64_t now = now_monotonic_ns();
    if (now >= deadline_ns) {
        return ETIMEDOUT;
    }
    uint64_t rem = deadline_ns - now;
    uint64_t sec = rem / 1000000000u;
    uint64_t nsec = rem % 1000000000u;
    bool clamped = false;
    if (sec > 3600u) {
        sec = 3600u;
        nsec = 0u;
        clamped = true;
    }
    struct timespec rel;
    rel.tv_sec = (time_t)sec;
    rel.tv_nsec = (long)nsec;
    int wrc = pthread_cond_timedwait_relative_np(cv, mu, &rel);
    if (wrc == ETIMEDOUT && (clamped || now_monotonic_ns() < deadline_ns)) {
        return 0;
    }
    return wrc;
}

/* Global generational handle table (initialized once via `pthread_once`). */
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

/* Pre-spawn permit cap: counts in-flight plus orphaned (detached) opens so simultaneous timed-out
 * opens can never exceed `BLOOD_AUDIO_MAX_ORPHANS` detached helper threads. */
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
typedef const BloodMacApi *(*BloodAudioMacApiProviderFn)(void);
static pthread_mutex_t            g_test_api_mu = PTHREAD_MUTEX_INITIALIZER;
static BloodAudioMacApiProviderFn g_test_api_provider = NULL;

void blood_audio_mac_test_set_api(BloodAudioMacApiProviderFn provider);
const BloodMacApi *blood_audio_mac_test_default_api(void);
uint32_t blood_audio_mac_test_orphan_count(void);
uint32_t blood_audio_mac_test_permit_count(void);
int32_t blood_audio_mac_test_map_osstatus(OSStatus os_st, bool in_format, bool in_stream, bool is_default);
int32_t blood_audio_mac_test_map_av_auth(AVAuthorizationStatus auth_status);
uint32_t blood_audio_mac_test_listener_count(void);
uint32_t blood_audio_mac_test_pending_removal_count(void);
uint32_t blood_audio_mac_test_quarantine_count(void);
void blood_audio_mac_test_reset_quarantine(void);

void blood_audio_mac_test_set_api(BloodAudioMacApiProviderFn provider) {
    (void)pthread_mutex_lock(&g_test_api_mu);
    g_test_api_provider = provider;
    (void)pthread_mutex_unlock(&g_test_api_mu);
}

const BloodMacApi *blood_audio_mac_test_default_api(void) {
    return mac_default_api();
}

uint32_t blood_audio_mac_test_orphan_count(void) {
    return atomic_load_explicit(&g_orphaned_opens, memory_order_acquire);
}

uint32_t blood_audio_mac_test_permit_count(void) {
    return atomic_load_explicit(&g_open_permits, memory_order_acquire);
}

int32_t blood_audio_mac_test_map_osstatus(OSStatus os_st, bool in_format, bool in_stream, bool is_default) {
    return map_osstatus(os_st, in_format, in_stream, is_default);
}

int32_t blood_audio_mac_test_map_av_auth(AVAuthorizationStatus auth_status) {
    return map_av_auth_status(auth_status);
}
#endif

/* Returns false (failing closed) when a test hook provider returns NULL, or in hook builds when
 * no provider is installed at all (tests must pass an explicit provider — including
 * `blood_audio_mac_test_default_api` only when deliberately exercising CoreAudio). */
static bool mac_get_api(BloodMacApi *out) {
#ifdef BLOOD_AUDIO_TEST_HOOKS
    (void)pthread_mutex_lock(&g_test_api_mu);
    BloodAudioMacApiProviderFn provider = g_test_api_provider;
    (void)pthread_mutex_unlock(&g_test_api_mu);
    if (provider == NULL) {
        return false;
    }
    const BloodMacApi *api = provider();
    if (api == NULL) {
        return false;
    }
    *out = *api;
    return true;
#else
    *out = *mac_default_api();
    return true;
#endif
}

/* Full byte-offset element accessor for variable-length external `AudioBufferList` storage
 * (CoreAudio declares `mBuffers[1]`). Caller must verify backing storage covers `idx + 1`
 * entries. */
static inline AudioBuffer *abl_buffer_at(AudioBufferList *list, uint32_t idx) {
    size_t off = offsetof(AudioBufferList, mBuffers) + (size_t)idx * sizeof(AudioBuffer);
    return (AudioBuffer *)(void *)((unsigned char *)list + off);
}

/* Owned 32-plane ABL-compatible storage declaring the full `AudioBuffer` array explicitly. */
typedef struct BloodAudioBufferList32 {
    UInt32      mNumberBuffers;
    AudioBuffer mBuffers[BLOOD_AUDIO_MAX_CHANNELS];
} BloodAudioBufferList32;

typedef union BloodAudioBufferListStorage {
    AudioBufferList        abl;
    BloodAudioBufferList32 list32;
} BloodAudioBufferListStorage;

_Static_assert(
    offsetof(BloodAudioBufferList32, mBuffers) == offsetof(AudioBufferList, mBuffers),
    "abl32 mBuffers offset");
_Static_assert(
    _Alignof(BloodAudioBufferList32) == _Alignof(AudioBufferList),
    "abl32 alignment");
_Static_assert(
    sizeof(BloodAudioBufferListStorage) >=
        offsetof(AudioBufferList, mBuffers) + BLOOD_AUDIO_MAX_CHANNELS * sizeof(AudioBuffer),
    "abl storage size");

/* Stream struct — contains NO Objective-C object pointers, and embeds 64-byte aligned
 * `BloodAudioRing` and `BloodAudioSignal`. MUST be allocated via `posix_memalign(..., 64, ...)`. */
typedef struct BloodAudioStream {
    BloodAudioRing              ring;
    BloodAudioSignal            signal;
    BloodMacApi                 api;
    BloodAudioBufferListStorage in_abl;

    AudioUnit                   unit;
    AudioDeviceID               device_id;
    uint32_t                    dir;
    uint32_t                    sample_rate;
    uint32_t                    hw_sample_rate;
    uint32_t                    hw_channels;
    uint32_t                    max_frames_per_slice;
    uint32_t                    out_scratch_frames;
    uint32_t                    consec_render_errs; /* RT-input-callback thread only */
    uint16_t                    channels;
    bool                        has_hw_sample_rate;
    bool                        out_non_interleaved;
    bool                        in_non_interleaved;
    bool                        ring_init;
    bool                        signal_init;
    bool                        io_mu_init;
    bool                        io_cv_init;
    bool                        io_busy;
    bool                        unit_initialized;
    bool                        unit_start_attempted;
    bool                        need_stop;
    bool                        need_uninit;
    bool                        need_dispose;
    bool                        listener_registered;
    bool                        listener_alive_added;
    bool                        listener_restart_added;
    bool                        listener_rate_added;
    bool                        listener_cfg_added;
    uint32_t                    listener_idx;
    uint64_t                    listener_token;

    float                      *in_scratch;
    float                      *in_planar_scratch;
    float                      *out_scratch;

    struct BloodAudioStream    *quarantine_next;

    /* Leaf lock (never held across blocking waits or touched by RT callbacks) providing
     * deadline-aware, close-, disconnect-, and pause-interruptible serialization of
     * `write`/`read`/`drain`. */
    pthread_mutex_t             io_mu;
    pthread_cond_t              io_cv;

    _Alignas(64) _Atomic uint32_t closing;
    _Atomic uint32_t              paused;
    _Atomic uint32_t              state;
    _Atomic uint32_t              inflight_app_frames;
} BloodAudioStream;

_Static_assert(_Alignof(BloodAudioStream) >= 64u, "BloodAudioStream must be 64-byte aligned");

/* Quarantine list for streams whose AudioUnit teardown failed (prevents callback UAF). */
static pthread_mutex_t   g_quarantine_mu = PTHREAD_MUTEX_INITIALIZER;
static BloodAudioStream *g_quarantine_head = NULL;
static uint32_t          g_quarantine_count = 0u;
static uint32_t          g_quarantine_in_flight = 0u;

static void stream_free_storage(BloodAudioStream *s) {
    if (s == NULL) {
        return;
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
    free(s->in_scratch);
    free(s->in_planar_scratch);
    free(s->out_scratch);
    free(s);
}

static void stream_quarantine(BloodAudioStream *s) {
    (void)pthread_mutex_lock(&g_quarantine_mu);
    s->quarantine_next = g_quarantine_head;
    g_quarantine_head = s;
    g_quarantine_count++;
    (void)pthread_mutex_unlock(&g_quarantine_mu);
}

static uint32_t quarantine_count_get(void) {
    (void)pthread_mutex_lock(&g_quarantine_mu);
    uint32_t n = g_quarantine_count + g_quarantine_in_flight;
    (void)pthread_mutex_unlock(&g_quarantine_mu);
    return n;
}

static void quarantine_requeue_list(BloodAudioStream *head) {
    if (head == NULL) {
        return;
    }
    BloodAudioStream *tail = head;
    uint32_t rem = 1u;
    while (tail->quarantine_next != NULL) {
        tail = tail->quarantine_next;
        rem++;
    }
    (void)pthread_mutex_lock(&g_quarantine_mu);
    tail->quarantine_next = g_quarantine_head;
    g_quarantine_head = head;
    g_quarantine_count += rem;
    g_quarantine_in_flight -= rem;
    (void)pthread_mutex_unlock(&g_quarantine_mu);
}

/* Attempts one non-RT teardown retry pass for quarantined streams, checking expiry before EVERY
 * teardown phase and requeuing untouched or partially processed streams with remaining `need_*`
 * flags preserved. Never holds `g_quarantine_mu` across CoreAudio calls; detached entries remain
 * in `g_quarantine_in_flight` until freed or requeued so concurrent opens cannot bypass the cap. */
static void quarantine_drain_until(const _Atomic uint32_t *abandoned_flag, uint64_t deadline_ns) {
    if (deadline_expired(abandoned_flag, deadline_ns)) {
        return;
    }
    (void)pthread_mutex_lock(&g_quarantine_mu);
    BloodAudioStream *cur = g_quarantine_head;
    g_quarantine_head = NULL;
    g_quarantine_in_flight += g_quarantine_count;
    g_quarantine_count = 0u;
    (void)pthread_mutex_unlock(&g_quarantine_mu);

    while (cur != NULL) {
        BloodAudioStream *next = cur->quarantine_next;
        bool ok = true;
        if (cur->need_stop) {
            if (deadline_expired(abandoned_flag, deadline_ns)) {
                quarantine_requeue_list(cur);
                return;
            }
            if (cur->api.unit_stop(cur->unit) == noErr) {
                cur->need_stop = false;
                cur->unit_start_attempted = false;
            } else {
                ok = false;
            }
        }
        if (ok && cur->need_uninit) {
            if (deadline_expired(abandoned_flag, deadline_ns)) {
                quarantine_requeue_list(cur);
                return;
            }
            if (cur->api.unit_uninitialize(cur->unit) == noErr) {
                cur->need_uninit = false;
                cur->unit_initialized = false;
            } else {
                ok = false;
            }
        }
        if (ok && cur->need_dispose) {
            if (deadline_expired(abandoned_flag, deadline_ns)) {
                quarantine_requeue_list(cur);
                return;
            }
            if (cur->api.comp_instance_dispose(cur->unit) == noErr) {
                cur->need_dispose = false;
                cur->unit = NULL;
            } else {
                ok = false;
            }
        }
        cur->quarantine_next = NULL;
        if (ok) {
            stream_free_storage(cur);
            (void)pthread_mutex_lock(&g_quarantine_mu);
            g_quarantine_in_flight--;
            (void)pthread_mutex_unlock(&g_quarantine_mu);
        } else {
            quarantine_requeue_list(cur);
        }
        cur = next;
    }
}

#ifdef BLOOD_AUDIO_TEST_HOOKS
uint32_t blood_audio_mac_test_quarantine_count(void) {
    return quarantine_count_get();
}

/* Only call from tests after all mock callback threads referencing quarantined streams have joined. */
void blood_audio_mac_test_reset_quarantine(void) {
    (void)pthread_mutex_lock(&g_quarantine_mu);
    BloodAudioStream *cur = g_quarantine_head;
    g_quarantine_head = NULL;
    g_quarantine_count = 0u;
    (void)pthread_mutex_unlock(&g_quarantine_mu);
    while (cur != NULL) {
        BloodAudioStream *next = cur->quarantine_next;
        stream_free_storage(cur);
        cur = next;
    }
}
#endif

/* Static token-indexed table shielding CoreAudio property listeners from UAF after `close()`,
 * plus a bounded retry queue for failed `AudioObjectRemovePropertyListener` calls (holding no
 * stream pointers). Lock order: `g_listener_mu` -> `io_mu` (never call CoreAudio IPC or acquire
 * `table->mu` while holding `g_listener_mu`). */
#define BLOOD_LISTENER_PROP_ALIVE 0u
#define BLOOD_LISTENER_PROP_RATE  1u
#define BLOOD_LISTENER_PROP_CFG   2u
#define BLOOD_LISTENER_PROP_COUNT 3u

#define BLOOD_LISTENER_BIT_ALIVE (1u << BLOOD_LISTENER_PROP_ALIVE)
#define BLOOD_LISTENER_BIT_RATE  (1u << BLOOD_LISTENER_PROP_RATE)
#define BLOOD_LISTENER_BIT_CFG   (1u << BLOOD_LISTENER_PROP_CFG)

typedef struct BloodListenerEntry {
    uint64_t          token; /* 0 = free; monotonic non-zero token otherwise */
    BloodAudioStream *stream;
    uint8_t           attempts[BLOOD_LISTENER_PROP_COUNT];
    uint64_t          next_due_ns[BLOOD_LISTENER_PROP_COUNT]; /* 0 = idle / no pending retry */
    uint32_t          pending_run_mask; /* claimed by timer handler for async worker */
    uint32_t          deferred_mask;
    bool              evaluating;
} BloodListenerEntry;

typedef struct BloodPendingRemoval {
    bool                       in_use;
    OSStatus                 (*remove_fn)(
        AudioObjectID, const AudioObjectPropertyAddress *, AudioObjectPropertyListenerProc, void *);
    AudioObjectID              obj;
    AudioObjectPropertyAddress addr;
    uint64_t                   token;
} BloodPendingRemoval;

static pthread_mutex_t     g_listener_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t            g_listener_next_token = 1u;
static BloodListenerEntry  g_listeners[BLOOD_AUDIO_LISTENER_CAP];
static BloodPendingRemoval g_pending_removals[BLOOD_AUDIO_PENDING_REMOVAL_CAP];
static uint32_t            g_pending_in_flight = 0u;
static dispatch_source_t   g_retry_timer = NULL;
static uint64_t            g_retry_armed_due_ns = 0u;
static uint32_t            g_retry_workers_active = 0u;

static void listener_reschedule_timer_locked(uint64_t now_ns);

static OSStatus mac_property_listener(
    AudioObjectID inObjectID,
    UInt32 inNumberAddresses,
    const AudioObjectPropertyAddress *inAddresses,
    void *inClientData);

#ifdef BLOOD_AUDIO_TEST_HOOKS
uint32_t blood_audio_mac_test_listener_count(void) {
    uint32_t count = 0u;
    (void)pthread_mutex_lock(&g_listener_mu);
    for (uint32_t i = 0u; i < BLOOD_AUDIO_LISTENER_CAP; i++) {
        if (g_listeners[i].token != 0u) {
            count++;
        }
    }
    (void)pthread_mutex_unlock(&g_listener_mu);
    return count;
}

uint32_t blood_audio_mac_test_pending_removal_count(void) {
    uint32_t count = 0u;
    (void)pthread_mutex_lock(&g_listener_mu);
    for (uint32_t i = 0u; i < BLOOD_AUDIO_PENDING_REMOVAL_CAP; i++) {
        if (g_pending_removals[i].in_use) {
            count++;
        }
    }
    count += g_pending_in_flight;
    (void)pthread_mutex_unlock(&g_listener_mu);
    return count;
}
#endif

static void pending_removal_insert_locked(
    OSStatus (*remove_fn)(
        AudioObjectID, const AudioObjectPropertyAddress *, AudioObjectPropertyListenerProc, void *),
    AudioObjectID obj,
    AudioObjectPropertyAddress addr,
    uint64_t token
) {
    for (uint32_t i = 0u; i < BLOOD_AUDIO_PENDING_REMOVAL_CAP; i++) {
        if (!g_pending_removals[i].in_use) {
            g_pending_removals[i].in_use = true;
            g_pending_removals[i].remove_fn = remove_fn;
            g_pending_removals[i].obj = obj;
            g_pending_removals[i].addr = addr;
            g_pending_removals[i].token = token;
            return;
        }
    }
}

static void pending_removal_enqueue(
    OSStatus (*remove_fn)(
        AudioObjectID, const AudioObjectPropertyAddress *, AudioObjectPropertyListenerProc, void *),
    AudioObjectID obj,
    AudioObjectPropertyAddress addr,
    uint64_t token
) {
    if (remove_fn == NULL || token == 0u) {
        return;
    }
    (void)pthread_mutex_lock(&g_listener_mu);
    pending_removal_insert_locked(remove_fn, obj, addr, token);
    (void)pthread_mutex_unlock(&g_listener_mu);
}

static void pending_removals_drain_until(
    const _Atomic uint32_t *abandoned_flag, uint64_t deadline_ns
) {
    if (deadline_expired(abandoned_flag, deadline_ns)) {
        return;
    }
    BloodPendingRemoval snap[BLOOD_AUDIO_PENDING_REMOVAL_CAP];
    uint32_t count = 0u;
    (void)pthread_mutex_lock(&g_listener_mu);
    for (uint32_t i = 0u; i < BLOOD_AUDIO_PENDING_REMOVAL_CAP; i++) {
        if (g_pending_removals[i].in_use) {
            snap[count++] = g_pending_removals[i];
            g_pending_removals[i].in_use = false;
        }
    }
    /* Keep snapshotted entries reserved in `g_pending_in_flight` while retrying without holding
     * `g_listener_mu` so concurrent `listener_register` calls cannot bypass backpressure. */
    g_pending_in_flight += count;
    (void)pthread_mutex_unlock(&g_listener_mu);

    if (count == 0u) {
        return;
    }

    for (uint32_t i = 0u; i < count; i++) {
        if (deadline_expired(abandoned_flag, deadline_ns)) {
            uint32_t rem = count - i;
            (void)pthread_mutex_lock(&g_listener_mu);
            for (uint32_t j = i; j < count; j++) {
                pending_removal_insert_locked(
                    snap[j].remove_fn, snap[j].obj, snap[j].addr, snap[j].token);
            }
            g_pending_in_flight -= rem;
            (void)pthread_mutex_unlock(&g_listener_mu);
            return;
        }
        OSStatus os_st = snap[i].remove_fn(
            snap[i].obj, &snap[i].addr, mac_property_listener, (void *)(uintptr_t)snap[i].token);
        bool keep = (os_st != noErr && !is_gone_object_osstatus(os_st));
        (void)pthread_mutex_lock(&g_listener_mu);
        if (keep) {
            pending_removal_insert_locked(snap[i].remove_fn, snap[i].obj, snap[i].addr, snap[i].token);
        }
        g_pending_in_flight--;
        (void)pthread_mutex_unlock(&g_listener_mu);
    }
}

static bool listener_register(BloodAudioStream *s, uint32_t *out_idx, uint64_t *out_token) {
    bool ok = false;
    (void)pthread_mutex_lock(&g_listener_mu);
    uint32_t active = 0u;
    uint32_t free_idx = BLOOD_AUDIO_LISTENER_CAP;
    for (uint32_t i = 0u; i < BLOOD_AUDIO_LISTENER_CAP; i++) {
        if (g_listeners[i].token != 0u) {
            active++;
        } else if (free_idx == BLOOD_AUDIO_LISTENER_CAP) {
            free_idx = i;
        }
    }
    uint32_t pending = 0u;
    for (uint32_t i = 0u; i < BLOOD_AUDIO_PENDING_REMOVAL_CAP; i++) {
        if (g_pending_removals[i].in_use) {
            pending++;
        }
    }
    /* Reserve worst-case retry removal slots for pending, in-flight, active, and this new stream
     * so `pending_removal_enqueue` can never silently discard a failed removal. */
    uint32_t needed = pending + g_pending_in_flight +
                      (active + 1u) * BLOOD_AUDIO_MAX_LISTENERS_PER_STR;
    if (free_idx < BLOOD_AUDIO_LISTENER_CAP && needed <= BLOOD_AUDIO_PENDING_REMOVAL_CAP) {
        uint64_t tok = g_listener_next_token++;
        if (tok == 0u) {
            tok = g_listener_next_token++;
        }
        memset(&g_listeners[free_idx], 0, sizeof(g_listeners[free_idx]));
        g_listeners[free_idx].token = tok;
        g_listeners[free_idx].stream = s;
        *out_idx = free_idx;
        *out_token = tok;
        ok = true;
    }
    (void)pthread_mutex_unlock(&g_listener_mu);
    return ok;
}

static void listener_unregister(uint32_t idx, uint64_t token) {
    if (idx >= BLOOD_AUDIO_LISTENER_CAP || token == 0u) {
        return;
    }
    (void)pthread_mutex_lock(&g_listener_mu);
    if (g_listeners[idx].token == token) {
        memset(&g_listeners[idx], 0, sizeof(g_listeners[idx]));
        listener_reschedule_timer_locked(now_monotonic_ns());
    }
    (void)pthread_mutex_unlock(&g_listener_mu);
}

/* RT-safe disconnect notification: never acquires any mutex (only atomic store + signal wake). */
static void stream_mark_disconnected_rt(BloodAudioStream *s) {
    atomic_store_explicit(&s->state, BLOOD_AUDIO_STATE_DISCONNECTED, memory_order_release);
    blood_audio_signal_wake(&s->signal);
}

/* Non-RT disconnect notification (safe under `g_listener_mu` since `io_mu` is a strict leaf). */
static void stream_mark_disconnected_non_rt(BloodAudioStream *s) {
    atomic_store_explicit(&s->state, BLOOD_AUDIO_STATE_DISCONNECTED, memory_order_release);
    if (s->io_mu_init && s->io_cv_init) {
        (void)pthread_mutex_lock(&s->io_mu);
        (void)pthread_cond_broadcast(&s->io_cv);
        (void)pthread_mutex_unlock(&s->io_mu);
    }
    blood_audio_signal_wake(&s->signal);
}

static AudioObjectPropertyScope scope_for_dir(uint32_t dir) {
    return (dir == BLOOD_AUDIO_DIR_OUTPUT)
        ? kAudioObjectPropertyScopeOutput
        : kAudioObjectPropertyScopeInput;
}

static OSStatus query_device_channels(
    const BloodMacApi *api,
    AudioDeviceID dev_id,
    AudioObjectPropertyScope scope,
    uint32_t *out_channels,
    const _Atomic uint32_t *abandoned_flag,
    uint64_t deadline_ns,
    bool *out_expired
) {
    *out_channels = 0u;
    if (out_expired != NULL) {
        *out_expired = false;
    }
    AudioObjectPropertyAddress addr = {
        .mSelector = kAudioDevicePropertyStreamConfiguration,
        .mScope = scope,
        .mElement = BLOOD_AUDIO_ELEMENT_MAIN,
    };
    UInt32 data_size = 0u;
    OSStatus os_st = api->object_get_data_size(dev_id, &addr, 0u, NULL, &data_size);
    if (os_st != noErr) {
        return os_st;
    }
    if (deadline_expired(abandoned_flag, deadline_ns)) {
        if (out_expired != NULL) {
            *out_expired = true;
        }
        return kAudioHardwareNotReadyError;
    }
    if (data_size == 0u) {
        return noErr;
    }
    if ((size_t)data_size < offsetof(AudioBufferList, mBuffers) ||
        data_size > BLOOD_AUDIO_MAX_STREAM_CFG_BYTES) {
        return kAudioHardwareBadPropertySizeError;
    }
    AudioBufferList *list = (AudioBufferList *)calloc(1u, (size_t)data_size);
    if (list == NULL) {
        return kAudio_MemFullError;
    }
    UInt32 actual_size = data_size;
    os_st = api->object_get_data(dev_id, &addr, 0u, NULL, &actual_size, list);
    if (os_st != noErr) {
        free(list);
        return os_st;
    }
    if (actual_size > data_size) {
        free(list);
        return kAudioHardwareBadPropertySizeError;
    }
    if (actual_size == 0u) {
        free(list);
        return noErr;
    }
    if ((size_t)actual_size < offsetof(AudioBufferList, mBuffers)) {
        free(list);
        return kAudioHardwareBadPropertySizeError;
    }
    size_t max_bufs =
        ((size_t)actual_size - offsetof(AudioBufferList, mBuffers)) / sizeof(AudioBuffer);
    if ((size_t)list->mNumberBuffers > max_bufs) {
        free(list);
        return kAudioHardwareBadPropertySizeError;
    }
    uint32_t total = 0u;
    for (uint32_t i = 0u; i < list->mNumberBuffers; i++) {
        UInt32 ch = abl_buffer_at(list, i)->mNumberChannels;
        if (ch > UINT32_MAX - total) {
            total = UINT32_MAX;
            break;
        }
        total += ch;
    }
    free(list);
    *out_channels = total;
    return noErr;
}

static OSStatus query_device_nominal_rate(
    const BloodMacApi *api,
    AudioDeviceID dev_id,
    uint32_t *out_rate
) {
    *out_rate = 0u;
    AudioObjectPropertyAddress addr = {
        .mSelector = kAudioDevicePropertyNominalSampleRate,
        .mScope = kAudioObjectPropertyScopeGlobal,
        .mElement = BLOOD_AUDIO_ELEMENT_MAIN,
    };
    Float64 rate_f = 0.0;
    UInt32 sz = (UInt32)sizeof(rate_f);
    OSStatus os_st = api->object_get_data(dev_id, &addr, 0u, NULL, &sz, &rate_f);
    if (os_st != noErr) {
        return os_st;
    }
    if (sz != (UInt32)sizeof(rate_f) || !isfinite(rate_f) ||
        rate_f < (double)BLOOD_AUDIO_MIN_RATE || rate_f > (double)BLOOD_AUDIO_MAX_RATE) {
        return kAudioDeviceUnsupportedFormatError;
    }
    long long rounded = llround(rate_f);
    if (rounded < (long long)BLOOD_AUDIO_MIN_RATE || rounded > (long long)BLOOD_AUDIO_MAX_RATE) {
        return kAudioDeviceUnsupportedFormatError;
    }
    *out_rate = (uint32_t)rounded;
    return noErr;
}

static BloodListenerEntry *listener_entry_locked(uint64_t token) {
    if (token == 0u) {
        return NULL;
    }
    for (uint32_t i = 0u; i < BLOOD_AUDIO_LISTENER_CAP; i++) {
        if (g_listeners[i].token == token) {
            return &g_listeners[i];
        }
    }
    return NULL;
}

static void listener_retry_cb(void *ctx_ptr);

/* Programs the single process-wide reschedulable GCD timer source to the earliest pending retry
 * deadline across all active non-evaluating listener entries (or disarms it when none remain).
 * Using one `dispatch_source_t` with `dispatch_source_set_event_handler_f` guarantees at most one
 * queued timer, zero ObjC/C blocks, and zero stale-timer duplication when a shorter backoff
 * supersedes a longer one (due tokens are dispatched independently via `dispatch_async_f` so a
 * blocked device query cannot starve other streams). Caller MUST hold `g_listener_mu`. */
static void listener_reschedule_timer_locked(uint64_t now_ns) {
    uint64_t earliest = 0u;
    for (uint32_t i = 0u; i < BLOOD_AUDIO_LISTENER_CAP; i++) {
        BloodListenerEntry *e = &g_listeners[i];
        if (e->token == 0u || e->stream == NULL || e->evaluating) {
            continue;
        }
        if (atomic_load_explicit(&e->stream->state, memory_order_acquire) ==
            BLOOD_AUDIO_STATE_DISCONNECTED) {
            continue;
        }
        for (uint32_t p = 0u; p < BLOOD_LISTENER_PROP_COUNT; p++) {
            uint64_t due = e->next_due_ns[p];
            if (due != 0u && (earliest == 0u || due < earliest)) {
                earliest = due;
            }
        }
    }
    if (earliest == 0u) {
        if (g_retry_timer != NULL && g_retry_armed_due_ns != 0u) {
            dispatch_source_set_timer(
                g_retry_timer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0u);
            g_retry_armed_due_ns = 0u;
        }
        return;
    }
    if (g_retry_timer != NULL && g_retry_armed_due_ns == earliest) {
        return;
    }
    uint64_t delay_ns = (earliest > now_ns) ? (earliest - now_ns) : 0u;
    if (delay_ns > (uint64_t)INT64_MAX) {
        delay_ns = (uint64_t)INT64_MAX;
    }
    dispatch_time_t when = dispatch_time(DISPATCH_TIME_NOW, (int64_t)delay_ns);
    if (g_retry_timer == NULL) {
        g_retry_timer = dispatch_source_create(
            DISPATCH_SOURCE_TYPE_TIMER, 0u, 0u, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
        if (g_retry_timer == NULL) {
            /* Fail closed on timer allocation failure so no stream silently drops retries. */
            for (uint32_t i = 0u; i < BLOOD_AUDIO_LISTENER_CAP; i++) {
                BloodListenerEntry *e = &g_listeners[i];
                if (e->token == 0u || e->stream == NULL) {
                    continue;
                }
                bool pending = false;
                for (uint32_t p = 0u; p < BLOOD_LISTENER_PROP_COUNT; p++) {
                    if (e->next_due_ns[p] != 0u) {
                        e->next_due_ns[p] = 0u;
                        pending = true;
                    }
                }
                if (pending) {
                    stream_mark_disconnected_non_rt(e->stream);
                }
            }
            g_retry_armed_due_ns = 0u;
            return;
        }
        dispatch_source_set_event_handler_f(g_retry_timer, listener_retry_cb);
        dispatch_source_set_timer(g_retry_timer, when, DISPATCH_TIME_FOREVER, 0u);
        g_retry_armed_due_ns = earliest;
        dispatch_resume(g_retry_timer);
        return;
    }
    dispatch_source_set_timer(g_retry_timer, when, DISPATCH_TIME_FOREVER, 0u);
    g_retry_armed_due_ns = earliest;
}

/* Evaluates property mask(s) serially per stream token with independent per-property retry
 * budgets. Caller MUST hold `g_listener_mu` (either idle from `mac_property_listener` or already
 * claimed with `evaluating == true` from `listener_worker_cb`); always unlocks before returning. */
static void listener_run_locked(uint64_t token, BloodListenerEntry *entry, uint32_t initial_mask) {
    uint32_t mask = initial_mask;
    entry->evaluating = true;

    if (atomic_load_explicit(&entry->stream->state, memory_order_acquire) ==
        BLOOD_AUDIO_STATE_DISCONNECTED) {
        for (uint32_t p = 0u; p < BLOOD_LISTENER_PROP_COUNT; p++) {
            entry->next_due_ns[p] = 0u;
        }
        entry->deferred_mask = 0u;
        entry->evaluating = false;
        listener_reschedule_timer_locked(now_monotonic_ns());
        (void)pthread_mutex_unlock(&g_listener_mu);
        return;
    }

    for (;;) {
        BloodAudioStream *s = entry->stream;
        AudioDeviceID dev_id = s->device_id;
        uint32_t dir = s->dir;
        uint32_t hw_channels = s->hw_channels;
        BloodMacApi api = s->api;
        for (uint32_t p = 0u; p < BLOOD_LISTENER_PROP_COUNT; p++) {
            if ((mask & (1u << p)) != 0u) {
                entry->next_due_ns[p] = 0u;
            }
        }
        (void)pthread_mutex_unlock(&g_listener_mu);

        bool should_disconnect = false;
        bool got_rate = false;
        uint32_t observed_rate = 0u;
        uint32_t ok_mask = 0u;
        uint32_t transient_mask = 0u;

        if ((mask & BLOOD_LISTENER_BIT_ALIVE) != 0u) {
            AudioObjectPropertyAddress addr = {
                .mSelector = kAudioDevicePropertyDeviceIsAlive,
                .mScope = kAudioObjectPropertyScopeGlobal,
                .mElement = BLOOD_AUDIO_ELEMENT_MAIN,
            };
            UInt32 alive = 0u;
            UInt32 sz = (UInt32)sizeof(alive);
            OSStatus os_st = api.object_get_data(dev_id, &addr, 0u, NULL, &sz, &alive);
            if (os_st == noErr) {
                ok_mask |= BLOOD_LISTENER_BIT_ALIVE;
                if (sz != (UInt32)sizeof(alive) || alive == 0u) {
                    should_disconnect = true;
                }
            } else if (is_fatal_device_osstatus(os_st)) {
                should_disconnect = true;
            } else {
                transient_mask |= BLOOD_LISTENER_BIT_ALIVE;
            }
        }
        if (!should_disconnect && (mask & BLOOD_LISTENER_BIT_RATE) != 0u) {
            OSStatus os_st = query_device_nominal_rate(&api, dev_id, &observed_rate);
            if (os_st == noErr) {
                ok_mask |= BLOOD_LISTENER_BIT_RATE;
                got_rate = true;
            } else if (is_fatal_device_osstatus(os_st)) {
                should_disconnect = true;
            } else {
                transient_mask |= BLOOD_LISTENER_BIT_RATE;
            }
        }
        if (!should_disconnect && (mask & BLOOD_LISTENER_BIT_CFG) != 0u) {
            uint32_t new_ch = 0u;
            OSStatus os_st = query_device_channels(
                &api, dev_id, scope_for_dir(dir), &new_ch, NULL, UINT64_MAX, NULL);
            if (os_st == noErr) {
                ok_mask |= BLOOD_LISTENER_BIT_CFG;
                if (new_ch == 0u || (hw_channels != 0u && new_ch != hw_channels)) {
                    should_disconnect = true;
                }
            } else if (is_fatal_device_osstatus(os_st)) {
                should_disconnect = true;
            } else {
                transient_mask |= BLOOD_LISTENER_BIT_CFG;
            }
        }

        uint64_t now_ns = now_monotonic_ns();
        (void)pthread_mutex_lock(&g_listener_mu);
        entry = listener_entry_locked(token);
        if (entry == NULL || entry->stream == NULL) {
            (void)pthread_mutex_unlock(&g_listener_mu);
            return;
        }
        BloodAudioStream *live = entry->stream;
        if (!should_disconnect && got_rate) {
            if (!live->has_hw_sample_rate) {
                live->hw_sample_rate = observed_rate;
                live->has_hw_sample_rate = true;
            } else if (observed_rate != live->hw_sample_rate) {
                should_disconnect = true;
            }
        }
        for (uint32_t p = 0u; p < BLOOD_LISTENER_PROP_COUNT; p++) {
            uint32_t bit = 1u << p;
            if ((ok_mask & bit) != 0u) {
                entry->attempts[p] = 0u;
                entry->next_due_ns[p] = 0u;
            } else if (!should_disconnect && (transient_mask & bit) != 0u) {
                if (entry->attempts[p] >= BLOOD_AUDIO_LISTENER_MAX_RETRIES) {
                    should_disconnect = true;
                } else {
                    uint32_t shift = (uint32_t)entry->attempts[p];
                    entry->attempts[p]++;
                    uint64_t delay_ns =
                        ((uint64_t)BLOOD_AUDIO_LISTENER_RETRY_BASE_MS << shift) * 1000000u;
                    uint64_t due = (now_ns > UINT64_MAX - delay_ns)
                        ? UINT64_MAX : (now_ns + delay_ns);
                    entry->next_due_ns[p] = (due == 0u) ? 1u : due;
                }
            }
        }
        if (should_disconnect ||
            atomic_load_explicit(&live->state, memory_order_acquire) ==
                BLOOD_AUDIO_STATE_DISCONNECTED) {
            for (uint32_t p = 0u; p < BLOOD_LISTENER_PROP_COUNT; p++) {
                entry->next_due_ns[p] = 0u;
            }
            entry->deferred_mask = 0u;
            entry->evaluating = false;
            stream_mark_disconnected_non_rt(live);
            listener_reschedule_timer_locked(now_ns);
            (void)pthread_mutex_unlock(&g_listener_mu);
            return;
        }
        /* Promote deferred notifications only for properties NOT currently in future backoff so
         * burst notifications coalesce into the pending retry instead of burning attempts early. */
        uint32_t deferred = entry->deferred_mask;
        entry->deferred_mask = 0u;
        uint32_t next_mask = 0u;
        for (uint32_t p = 0u; p < BLOOD_LISTENER_PROP_COUNT; p++) {
            uint32_t bit = 1u << p;
            uint64_t due = entry->next_due_ns[p];
            if (due != 0u && due <= now_ns) {
                next_mask |= bit;
            } else if ((deferred & bit) != 0u && due == 0u) {
                next_mask |= bit;
            }
        }
        if (next_mask != 0u) {
            mask = next_mask;
            continue;
        }
        entry->evaluating = false;
        listener_reschedule_timer_locked(now_ns);
        (void)pthread_mutex_unlock(&g_listener_mu);
        return;
    }
}

static void listener_worker_cb(void *ctx_ptr) {
    uint64_t token = (uint64_t)(uintptr_t)ctx_ptr;
    (void)pthread_mutex_lock(&g_listener_mu);
    BloodListenerEntry *e = listener_entry_locked(token);
    if (e == NULL || e->stream == NULL) {
        g_retry_workers_active--;
        (void)pthread_mutex_unlock(&g_listener_mu);
        return;
    }
    uint32_t mask = e->pending_run_mask;
    e->pending_run_mask = 0u;
    if (mask == 0u) {
        g_retry_workers_active--;
        (void)pthread_mutex_unlock(&g_listener_mu);
        return;
    }
    /* `listener_run_locked` unlocks `g_listener_mu` before returning. Retain our worker
     * reservation across any unregister/close until the worker actually returns here. */
    listener_run_locked(token, e, mask);
    (void)pthread_mutex_lock(&g_listener_mu);
    g_retry_workers_active--;
    (void)pthread_mutex_unlock(&g_listener_mu);
}

/* Non-blocking timer handler: claims all currently due entries under `g_listener_mu`, reschedules
 * the single timer for the next future deadline, and fans out at most one `dispatch_async_f`
 * worker per due token. Total concurrent/orphaned workers are capped by `g_retry_workers_active`
 * <= `BLOOD_AUDIO_LISTENER_MAX_WORKERS` (8, independent of live listener slots and well below
 * GCD's utility pool cap); if exhausted, due streams fail closed without blocking the handler. */
static void listener_retry_cb(void *ctx_ptr) {
    (void)ctx_ptr;
    uint64_t to_dispatch[BLOOD_AUDIO_LISTENER_MAX_WORKERS];
    uint32_t n_dispatch = 0u;

    (void)pthread_mutex_lock(&g_listener_mu);
    uint64_t now_ns = now_monotonic_ns();
    g_retry_armed_due_ns = 0u;
    for (uint32_t i = 0u; i < BLOOD_AUDIO_LISTENER_CAP; i++) {
        BloodListenerEntry *e = &g_listeners[i];
        if (e->token == 0u || e->stream == NULL || e->evaluating) {
            continue;
        }
        if (atomic_load_explicit(&e->stream->state, memory_order_acquire) ==
            BLOOD_AUDIO_STATE_DISCONNECTED) {
            for (uint32_t p = 0u; p < BLOOD_LISTENER_PROP_COUNT; p++) {
                e->next_due_ns[p] = 0u;
            }
            continue;
        }
        uint32_t m = 0u;
        for (uint32_t p = 0u; p < BLOOD_LISTENER_PROP_COUNT; p++) {
            if (e->next_due_ns[p] != 0u && e->next_due_ns[p] <= now_ns) {
                m |= (1u << p);
                e->next_due_ns[p] = 0u;
            }
        }
        if (m != 0u) {
            if (g_retry_workers_active < BLOOD_AUDIO_LISTENER_MAX_WORKERS) {
                g_retry_workers_active++;
                e->evaluating = true;
                e->pending_run_mask = m;
                to_dispatch[n_dispatch++] = e->token;
            } else {
                for (uint32_t p = 0u; p < BLOOD_LISTENER_PROP_COUNT; p++) {
                    e->next_due_ns[p] = 0u;
                }
                e->deferred_mask = 0u;
                stream_mark_disconnected_non_rt(e->stream);
            }
        }
    }
    listener_reschedule_timer_locked(now_ns);
    (void)pthread_mutex_unlock(&g_listener_mu);

    dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
    for (uint32_t k = 0u; k < n_dispatch; k++) {
        dispatch_async_f(q, (void *)(uintptr_t)to_dispatch[k], listener_worker_cb);
    }
}

static OSStatus mac_property_listener(
    AudioObjectID inObjectID,
    UInt32 inNumberAddresses,
    const AudioObjectPropertyAddress *inAddresses,
    void *inClientData
) {
    (void)inObjectID;
    if (inNumberAddresses == 0u || inAddresses == NULL || inClientData == NULL) {
        return noErr;
    }

    bool saw_restart = false;
    uint32_t mask = 0u;
    for (UInt32 i = 0u; i < inNumberAddresses; i++) {
        AudioObjectPropertySelector sel = inAddresses[i].mSelector;
        if (sel == kAudioHardwarePropertyServiceRestarted) {
            saw_restart = true;
        } else if (sel == kAudioDevicePropertyDeviceIsAlive) {
            mask |= BLOOD_LISTENER_BIT_ALIVE;
        } else if (sel == kAudioDevicePropertyNominalSampleRate) {
            mask |= BLOOD_LISTENER_BIT_RATE;
        } else if (sel == kAudioDevicePropertyStreamConfiguration) {
            mask |= BLOOD_LISTENER_BIT_CFG;
        }
    }
    if (!saw_restart && mask == 0u) {
        return noErr;
    }

    uint64_t token = (uint64_t)(uintptr_t)inClientData;
    uint64_t now_ns = now_monotonic_ns();
    (void)pthread_mutex_lock(&g_listener_mu);
    BloodListenerEntry *entry = listener_entry_locked(token);
    if (entry == NULL || entry->stream == NULL ||
        atomic_load_explicit(&entry->stream->state, memory_order_acquire) ==
            BLOOD_AUDIO_STATE_DISCONNECTED) {
        (void)pthread_mutex_unlock(&g_listener_mu);
        return noErr;
    }
    if (saw_restart) {
        for (uint32_t p = 0u; p < BLOOD_LISTENER_PROP_COUNT; p++) {
            entry->next_due_ns[p] = 0u;
        }
        entry->deferred_mask = 0u;
        stream_mark_disconnected_non_rt(entry->stream);
        listener_reschedule_timer_locked(now_ns);
        (void)pthread_mutex_unlock(&g_listener_mu);
        return noErr;
    }
    if (entry->evaluating) {
        entry->deferred_mask |= mask;
        (void)pthread_mutex_unlock(&g_listener_mu);
        return noErr;
    }
    /* Fresh notifications only evaluate idle properties or already-due retries; properties still
     * inside an active backoff window coalesce into their scheduled retry without burning attempts. */
    uint32_t run_mask = 0u;
    for (uint32_t p = 0u; p < BLOOD_LISTENER_PROP_COUNT; p++) {
        uint32_t bit = 1u << p;
        if ((mask & bit) != 0u &&
            (entry->next_due_ns[p] == 0u || entry->next_due_ns[p] <= now_ns)) {
            run_mask |= bit;
        }
    }
    if (run_mask == 0u) {
        listener_reschedule_timer_locked(now_ns);
        (void)pthread_mutex_unlock(&g_listener_mu);
        return noErr;
    }
    listener_run_locked(token, entry, run_mask);
    return noErr;
}

/* Zeroes all safely writable bytes across every buffer in `ioData` (up to `mDataByteSize`). */
static void zero_output_abl_all(AudioBufferList *ioData) {
    if (ioData == NULL) {
        return;
    }
    for (UInt32 i = 0u; i < ioData->mNumberBuffers; i++) {
        AudioBuffer *buf = abl_buffer_at(ioData, i);
        if (buf->mData == NULL || buf->mDataByteSize == 0u) {
            continue;
        }
        memset(buf->mData, 0, (size_t)buf->mDataByteSize);
    }
}

/* Hard real-time CoreAudio playback render callback.
 * Plain C only: zero ObjC/ARC, zero locks, zero allocations, zero blocking syscalls. */
static OSStatus mac_render_callback(
    void *inRefCon,
    AudioUnitRenderActionFlags *ioActionFlags,
    const AudioTimeStamp *inTimeStamp,
    UInt32 inBusNumber,
    UInt32 inNumberFrames,
    AudioBufferList *ioData
) {
    (void)inTimeStamp;
    (void)inBusNumber;
    if (ioActionFlags != NULL) {
        *ioActionFlags &= ~(AudioUnitRenderActionFlags)kAudioUnitRenderAction_OutputIsSilence;
    }
    BloodAudioStream *s = (BloodAudioStream *)inRefCon;
    if (s == NULL || ioData == NULL || ioData->mNumberBuffers == 0u || inNumberFrames == 0u) {
        if (ioData != NULL) {
            zero_output_abl_all(ioData);
        }
        if (ioActionFlags != NULL) {
            *ioActionFlags |= kAudioUnitRenderAction_OutputIsSilence;
        }
        return noErr;
    }

    uint32_t ch = (uint32_t)s->channels;
    if (ch == 0u) {
        zero_output_abl_all(ioData);
        if (ioActionFlags != NULL) {
            *ioActionFlags |= kAudioUnitRenderAction_OutputIsSilence;
        }
        return noErr;
    }

    bool silent_mode =
        atomic_load_explicit(&s->closing, memory_order_acquire) != 0u ||
        atomic_load_explicit(&s->paused, memory_order_acquire) != 0u ||
        atomic_load_explicit(&s->state, memory_order_acquire) == BLOOD_AUDIO_STATE_DISCONNECTED;
    if (silent_mode) {
        zero_output_abl_all(ioData);
        if (ioActionFlags != NULL) {
            *ioActionFlags |= kAudioUnitRenderAction_OutputIsSilence;
        }
        return noErr;
    }

    if (!s->out_non_interleaved) {
        AudioBuffer *buf0 = abl_buffer_at(ioData, 0u);
        uint32_t frame_bytes = ch * (uint32_t)sizeof(float);
        bool shape_ok = (ioData->mNumberBuffers == 1u &&
                         buf0->mNumberChannels == ch &&
                         buf0->mData != NULL &&
                         buf0->mDataByteSize >= frame_bytes);
        if (!shape_ok) {
            zero_output_abl_all(ioData);
            blood_audio_atomic_add_sat(&s->ring.dropped_frames, (uint64_t)inNumberFrames);
            blood_audio_atomic_add_sat(&s->ring.xruns, 1u);
            if (ioActionFlags != NULL) {
                *ioActionFlags |= kAudioUnitRenderAction_OutputIsSilence;
            }
            return noErr;
        }
        uint32_t avail = buf0->mDataByteSize / frame_bytes;
        uint32_t frames = (inNumberFrames < avail) ? inNumberFrames : avail;
        /* Publish non-zero sentinel with seq_cst fence BEFORE reading from the ring so `drain`
         * cannot observe both an empty ring and zero inflight frames mid-slice. */
        atomic_store_explicit(
            &s->inflight_app_frames, BLOOD_AUDIO_INFLIGHT_READING, memory_order_release);
        atomic_thread_fence(memory_order_seq_cst);
        uint64_t got = blood_audio_ring_read_playback(
            &s->ring, (float *)buf0->mData, (uint64_t)frames);
        atomic_store_explicit(&s->inflight_app_frames, 0u, memory_order_release);
        blood_audio_signal_wake(&s->signal);

        if (frames < inNumberFrames) {
            blood_audio_atomic_add_sat(&s->ring.dropped_frames, (uint64_t)(inNumberFrames - frames));
            if (got == (uint64_t)frames) {
                blood_audio_atomic_add_sat(&s->ring.xruns, 1u);
            }
        }
        /* Zero any unaligned trailing bytes beyond `frames * frame_bytes`. */
        size_t written_bytes = (size_t)frames * (size_t)frame_bytes;
        if ((size_t)buf0->mDataByteSize > written_bytes) {
            memset((unsigned char *)buf0->mData + written_bytes, 0,
                   (size_t)buf0->mDataByteSize - written_bytes);
        }
        if (got == 0u && ioActionFlags != NULL) {
            *ioActionFlags |= kAudioUnitRenderAction_OutputIsSilence;
        }
        return noErr;
    }

    /* Negotiated non-interleaved output: validate exact plane count, per-plane channel count,
     * and non-NULL pointers; stream through `out_scratch` in bounded chunks. */
    if (ioData->mNumberBuffers != ch || s->out_scratch == NULL || s->out_scratch_frames == 0u) {
        zero_output_abl_all(ioData);
        blood_audio_atomic_add_sat(&s->ring.dropped_frames, (uint64_t)inNumberFrames);
        blood_audio_atomic_add_sat(&s->ring.xruns, 1u);
        if (ioActionFlags != NULL) {
            *ioActionFlags |= kAudioUnitRenderAction_OutputIsSilence;
        }
        return noErr;
    }
    uint32_t min_avail = UINT32_MAX;
    for (uint32_t c = 0u; c < ch; c++) {
        AudioBuffer *bc = abl_buffer_at(ioData, c);
        if (bc->mData == NULL || bc->mNumberChannels != 1u) {
            min_avail = 0u;
            break;
        }
        uint32_t a = bc->mDataByteSize / (uint32_t)sizeof(float);
        if (a < min_avail) {
            min_avail = a;
        }
    }
    uint32_t frames = (inNumberFrames < min_avail) ? inNumberFrames : min_avail;
    if (frames == 0u) {
        zero_output_abl_all(ioData);
        blood_audio_atomic_add_sat(&s->ring.dropped_frames, (uint64_t)inNumberFrames);
        blood_audio_atomic_add_sat(&s->ring.xruns, 1u);
        if (ioActionFlags != NULL) {
            *ioActionFlags |= kAudioUnitRenderAction_OutputIsSilence;
        }
        return noErr;
    }

    atomic_store_explicit(
        &s->inflight_app_frames, BLOOD_AUDIO_INFLIGHT_READING, memory_order_release);
    atomic_thread_fence(memory_order_seq_cst);

    uint32_t done = 0u;
    uint64_t total_got = 0u;
    bool underran = false;
    while (done < frames) {
        uint32_t chunk = frames - done;
        if (chunk > s->out_scratch_frames) {
            chunk = s->out_scratch_frames;
        }
        uint64_t got = underran
            ? 0u
            : blood_audio_ring_read(&s->ring, s->out_scratch, (uint64_t)chunk);
        if (got < (uint64_t)chunk) {
            underran = true;
        }
        uint32_t got32 = (uint32_t)got;
        for (uint32_t c = 0u; c < ch; c++) {
            float *dst = (float *)abl_buffer_at(ioData, c)->mData + done;
            for (uint32_t f = 0u; f < got32; f++) {
                dst[f] = s->out_scratch[(size_t)f * (size_t)ch + (size_t)c];
            }
            if (got32 < chunk) {
                blood_audio_ring_zero_safe(dst + got32, (size_t)(chunk - got32));
            }
        }
        total_got += got;
        done += chunk;
    }
    /* Zero any tail bytes on planes larger than `frames` (e.g. unequal planar capacities). */
    size_t written_plane_bytes = (size_t)frames * sizeof(float);
    for (uint32_t c = 0u; c < ch; c++) {
        AudioBuffer *bc = abl_buffer_at(ioData, c);
        if ((size_t)bc->mDataByteSize > written_plane_bytes) {
            memset((unsigned char *)bc->mData + written_plane_bytes, 0,
                   (size_t)bc->mDataByteSize - written_plane_bytes);
        }
    }
    if (total_got < (uint64_t)inNumberFrames) {
        blood_audio_atomic_add_sat(&s->ring.dropped_frames, (uint64_t)inNumberFrames - total_got);
        blood_audio_atomic_add_sat(&s->ring.xruns, 1u);
    }

    atomic_store_explicit(&s->inflight_app_frames, 0u, memory_order_release);
    blood_audio_signal_wake(&s->signal);
    if (total_got == 0u && ioActionFlags != NULL) {
        *ioActionFlags |= kAudioUnitRenderAction_OutputIsSilence;
    }
    return noErr;
}

/* Hard real-time CoreAudio input capture callback.
 * Plain C only: zero ObjC/ARC, zero locks, zero allocations, zero blocking syscalls. */
static OSStatus mac_input_callback(
    void *inRefCon,
    AudioUnitRenderActionFlags *ioActionFlags,
    const AudioTimeStamp *inTimeStamp,
    UInt32 inBusNumber,
    UInt32 inNumberFrames,
    AudioBufferList *ioData
) {
    (void)inBusNumber;
    (void)ioData;
    BloodAudioStream *s = (BloodAudioStream *)inRefCon;
    if (s == NULL || s->unit == NULL || inTimeStamp == NULL || inNumberFrames == 0u) {
        return noErr;
    }
    if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u ||
        atomic_load_explicit(&s->state, memory_order_acquire) == BLOOD_AUDIO_STATE_DISCONNECTED) {
        return noErr;
    }
    if (inNumberFrames > s->max_frames_per_slice || s->in_scratch == NULL ||
        (s->in_non_interleaved && s->in_planar_scratch == NULL)) {
        /* Drop unexpected transient oversized slices safely without overflowing `in_scratch`;
         * disconnect after `BLOOD_AUDIO_MAX_CONSEC_RENDER_ERRS` consecutive unusable slices. */
        blood_audio_atomic_add_sat(&s->ring.dropped_frames, (uint64_t)inNumberFrames);
        blood_audio_atomic_add_sat(&s->ring.xruns, 1u);
        if (++s->consec_render_errs >= BLOOD_AUDIO_MAX_CONSEC_RENDER_ERRS) {
            stream_mark_disconnected_rt(s);
        }
        return noErr;
    }

    uint32_t ch = (uint32_t)s->channels;
    if (ch == 0u) {
        return noErr;
    }
    BloodAudioBufferList32 *l32 = &s->in_abl.list32;
    if (!s->in_non_interleaved) {
        l32->mNumberBuffers = 1u;
        l32->mBuffers[0].mNumberChannels = ch;
        l32->mBuffers[0].mDataByteSize = inNumberFrames * ch * (uint32_t)sizeof(float);
        l32->mBuffers[0].mData = s->in_scratch;
    } else {
        l32->mNumberBuffers = ch;
        for (uint32_t c = 0u; c < ch; c++) {
            l32->mBuffers[c].mNumberChannels = 1u;
            l32->mBuffers[c].mDataByteSize = inNumberFrames * (uint32_t)sizeof(float);
            l32->mBuffers[c].mData = s->in_planar_scratch + (size_t)c * (size_t)s->max_frames_per_slice;
        }
    }

    AudioUnitRenderActionFlags flags = (ioActionFlags != NULL)
        ? (*ioActionFlags & ~(AudioUnitRenderActionFlags)kAudioUnitRenderAction_OutputIsSilence)
        : 0u;
    OSStatus os_st = s->api.unit_render(
        s->unit, &flags, inTimeStamp, 1u, inNumberFrames, &s->in_abl.abl);
    if (os_st != noErr) {
        if (is_transient_render_osstatus(os_st)) {
            blood_audio_atomic_add_sat(&s->ring.dropped_frames, (uint64_t)inNumberFrames);
            blood_audio_atomic_add_sat(&s->ring.xruns, 1u);
            if (++s->consec_render_errs >= BLOOD_AUDIO_MAX_CONSEC_RENDER_ERRS) {
                stream_mark_disconnected_rt(s);
            }
        } else {
            stream_mark_disconnected_rt(s);
        }
        return os_st;
    }

    bool is_silence = (flags & kAudioUnitRenderAction_OutputIsSilence) != 0u;
    uint32_t got_frames = 0u;
    const float *src = NULL;
    if (!s->in_non_interleaved) {
        if (l32->mNumberBuffers == 1u &&
            l32->mBuffers[0].mNumberChannels == ch &&
            l32->mBuffers[0].mData != NULL) {
            uint32_t frame_bytes = ch * (uint32_t)sizeof(float);
            got_frames = l32->mBuffers[0].mDataByteSize / frame_bytes;
            if (got_frames > inNumberFrames) {
                got_frames = inNumberFrames;
            }
            if (is_silence) {
                blood_audio_ring_zero_safe(s->in_scratch, (size_t)got_frames * (size_t)ch);
                src = s->in_scratch;
            } else {
                src = (const float *)l32->mBuffers[0].mData;
            }
        }
    } else if (l32->mNumberBuffers == ch) {
        uint32_t min_avail = inNumberFrames;
        for (uint32_t c = 0u; c < ch; c++) {
            if (l32->mBuffers[c].mData == NULL || l32->mBuffers[c].mNumberChannels != 1u) {
                min_avail = 0u;
                break;
            }
            uint32_t a = l32->mBuffers[c].mDataByteSize / (uint32_t)sizeof(float);
            if (a < min_avail) {
                min_avail = a;
            }
        }
        got_frames = min_avail;
        if (got_frames > 0u) {
            if (is_silence) {
                blood_audio_ring_zero_safe(s->in_scratch, (size_t)got_frames * (size_t)ch);
            } else {
                for (uint32_t c = 0u; c < ch; c++) {
                    const float *plane = (const float *)l32->mBuffers[c].mData;
                    for (uint32_t f = 0u; f < got_frames; f++) {
                        s->in_scratch[(size_t)f * (size_t)ch + (size_t)c] = plane[f];
                    }
                }
            }
            src = s->in_scratch;
        }
    }

    bool ring_dropped = false;
    if (got_frames > 0u && src != NULL) {
        s->consec_render_errs = 0u;
        uint64_t wrote = blood_audio_ring_write_capture(&s->ring, src, (uint64_t)got_frames);
        ring_dropped = (wrote < (uint64_t)got_frames);
        if (wrote > 0u) {
            blood_audio_signal_wake(&s->signal);
        }
    } else if (++s->consec_render_errs >= BLOOD_AUDIO_MAX_CONSEC_RENDER_ERRS) {
        stream_mark_disconnected_rt(s);
    }
    if (got_frames < inNumberFrames) {
        blood_audio_atomic_add_sat(&s->ring.dropped_frames, (uint64_t)(inNumberFrames - got_frames));
        if (!ring_dropped) {
            blood_audio_atomic_add_sat(&s->ring.xruns, 1u);
        }
    }
    return noErr;
}

static void remove_one_listener(
    const BloodAudioStream *s, AudioObjectID obj, AudioObjectPropertyAddress addr
) {
    void *client_data = (void *)(uintptr_t)s->listener_token;
    OSStatus os_st = s->api.object_remove_listener(obj, &addr, mac_property_listener, client_data);
    if (os_st != noErr && !is_gone_object_osstatus(os_st)) {
        pending_removal_enqueue(s->api.object_remove_listener, obj, addr, s->listener_token);
    }
}

static void stream_remove_listeners(BloodAudioStream *s, bool run_maintenance) {
    if (s == NULL) {
        return;
    }
    if (s->listener_registered) {
        if (s->listener_restart_added) {
            AudioObjectPropertyAddress addr = {
                .mSelector = kAudioHardwarePropertyServiceRestarted,
                .mScope = kAudioObjectPropertyScopeGlobal,
                .mElement = BLOOD_AUDIO_ELEMENT_MAIN,
            };
            remove_one_listener(s, kAudioObjectSystemObject, addr);
            s->listener_restart_added = false;
        }
        if (s->listener_alive_added) {
            AudioObjectPropertyAddress addr = {
                .mSelector = kAudioDevicePropertyDeviceIsAlive,
                .mScope = kAudioObjectPropertyScopeGlobal,
                .mElement = BLOOD_AUDIO_ELEMENT_MAIN,
            };
            remove_one_listener(s, s->device_id, addr);
            s->listener_alive_added = false;
        }
        if (s->listener_rate_added) {
            AudioObjectPropertyAddress addr = {
                .mSelector = kAudioDevicePropertyNominalSampleRate,
                .mScope = kAudioObjectPropertyScopeGlobal,
                .mElement = BLOOD_AUDIO_ELEMENT_MAIN,
            };
            remove_one_listener(s, s->device_id, addr);
            s->listener_rate_added = false;
        }
        if (s->listener_cfg_added) {
            AudioObjectPropertyAddress addr = {
                .mSelector = kAudioDevicePropertyStreamConfiguration,
                .mScope = scope_for_dir(s->dir),
                .mElement = BLOOD_AUDIO_ELEMENT_MAIN,
            };
            remove_one_listener(s, s->device_id, addr);
            s->listener_cfg_added = false;
        }
        /* Unregister unconditionally after `RemovePropertyListener` returns (never holding
         * `g_listener_mu` across CoreAudio IPC) so late callbacks can neither deadlock nor UAF. */
        listener_unregister(s->listener_idx, s->listener_token);
        s->listener_registered = false;
        s->listener_token = 0u;
    }
    if (run_maintenance) {
        pending_removals_drain_until(NULL, UINT64_MAX);
    }
}

static void stream_destroy_ex(BloodAudioStream *s, bool run_maintenance) {
    if (s == NULL) {
        return;
    }
    /* Publish `closing` and stop the AudioUnit FIRST so capture/playback stops immediately
     * without waiting behind potentially blocking CoreAudio listener-removal IPC. */
    atomic_store_explicit(&s->closing, 1u, memory_order_release);

    bool safe_to_free = true;
    s->need_stop = (s->unit != NULL && s->unit_start_attempted);
    s->need_uninit = (s->unit != NULL && s->unit_initialized);
    s->need_dispose = (s->unit != NULL);

    if (s->need_stop) {
        if (s->api.unit_stop(s->unit) == noErr) {
            s->need_stop = false;
            s->unit_start_attempted = false;
        } else {
            safe_to_free = false;
        }
    }

    stream_remove_listeners(s, run_maintenance);

    if (safe_to_free && s->need_uninit) {
        if (s->api.unit_uninitialize(s->unit) == noErr) {
            s->need_uninit = false;
            s->unit_initialized = false;
        } else {
            safe_to_free = false;
        }
    }
    if (safe_to_free && s->need_dispose) {
        if (s->api.comp_instance_dispose(s->unit) == noErr) {
            s->need_dispose = false;
            s->unit = NULL;
        } else {
            safe_to_free = false;
        }
    }

    /* Retry previously quarantined streams before inserting `s` so a fresh failure is not
     * immediately retried in the same teardown call. Skip unrelated maintenance during failed or
     * abandoned open teardown so expired opens perform only their own cleanup. */
    if (run_maintenance) {
        quarantine_drain_until(NULL, UINT64_MAX);
    }

    if (!safe_to_free) {
        /* Keep `s->unit` and all callback-visible allocations intact and untouched so a
         * potentially lingering RT callback cannot race on `s->unit` or suffer UAF. */
        stream_quarantine(s);
        return;
    }
    stream_free_storage(s);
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
}

static int32_t stream_io_lock_until(
    BloodAudioStream *s, uint64_t timeout_ms, uint64_t deadline_ns, bool abort_on_pause
) {
    if (timeout_ms == 0u) {
        if (pthread_mutex_trylock(&s->io_mu) != 0) {
            if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
                return BLOOD_AUDIO_ERR_CLOSED;
            }
            if (atomic_load_explicit(&s->state, memory_order_acquire) ==
                BLOOD_AUDIO_STATE_DISCONNECTED) {
                return BLOOD_AUDIO_ERR_DISCONNECTED;
            }
            if (abort_on_pause && atomic_load_explicit(&s->paused, memory_order_acquire) != 0u) {
                return BLOOD_AUDIO_ERR_INVALID;
            }
            return BLOOD_AUDIO_ERR_TIMEOUT;
        }
        int32_t rc;
        if (atomic_load_explicit(&s->closing, memory_order_acquire) != 0u) {
            rc = BLOOD_AUDIO_ERR_CLOSED;
        } else if (atomic_load_explicit(&s->state, memory_order_acquire) ==
                   BLOOD_AUDIO_STATE_DISCONNECTED) {
            rc = BLOOD_AUDIO_ERR_DISCONNECTED;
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
           atomic_load_explicit(&s->state, memory_order_acquire) != BLOOD_AUDIO_STATE_DISCONNECTED &&
           !(abort_on_pause && atomic_load_explicit(&s->paused, memory_order_acquire) != 0u)) {
        int wrc = cond_timedwait_until_ns(&s->io_cv, &s->io_mu, deadline_ns);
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
        } else if (atomic_load_explicit(&s->state, memory_order_acquire) ==
                   BLOOD_AUDIO_STATE_DISCONNECTED) {
            rc = BLOOD_AUDIO_ERR_DISCONNECTED;
        } else if (abort_on_pause && atomic_load_explicit(&s->paused, memory_order_acquire) != 0u) {
            rc = BLOOD_AUDIO_ERR_INVALID;
        } else if (timed_out || s->io_busy ||
                   (deadline_ns != UINT64_MAX && now_monotonic_ns() >= deadline_ns)) {
            rc = BLOOD_AUDIO_ERR_TIMEOUT;
        } else {
            s->io_busy = true;
        }
    }
    if (rc != BLOOD_AUDIO_OK && !s->io_busy) {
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

static bool stream_is_drained(const BloodAudioStream *s) {
    if (blood_audio_ring_buffered(&s->ring) != 0u) {
        return false;
    }
    atomic_thread_fence(memory_order_seq_cst);
    return atomic_load_explicit(&s->inflight_app_frames, memory_order_acquire) == 0u;
}

static AudioStreamBasicDescription make_float32_asbd(
    uint32_t sample_rate, uint16_t channels, bool non_interleaved
) {
    AudioStreamBasicDescription asbd;
    memset(&asbd, 0, sizeof(asbd));
    asbd.mSampleRate = (Float64)sample_rate;
    asbd.mFormatID = kAudioFormatLinearPCM;
    asbd.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked |
                        kAudioFormatFlagsNativeEndian;
    if (non_interleaved) {
        asbd.mFormatFlags |= kAudioFormatFlagIsNonInterleaved;
        asbd.mBytesPerFrame = (UInt32)sizeof(float);
    } else {
        asbd.mBytesPerFrame = (UInt32)channels * (UInt32)sizeof(float);
    }
    asbd.mFramesPerPacket = 1u;
    asbd.mBytesPerPacket = asbd.mBytesPerFrame;
    asbd.mChannelsPerFrame = (UInt32)channels;
    asbd.mBitsPerChannel = (UInt32)(sizeof(float) * 8u);
    return asbd;
}

static bool validate_actual_asbd(
    const AudioStreamBasicDescription *asbd,
    uint32_t *out_rate,
    uint16_t *out_ch,
    bool *out_non_interleaved
) {
    if (asbd->mFormatID != kAudioFormatLinearPCM ||
        (asbd->mFormatFlags & kAudioFormatFlagIsFloat) == 0u ||
        (asbd->mFormatFlags & kAudioFormatFlagIsPacked) == 0u ||
        (asbd->mFormatFlags & (kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsAlignedHigh)) != 0u ||
        asbd->mBitsPerChannel != (UInt32)(sizeof(float) * 8u) ||
        asbd->mFramesPerPacket != 1u) {
        return false;
    }
    if ((asbd->mFormatFlags & kAudioFormatFlagIsBigEndian) !=
        (kAudioFormatFlagsNativeEndian & kAudioFormatFlagIsBigEndian)) {
        return false;
    }
    if (!isfinite(asbd->mSampleRate) ||
        asbd->mSampleRate < (double)BLOOD_AUDIO_MIN_RATE ||
        asbd->mSampleRate > (double)BLOOD_AUDIO_MAX_RATE) {
        return false;
    }
    if (asbd->mChannelsPerFrame == 0u || asbd->mChannelsPerFrame > BLOOD_AUDIO_MAX_CHANNELS) {
        return false;
    }
    bool planar = (asbd->mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0u;
    UInt32 expected_bpf = (UInt32)sizeof(float) * (planar ? 1u : asbd->mChannelsPerFrame);
    if (asbd->mBytesPerFrame != expected_bpf || asbd->mBytesPerPacket != expected_bpf) {
        return false;
    }
    long long rounded = llround(asbd->mSampleRate);
    if (rounded < (long long)BLOOD_AUDIO_MIN_RATE || rounded > (long long)BLOOD_AUDIO_MAX_RATE) {
        return false;
    }
    *out_rate = (uint32_t)rounded;
    *out_ch = (uint16_t)asbd->mChannelsPerFrame;
    *out_non_interleaved = planar;
    return true;
}

static OSStatus try_set_stream_format(
    const BloodMacApi *api,
    AudioUnit unit,
    AudioUnitScope scope,
    AudioUnitElement elem,
    uint32_t req_rate,
    uint16_t req_ch,
    uint32_t hw_rate,
    uint16_t hw_ch,
    const _Atomic uint32_t *abandoned_flag,
    uint64_t deadline_ns,
    bool *out_expired
) {
    *out_expired = false;
    typedef struct FmtCand {
        uint32_t rate;
        uint16_t ch;
        bool     non_interleaved;
    } FmtCand;

    /* Prefer interleaved over planar, preserving requested channels before falling back to hw. */
    FmtCand cands[6] = {
        { req_rate, req_ch, false },
        { hw_rate, req_ch, false },
        { req_rate, req_ch, true },
        { hw_rate, req_ch, true },
        { hw_rate, hw_ch, false },
        { hw_rate, hw_ch, true },
    };
    OSStatus last_st = kAudioUnitErr_FormatNotSupported;
    for (size_t i = 0u; i < 6u; i++) {
        bool dup = false;
        for (size_t j = 0u; j < i; j++) {
            if (cands[j].rate == cands[i].rate &&
                cands[j].ch == cands[i].ch &&
                cands[j].non_interleaved == cands[i].non_interleaved) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        if (atomic_load_explicit(abandoned_flag, memory_order_acquire) != 0u ||
            (deadline_ns != UINT64_MAX && now_monotonic_ns() >= deadline_ns)) {
            *out_expired = true;
            return kAudioUnitErr_FormatNotSupported;
        }
        AudioStreamBasicDescription asbd =
            make_float32_asbd(cands[i].rate, cands[i].ch, cands[i].non_interleaved);
        last_st = api->unit_set_property(
            unit, kAudioUnitProperty_StreamFormat, scope, elem, &asbd, (UInt32)sizeof(asbd));
        if (last_st == noErr || !is_retryable_format_osstatus(last_st)) {
            return last_st;
        }
    }
    return last_st;
}

typedef struct BloodAudioOpenCtx {
    BloodMacApi       api;
    uint32_t          dir;
    uint32_t          req_rate;
    uint16_t          req_channels;
    uint32_t          buffer_ms;
    uint64_t          deadline_ns;
    bool              is_default;
    uint8_t           device_id[BLOOD_AUDIO_MAX_DEVICE_ID];
    size_t            device_id_len;

    _Atomic uint32_t  abandoned_flag;

    pthread_mutex_t   mu;
    pthread_cond_t    cv;
    bool              mu_init;
    bool              cv_init;

    bool              open_done;
    bool              starting;
    bool              abandoned;
    bool              caller_released;
    bool              keep_stream;
    bool              abort_done;
    bool              caller_gone;
    bool              helper_gone;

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

/* Releases caller or helper reference while holding `ctx->mu`; destroys `ctx` when both gone. */
static void open_ctx_release_locked(BloodAudioOpenCtx *ctx, bool is_caller) {
    if (is_caller) {
        ctx->caller_gone = true;
    } else {
        ctx->helper_gone = true;
    }
    bool destroy = (ctx->caller_gone && ctx->helper_gone);
    (void)pthread_mutex_unlock(&ctx->mu);
    if (destroy) {
        open_ctx_destroy(ctx);
    }
}

static bool open_ctx_expired(const BloodAudioOpenCtx *ctx) {
    return deadline_expired(&ctx->abandoned_flag, ctx->deadline_ns);
}

static int32_t resolve_device(
    const BloodAudioOpenCtx *ctx,
    AudioDeviceID *out_dev_id,
    int32_t *out_os_err
) {
    *out_dev_id = kAudioObjectUnknown;
    const BloodMacApi *api = &ctx->api;
    AudioDeviceID dev_id = kAudioObjectUnknown;
    UInt32 sz = (UInt32)sizeof(dev_id);

    if (ctx->is_default) {
        AudioObjectPropertyAddress addr = {
            .mSelector = (ctx->dir == BLOOD_AUDIO_DIR_OUTPUT)
                ? kAudioHardwarePropertyDefaultOutputDevice
                : kAudioHardwarePropertyDefaultInputDevice,
            .mScope = kAudioObjectPropertyScopeGlobal,
            .mElement = BLOOD_AUDIO_ELEMENT_MAIN,
        };
        OSStatus os_st = api->object_get_data(
            kAudioObjectSystemObject, &addr, 0u, NULL, &sz, &dev_id);
        if (os_st != noErr) {
            *out_os_err = (int32_t)os_st;
            return map_osstatus(os_st, false, false, true);
        }
        if (sz != (UInt32)sizeof(dev_id) || dev_id == kAudioObjectUnknown) {
            return BLOOD_AUDIO_ERR_NO_DEVICE;
        }
        *out_dev_id = dev_id;
        return BLOOD_AUDIO_OK;
    }

    CFStringRef uid = CFStringCreateWithBytes(
        kCFAllocatorDefault,
        (const UInt8 *)ctx->device_id,
        (CFIndex)ctx->device_id_len,
        kCFStringEncodingUTF8,
        false);
    if (uid == NULL) {
        return BLOOD_AUDIO_ERR_INVALID;
    }
    AudioObjectPropertyAddress addr = {
        .mSelector = kAudioHardwarePropertyTranslateUIDToDevice,
        .mScope = kAudioObjectPropertyScopeGlobal,
        .mElement = BLOOD_AUDIO_ELEMENT_MAIN,
    };
    OSStatus os_st = api->object_get_data(
        kAudioObjectSystemObject, &addr, (UInt32)sizeof(CFStringRef), &uid, &sz, &dev_id);
    CFRelease(uid);

    if (os_st != noErr) {
        *out_os_err = (int32_t)os_st;
        if (os_st == kAudioHardwareUnknownPropertyError ||
            os_st == kAudioHardwareBadObjectError ||
            os_st == kAudioHardwareBadDeviceError) {
            return BLOOD_AUDIO_ERR_NOT_FOUND;
        }
        return map_osstatus(os_st, false, false, false);
    }
    if (sz != (UInt32)sizeof(dev_id) || dev_id == kAudioObjectUnknown) {
        return BLOOD_AUDIO_ERR_NOT_FOUND;
    }
    *out_dev_id = dev_id;
    return BLOOD_AUDIO_OK;
}

static int32_t verify_device_alive(
    const BloodMacApi *api,
    AudioDeviceID dev_id,
    bool is_default,
    bool post_register,
    const _Atomic uint32_t *abandoned_flag,
    uint64_t deadline_ns,
    int32_t *out_os_err
) {
    AudioObjectPropertyAddress alive_addr = {
        .mSelector = kAudioDevicePropertyDeviceIsAlive,
        .mScope = kAudioObjectPropertyScopeGlobal,
        .mElement = BLOOD_AUDIO_ELEMENT_MAIN,
    };
    if (!api->object_has_property(dev_id, &alive_addr)) {
        return BLOOD_AUDIO_OK;
    }
    if (deadline_expired(abandoned_flag, deadline_ns)) {
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }
    UInt32 alive = 0u;
    UInt32 sz = (UInt32)sizeof(alive);
    OSStatus os_st = api->object_get_data(dev_id, &alive_addr, 0u, NULL, &sz, &alive);
    if (os_st != noErr) {
        *out_os_err = (int32_t)os_st;
        if (post_register && is_fatal_device_osstatus(os_st)) {
            return BLOOD_AUDIO_ERR_DISCONNECTED;
        }
        return map_osstatus(os_st, false, post_register, is_default);
    }
    if (sz != (UInt32)sizeof(alive) || alive == 0u) {
        if (post_register) {
            return BLOOD_AUDIO_ERR_DISCONNECTED;
        }
        return is_default ? BLOOD_AUDIO_ERR_NO_DEVICE : BLOOD_AUDIO_ERR_NOT_FOUND;
    }
    return BLOOD_AUDIO_OK;
}

static int32_t open_macos_stream(
    BloodAudioOpenCtx *ctx,
    BloodAudioStream **out_stream,
    int32_t *out_os_err
) {
    *out_stream = NULL;
    *out_os_err = 0;
    const BloodMacApi *api = &ctx->api;

    if (open_ctx_expired(ctx)) {
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }

    /* Drain any quarantined streams inside the bounded open helper thread and cap growth. */
    quarantine_drain_until(&ctx->abandoned_flag, ctx->deadline_ns);
    if (open_ctx_expired(ctx)) {
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }
    if (quarantine_count_get() >= BLOOD_AUDIO_MAX_QUARANTINED) {
        return BLOOD_AUDIO_ERR_BUSY;
    }

    /* For capture, verify read-only microphone authorization first (never prompt TCC). */
    if (ctx->dir == BLOOD_AUDIO_DIR_INPUT) {
        AVAuthorizationStatus auth_st = api->av_audio_auth_status();
        int32_t auth_rc = map_av_auth_status(auth_st);
        if (auth_rc != BLOOD_AUDIO_OK) {
            return auth_rc;
        }
    }

    if (open_ctx_expired(ctx)) {
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }

    AudioDeviceID dev_id = kAudioObjectUnknown;
    int32_t rc = resolve_device(ctx, &dev_id, out_os_err);
    if (rc != BLOOD_AUDIO_OK) {
        return rc;
    }

    if (open_ctx_expired(ctx)) {
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }
    rc = verify_device_alive(
        api, dev_id, ctx->is_default, false, &ctx->abandoned_flag, ctx->deadline_ns, out_os_err);
    if (rc != BLOOD_AUDIO_OK) {
        return rc;
    }

    if (open_ctx_expired(ctx)) {
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }
    uint32_t dev_channels = 0u;
    bool ch_expired = false;
    OSStatus ch_st = query_device_channels(
        api, dev_id, scope_for_dir(ctx->dir), &dev_channels,
        &ctx->abandoned_flag, ctx->deadline_ns, &ch_expired);
    if (ch_expired) {
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }
    if (ch_st != noErr) {
        *out_os_err = (int32_t)ch_st;
        return map_osstatus(ch_st, false, false, ctx->is_default);
    }
    if (dev_channels == 0u) {
        return ctx->is_default ? BLOOD_AUDIO_ERR_NO_DEVICE : BLOOD_AUDIO_ERR_NOT_FOUND;
    }
    uint16_t hw_ch = (dev_channels > BLOOD_AUDIO_MAX_CHANNELS)
        ? (uint16_t)BLOOD_AUDIO_MAX_CHANNELS
        : (uint16_t)dev_channels;

    if (open_ctx_expired(ctx)) {
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }
    uint32_t observed_dev_rate = 0u;
    bool has_observed_rate = (query_device_nominal_rate(api, dev_id, &observed_dev_rate) == noErr);
    uint32_t fallback_rate = has_observed_rate ? observed_dev_rate : BLOOD_AUDIO_DEFAULT_RATE;

    if (open_ctx_expired(ctx)) {
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }

    /* Instantiate AUHAL AudioUnit only after TCC, UID lookup, liveness, and direction checks. */
    AudioComponentDescription desc;
    memset(&desc, 0, sizeof(desc));
    desc.componentType = kAudioUnitType_Output;
    desc.componentSubType = kAudioUnitSubType_HALOutput;
    desc.componentManufacturer = kAudioUnitManufacturer_Apple;
    AudioComponent comp = api->comp_find_next(NULL, &desc);
    if (comp == NULL) {
        return BLOOD_AUDIO_ERR_UNSUPPORTED;
    }

    /* Allocate the owning stream BEFORE `comp_instance_new` so every instantiated AudioUnit
     * flows through `stream_destroy` (and quarantine recovery if disposal ever fails). */
    void *raw = NULL;
    if (posix_memalign(&raw, 64u, sizeof(BloodAudioStream)) != 0 || raw == NULL) {
        return BLOOD_AUDIO_ERR_BACKEND;
    }
    BloodAudioStream *s = (BloodAudioStream *)raw;
    memset(s, 0, sizeof(*s));
    s->api = ctx->api;
    s->device_id = dev_id;
    s->dir = ctx->dir;
    s->has_hw_sample_rate = has_observed_rate;
    s->hw_sample_rate = observed_dev_rate;
    s->hw_channels = dev_channels;
    atomic_init(&s->closing, 0u);
    atomic_init(&s->paused, 0u);
    atomic_init(&s->state, BLOOD_AUDIO_STATE_RUNNING);
    atomic_init(&s->inflight_app_frames, 0u);

    if (open_ctx_expired(ctx)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }
    AudioUnit unit = NULL;
    OSStatus os_st = api->comp_instance_new(comp, &unit);
    if (os_st != noErr || unit == NULL) {
        if (unit != NULL) {
            s->unit = unit;
        }
        *out_os_err = (int32_t)os_st;
        stream_destroy_ex(s, false);
        return (os_st != noErr) ? map_osstatus(os_st, false, false, ctx->is_default)
                                : BLOOD_AUDIO_ERR_BACKEND;
    }
    s->unit = unit;

    if (open_ctx_expired(ctx)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }

    /* EnableIO must be configured before setting CurrentDevice on AUHAL. */
    UInt32 enable_out = (ctx->dir == BLOOD_AUDIO_DIR_OUTPUT) ? 1u : 0u;
    UInt32 enable_in = (ctx->dir == BLOOD_AUDIO_DIR_INPUT) ? 1u : 0u;
    AudioUnitScope first_scope = (ctx->dir == BLOOD_AUDIO_DIR_INPUT)
        ? kAudioUnitScope_Input : kAudioUnitScope_Output;
    AudioUnitElement first_elem = (ctx->dir == BLOOD_AUDIO_DIR_INPUT) ? 1u : 0u;
    UInt32 first_val = (ctx->dir == BLOOD_AUDIO_DIR_INPUT) ? enable_in : enable_out;
    AudioUnitScope second_scope = (ctx->dir == BLOOD_AUDIO_DIR_INPUT)
        ? kAudioUnitScope_Output : kAudioUnitScope_Input;
    AudioUnitElement second_elem = (ctx->dir == BLOOD_AUDIO_DIR_INPUT) ? 0u : 1u;
    UInt32 second_val = (ctx->dir == BLOOD_AUDIO_DIR_INPUT) ? enable_out : enable_in;

    os_st = api->unit_set_property(
        unit, kAudioOutputUnitProperty_EnableIO, first_scope, first_elem,
        &first_val, (UInt32)sizeof(first_val));
    if (os_st != noErr) {
        *out_os_err = (int32_t)os_st;
        stream_destroy_ex(s, false);
        return map_osstatus(os_st, false, false, ctx->is_default);
    }
    if (open_ctx_expired(ctx)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }
    os_st = api->unit_set_property(
        unit, kAudioOutputUnitProperty_EnableIO, second_scope, second_elem,
        &second_val, (UInt32)sizeof(second_val));
    if (os_st != noErr) {
        *out_os_err = (int32_t)os_st;
        stream_destroy_ex(s, false);
        return map_osstatus(os_st, false, false, ctx->is_default);
    }
    if (open_ctx_expired(ctx)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }

    os_st = api->unit_set_property(
        unit, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0u,
        &dev_id, (UInt32)sizeof(dev_id));
    if (os_st != noErr) {
        *out_os_err = (int32_t)os_st;
        stream_destroy_ex(s, false);
        return map_osstatus(os_st, false, false, ctx->is_default);
    }
    if (open_ctx_expired(ctx)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }

    AudioUnitScope hw_scope = (ctx->dir == BLOOD_AUDIO_DIR_OUTPUT)
        ? kAudioUnitScope_Output
        : kAudioUnitScope_Input;
    AudioUnitScope app_scope = (ctx->dir == BLOOD_AUDIO_DIR_OUTPUT)
        ? kAudioUnitScope_Input
        : kAudioUnitScope_Output;
    AudioUnitElement elem = (ctx->dir == BLOOD_AUDIO_DIR_OUTPUT) ? 0u : 1u;

    uint32_t hw_rate = fallback_rate;
    AudioStreamBasicDescription hw_asbd;
    memset(&hw_asbd, 0, sizeof(hw_asbd));
    UInt32 asbd_sz = (UInt32)sizeof(hw_asbd);
    if (api->unit_get_property(
            unit, kAudioUnitProperty_StreamFormat, hw_scope, elem, &hw_asbd, &asbd_sz) == noErr &&
        asbd_sz == (UInt32)sizeof(hw_asbd)) {
        if (isfinite(hw_asbd.mSampleRate) &&
            hw_asbd.mSampleRate >= (double)BLOOD_AUDIO_MIN_RATE &&
            hw_asbd.mSampleRate <= (double)BLOOD_AUDIO_MAX_RATE) {
            long long r = llround(hw_asbd.mSampleRate);
            if (r >= (long long)BLOOD_AUDIO_MIN_RATE && r <= (long long)BLOOD_AUDIO_MAX_RATE) {
                hw_rate = (uint32_t)r;
                if (!s->has_hw_sample_rate) {
                    /* Preserve validated hardware-side rate as provisional baseline so a first
                     * post-open rate change cannot be silently accepted as the baseline. */
                    s->hw_sample_rate = hw_rate;
                    s->has_hw_sample_rate = true;
                }
            }
        }
        if (hw_asbd.mChannelsPerFrame >= 1u &&
            hw_asbd.mChannelsPerFrame <= BLOOD_AUDIO_MAX_CHANNELS) {
            hw_ch = (uint16_t)hw_asbd.mChannelsPerFrame;
        }
    }

    uint32_t want_rate = (ctx->req_rate != 0u) ? ctx->req_rate : hw_rate;
    uint16_t want_ch = (ctx->req_channels != 0u) ? ctx->req_channels : hw_ch;
    bool fmt_expired = false;
    os_st = try_set_stream_format(
        api, unit, app_scope, elem, want_rate, want_ch, hw_rate, hw_ch,
        &ctx->abandoned_flag, ctx->deadline_ns, &fmt_expired);
    if (fmt_expired) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }
    if (os_st != noErr) {
        *out_os_err = (int32_t)os_st;
        stream_destroy_ex(s, false);
        return map_osstatus(os_st, true, false, ctx->is_default);
    }
    if (open_ctx_expired(ctx)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }

    AudioStreamBasicDescription actual_asbd;
    memset(&actual_asbd, 0, sizeof(actual_asbd));
    asbd_sz = (UInt32)sizeof(actual_asbd);
    os_st = api->unit_get_property(
        unit, kAudioUnitProperty_StreamFormat, app_scope, elem, &actual_asbd, &asbd_sz);
    if (os_st != noErr || asbd_sz != (UInt32)sizeof(actual_asbd)) {
        *out_os_err = (int32_t)os_st;
        stream_destroy_ex(s, false);
        return (os_st != noErr) ? map_osstatus(os_st, true, false, ctx->is_default)
                                : BLOOD_AUDIO_ERR_FORMAT;
    }

    uint32_t actual_rate = 0u;
    uint16_t actual_ch = 0u;
    bool actual_non_interleaved = false;
    if (!validate_actual_asbd(&actual_asbd, &actual_rate, &actual_ch, &actual_non_interleaved)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_FORMAT;
    }
    s->sample_rate = actual_rate;
    s->channels = actual_ch;
    s->out_non_interleaved = (ctx->dir == BLOOD_AUDIO_DIR_OUTPUT) && actual_non_interleaved;
    s->in_non_interleaved = (ctx->dir == BLOOD_AUDIO_DIR_INPUT) && actual_non_interleaved;

    if (!atomic_is_lock_free(&s->closing) || !atomic_is_lock_free(&s->paused) ||
        !atomic_is_lock_free(&s->state) || !atomic_is_lock_free(&s->inflight_app_frames)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_UNSUPPORTED;
    }

    if (pthread_mutex_init(&s->io_mu, NULL) != 0) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_BACKEND;
    }
    s->io_mu_init = true;
    if (pthread_cond_init(&s->io_cv, NULL) != 0) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_BACKEND;
    }
    s->io_cv_init = true;

    uint64_t min_frames = ((uint64_t)actual_rate * (uint64_t)ctx->buffer_ms + 999u) / 1000u;
    if (min_frames == 0u) {
        min_frames = 1u;
    }
    rc = blood_audio_ring_init(&s->ring, min_frames, (uint32_t)actual_ch);
    if (rc != BLOOD_AUDIO_OK) {
        stream_destroy_ex(s, false);
        return rc;
    }
    s->ring_init = true;
    if (!atomic_is_lock_free(&s->ring.dropped_frames) || !atomic_is_lock_free(&s->ring.xruns)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_UNSUPPORTED;
    }

    rc = blood_audio_signal_init(&s->signal);
    if (rc != BLOOD_AUDIO_OK) {
        stream_destroy_ex(s, false);
        return rc;
    }
    s->signal_init = true;

    if (open_ctx_expired(ctx)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }

    AURenderCallbackStruct cb;
    memset(&cb, 0, sizeof(cb));
    cb.inputProcRefCon = s;
    if (ctx->dir == BLOOD_AUDIO_DIR_OUTPUT) {
        cb.inputProc = mac_render_callback;
        os_st = api->unit_set_property(
            unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0u,
            &cb, (UInt32)sizeof(cb));
    } else {
        cb.inputProc = mac_input_callback;
        os_st = api->unit_set_property(
            unit, kAudioOutputUnitProperty_SetInputCallback, kAudioUnitScope_Global, 0u,
            &cb, (UInt32)sizeof(cb));
    }
    if (os_st != noErr) {
        *out_os_err = (int32_t)os_st;
        stream_destroy_ex(s, false);
        return map_osstatus(os_st, false, false, ctx->is_default);
    }

    if (open_ctx_expired(ctx)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }
    os_st = api->unit_initialize(unit);
    if (os_st != noErr) {
        *out_os_err = (int32_t)os_st;
        stream_destroy_ex(s, false);
        return map_osstatus(os_st, false, false, ctx->is_default);
    }
    s->unit_initialized = true;

    if (open_ctx_expired(ctx)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }

    UInt32 max_slice = BLOOD_AUDIO_DEFAULT_SLICE_FRAMES;
    UInt32 slice_sz = (UInt32)sizeof(max_slice);
    if (api->unit_get_property(
            unit, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0u,
            &max_slice, &slice_sz) != noErr ||
        slice_sz != (UInt32)sizeof(max_slice) || max_slice == 0u) {
        max_slice = BLOOD_AUDIO_DEFAULT_SLICE_FRAMES;
    }
    if (max_slice < BLOOD_AUDIO_MIN_SLICE_FRAMES) {
        max_slice = BLOOD_AUDIO_MIN_SLICE_FRAMES;
    }

    uint64_t cap64 = BLOOD_AUDIO_MAX_RING_BYTES / ((uint64_t)actual_ch * (uint64_t)sizeof(float));
    uint32_t max_allowed = (cap64 < (uint64_t)BLOOD_AUDIO_MAX_SLICE_FRAMES)
        ? (uint32_t)cap64
        : BLOOD_AUDIO_MAX_SLICE_FRAMES;
    if (max_allowed == 0u) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_FORMAT;
    }

    if (ctx->dir == BLOOD_AUDIO_DIR_INPUT && max_slice > max_allowed) {
        /* AUHAL requires the unit to be uninitialized to change MaximumFramesPerSlice. Lower it
         * and re-initialize; preserve exact mapped status & os_error on unrelated failures. */
        if (open_ctx_expired(ctx)) {
            stream_destroy_ex(s, false);
            return BLOOD_AUDIO_ERR_TIMEOUT;
        }
        OSStatus un_st = api->unit_uninitialize(unit);
        if (un_st != noErr) {
            *out_os_err = (int32_t)un_st;
            stream_destroy_ex(s, false);
            return map_osstatus(un_st, false, false, ctx->is_default);
        }
        s->unit_initialized = false;
        if (open_ctx_expired(ctx)) {
            stream_destroy_ex(s, false);
            return BLOOD_AUDIO_ERR_TIMEOUT;
        }
        UInt32 capped = max_allowed;
        OSStatus set_st = api->unit_set_property(
            unit, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0u,
            &capped, (UInt32)sizeof(capped));
        if (set_st != noErr) {
            *out_os_err = (int32_t)set_st;
            stream_destroy_ex(s, false);
            return map_osstatus(set_st, true, false, ctx->is_default);
        }
        if (open_ctx_expired(ctx)) {
            stream_destroy_ex(s, false);
            return BLOOD_AUDIO_ERR_TIMEOUT;
        }
        os_st = api->unit_initialize(unit);
        if (os_st != noErr) {
            *out_os_err = (int32_t)os_st;
            stream_destroy_ex(s, false);
            return map_osstatus(os_st, false, false, ctx->is_default);
        }
        s->unit_initialized = true;
        if (open_ctx_expired(ctx)) {
            stream_destroy_ex(s, false);
            return BLOOD_AUDIO_ERR_TIMEOUT;
        }
        UInt32 verify_slice = 0u;
        UInt32 verify_sz = (UInt32)sizeof(verify_slice);
        OSStatus get_st = api->unit_get_property(
            unit, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0u,
            &verify_slice, &verify_sz);
        if (get_st != noErr) {
            *out_os_err = (int32_t)get_st;
            stream_destroy_ex(s, false);
            return map_osstatus(get_st, true, false, ctx->is_default);
        }
        if (verify_sz != (UInt32)sizeof(verify_slice) ||
            verify_slice == 0u || verify_slice > max_allowed) {
            stream_destroy_ex(s, false);
            return BLOOD_AUDIO_ERR_FORMAT;
        }
        max_slice = verify_slice;
    } else if (max_slice > max_allowed) {
        max_slice = max_allowed;
    }
    s->max_frames_per_slice = max_slice;

    if (ctx->dir == BLOOD_AUDIO_DIR_INPUT) {
        size_t scratch_samples = (size_t)max_slice * (size_t)actual_ch;
        s->in_scratch = (float *)calloc(scratch_samples, sizeof(float));
        if (s->in_scratch == NULL) {
            stream_destroy_ex(s, false);
            return BLOOD_AUDIO_ERR_BACKEND;
        }
        if (s->in_non_interleaved) {
            s->in_planar_scratch = (float *)calloc(scratch_samples, sizeof(float));
            if (s->in_planar_scratch == NULL) {
                stream_destroy_ex(s, false);
                return BLOOD_AUDIO_ERR_BACKEND;
            }
        }
    } else {
        uint32_t out_chunk = (max_slice < BLOOD_AUDIO_OUT_CHUNK_FRAMES)
            ? max_slice
            : BLOOD_AUDIO_OUT_CHUNK_FRAMES;
        size_t scratch_samples = (size_t)out_chunk * (size_t)actual_ch;
        s->out_scratch = (float *)calloc(scratch_samples, sizeof(float));
        if (s->out_scratch == NULL) {
            stream_destroy_ex(s, false);
            return BLOOD_AUDIO_ERR_BACKEND;
        }
        s->out_scratch_frames = out_chunk;
    }

    if (open_ctx_expired(ctx)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }
    pending_removals_drain_until(&ctx->abandoned_flag, ctx->deadline_ns);
    if (open_ctx_expired(ctx)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }
    if (!listener_register(s, &s->listener_idx, &s->listener_token)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_BUSY;
    }
    s->listener_registered = true;
    if (open_ctx_expired(ctx)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }
    void *client_data = (void *)(uintptr_t)s->listener_token;

    AudioObjectPropertyAddress restart_addr = {
        .mSelector = kAudioHardwarePropertyServiceRestarted,
        .mScope = kAudioObjectPropertyScopeGlobal,
        .mElement = BLOOD_AUDIO_ELEMENT_MAIN,
    };
    os_st = api->object_add_listener(
        kAudioObjectSystemObject, &restart_addr, mac_property_listener, client_data);
    if (os_st != noErr) {
        *out_os_err = (int32_t)os_st;
        stream_destroy_ex(s, false);
        return map_osstatus(os_st, false, false, ctx->is_default);
    }
    s->listener_restart_added = true;

    if (open_ctx_expired(ctx)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }
    AudioObjectPropertyAddress alive_addr = {
        .mSelector = kAudioDevicePropertyDeviceIsAlive,
        .mScope = kAudioObjectPropertyScopeGlobal,
        .mElement = BLOOD_AUDIO_ELEMENT_MAIN,
    };
    os_st = api->object_add_listener(dev_id, &alive_addr, mac_property_listener, client_data);
    if (os_st != noErr) {
        *out_os_err = (int32_t)os_st;
        stream_destroy_ex(s, false);
        return map_osstatus(os_st, false, false, ctx->is_default);
    }
    s->listener_alive_added = true;

    if (open_ctx_expired(ctx)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }
    AudioObjectPropertyAddress rate_addr = {
        .mSelector = kAudioDevicePropertyNominalSampleRate,
        .mScope = kAudioObjectPropertyScopeGlobal,
        .mElement = BLOOD_AUDIO_ELEMENT_MAIN,
    };
    if (api->object_has_property(dev_id, &rate_addr)) {
        if (open_ctx_expired(ctx)) {
            stream_destroy_ex(s, false);
            return BLOOD_AUDIO_ERR_TIMEOUT;
        }
        os_st = api->object_add_listener(dev_id, &rate_addr, mac_property_listener, client_data);
        if (os_st != noErr) {
            *out_os_err = (int32_t)os_st;
            stream_destroy_ex(s, false);
            return map_osstatus(os_st, false, false, ctx->is_default);
        }
        s->listener_rate_added = true;
    }

    if (open_ctx_expired(ctx)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }
    AudioObjectPropertyAddress cfg_addr = {
        .mSelector = kAudioDevicePropertyStreamConfiguration,
        .mScope = scope_for_dir(ctx->dir),
        .mElement = BLOOD_AUDIO_ELEMENT_MAIN,
    };
    if (api->object_has_property(dev_id, &cfg_addr)) {
        if (open_ctx_expired(ctx)) {
            stream_destroy_ex(s, false);
            return BLOOD_AUDIO_ERR_TIMEOUT;
        }
        os_st = api->object_add_listener(dev_id, &cfg_addr, mac_property_listener, client_data);
        if (os_st != noErr) {
            *out_os_err = (int32_t)os_st;
            stream_destroy_ex(s, false);
            return map_osstatus(os_st, false, false, ctx->is_default);
        }
        s->listener_cfg_added = true;
    }

    /* Re-verify device liveness, baseline rate, and channel count AFTER installing listeners so
     * changes during the discovery-to-listener window cannot go unnoticed. Preserve exact status
     * mappings and `os_error` for unrelated query failures (e.g. OOM, `NotReady`). */
    if (open_ctx_expired(ctx)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }
    rc = verify_device_alive(
        api, dev_id, ctx->is_default, true, &ctx->abandoned_flag, ctx->deadline_ns, out_os_err);
    if (rc != BLOOD_AUDIO_OK) {
        stream_destroy_ex(s, false);
        return rc;
    }
    if (open_ctx_expired(ctx)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }
    uint32_t recheck_rate = 0u;
    OSStatus rr_st = query_device_nominal_rate(api, dev_id, &recheck_rate);
    if (rr_st == noErr) {
        (void)pthread_mutex_lock(&g_listener_mu);
        if (!s->has_hw_sample_rate) {
            s->hw_sample_rate = recheck_rate;
            s->has_hw_sample_rate = true;
        } else if (recheck_rate != s->hw_sample_rate) {
            (void)pthread_mutex_unlock(&g_listener_mu);
            stream_destroy_ex(s, false);
            return BLOOD_AUDIO_ERR_DISCONNECTED;
        }
        (void)pthread_mutex_unlock(&g_listener_mu);
    } else if (is_fatal_device_osstatus(rr_st)) {
        *out_os_err = (int32_t)rr_st;
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_DISCONNECTED;
    } else if (rr_st != kAudioHardwareUnknownPropertyError &&
               rr_st != kAudioHardwareUnsupportedOperationError) {
        /* Fail closed on any persistent/non-unsupported nominal-rate recheck error regardless of
         * whether an earlier baseline was observed so an unverified rate change cannot pass open. */
        *out_os_err = (int32_t)rr_st;
        stream_destroy_ex(s, false);
        return map_osstatus(rr_st, false, true, ctx->is_default);
    }

    if (open_ctx_expired(ctx)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }
    uint32_t recheck_ch = 0u;
    bool rch_expired = false;
    OSStatus rc_st = query_device_channels(
        api, dev_id, scope_for_dir(ctx->dir), &recheck_ch,
        &ctx->abandoned_flag, ctx->deadline_ns, &rch_expired);
    if (rch_expired) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }
    if (rc_st != noErr) {
        *out_os_err = (int32_t)rc_st;
        stream_destroy_ex(s, false);
        return is_fatal_device_osstatus(rc_st)
            ? BLOOD_AUDIO_ERR_DISCONNECTED
            : map_osstatus(rc_st, false, true, ctx->is_default);
    }
    if (recheck_ch != dev_channels) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_DISCONNECTED;
    }
    if (atomic_load_explicit(&s->state, memory_order_acquire) == BLOOD_AUDIO_STATE_DISCONNECTED) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_DISCONNECTED;
    }

    /* Mutex-synchronized start-commit vs abandon gate (never holds `ctx->mu` across start). */
    (void)pthread_mutex_lock(&ctx->mu);
    if (ctx->abandoned || (ctx->deadline_ns != UINT64_MAX && now_monotonic_ns() >= ctx->deadline_ns)) {
        (void)pthread_mutex_unlock(&ctx->mu);
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }
    ctx->starting = true;
    (void)pthread_mutex_unlock(&ctx->mu);

    s->unit_start_attempted = true;
    os_st = api->unit_start(unit);
    if (os_st != noErr) {
        *out_os_err = (int32_t)os_st;
        stream_destroy_ex(s, false);
        return map_osstatus(os_st, false, false, ctx->is_default);
    }

    if (open_ctx_expired(ctx)) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_TIMEOUT;
    }
    if (atomic_load_explicit(&s->state, memory_order_acquire) == BLOOD_AUDIO_STATE_DISCONNECTED) {
        stream_destroy_ex(s, false);
        return BLOOD_AUDIO_ERR_DISCONNECTED;
    }

    *out_stream = s;
    return BLOOD_AUDIO_OK;
}

static void *mac_open_helper_main(void *arg) {
    (void)cancel_disable();
    BloodAudioOpenCtx *ctx = (BloodAudioOpenCtx *)arg;
    BloodAudioStream *stream = NULL;
    int32_t os_err = 0;
    int32_t status = open_macos_stream(ctx, &stream, &os_err);

    (void)pthread_mutex_lock(&ctx->mu);
    if (ctx->abandoned) {
        open_ctx_release_locked(ctx, false);
        stream_destroy_ex(stream, false);
        (void)atomic_fetch_sub_explicit(&g_orphaned_opens, 1u, memory_order_acq_rel);
        open_permit_release();
        return NULL;
    }
    ctx->status = status;
    ctx->os_error = os_err;
    ctx->stream = stream;
    ctx->open_done = true;
    (void)pthread_cond_signal(&ctx->cv);
    if (status != BLOOD_AUDIO_OK || stream == NULL) {
        open_ctx_release_locked(ctx, false);
        return NULL;
    }
    while (!ctx->caller_released) {
        (void)pthread_cond_wait(&ctx->cv, &ctx->mu);
    }
    bool keep = ctx->keep_stream;
    if (keep) {
        open_ctx_release_locked(ctx, false);
        return NULL;
    }
    (void)pthread_mutex_unlock(&ctx->mu);

    /* Handle table allocation failed; tear down on detached helper so caller stays bounded. */
    stream_destroy_ex(stream, false);
    (void)pthread_mutex_lock(&ctx->mu);
    bool ab = ctx->abandoned;
    ctx->abort_done = true;
    if (!ab) {
        (void)pthread_cond_signal(&ctx->cv);
    }
    open_ctx_release_locked(ctx, false);
    if (ab) {
        (void)atomic_fetch_sub_explicit(&g_orphaned_opens, 1u, memory_order_acq_rel);
        open_permit_release();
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
    uint64_t deadline_ns = deadline_ns_from_ms((uint64_t)eff_timeout_ms);

    int old_cancel = cancel_disable();

    int32_t table_rc = BLOOD_AUDIO_OK;
    BloodAudioTable *table = table_get(&table_rc);
    if (table == NULL) {
        cancel_restore(old_cancel);
        return table_rc;
    }

    BloodMacApi api;
    if (!mac_get_api(&api)) {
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
    ctx->deadline_ns = deadline_ns;
    ctx->is_default = is_default;
    atomic_init(&ctx->abandoned_flag, 0u);
    if (!is_default && device_id_len > 0u) {
        memcpy(ctx->device_id, device_id_ptr, device_id_len);
        ctx->device_id_len = device_id_len;
    }

    if (pthread_mutex_init(&ctx->mu, NULL) != 0) {
        open_ctx_destroy(ctx);
        open_permit_release();
        cancel_restore(old_cancel);
        return BLOOD_AUDIO_ERR_BACKEND;
    }
    ctx->mu_init = true;
    if (pthread_cond_init(&ctx->cv, NULL) != 0) {
        open_ctx_destroy(ctx);
        open_permit_release();
        cancel_restore(old_cancel);
        return BLOOD_AUDIO_ERR_BACKEND;
    }
    ctx->cv_init = true;

    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) {
        open_ctx_destroy(ctx);
        open_permit_release();
        cancel_restore(old_cancel);
        return BLOOD_AUDIO_ERR_BACKEND;
    }
    (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t thread;
    int create_rc = pthread_create(&thread, &attr, mac_open_helper_main, ctx);
    (void)pthread_attr_destroy(&attr);
    if (create_rc != 0) {
        open_ctx_destroy(ctx);
        open_permit_release();
        cancel_restore(old_cancel);
        return BLOOD_AUDIO_ERR_BACKEND;
    }

    int wait_rc = 0;
    (void)pthread_mutex_lock(&ctx->mu);
    while (!ctx->open_done) {
        wait_rc = cond_timedwait_until_ns(&ctx->cv, &ctx->mu, deadline_ns);
        if (wait_rc == ETIMEDOUT || (wait_rc != 0 && wait_rc != EINTR)) {
            break;
        }
    }
    if (!ctx->open_done) {
        atomic_store_explicit(&ctx->abandoned_flag, 1u, memory_order_release);
        (void)atomic_fetch_add_explicit(&g_orphaned_opens, 1u, memory_order_acq_rel);
        ctx->abandoned = true;
        open_ctx_release_locked(ctx, true);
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
    if (status != BLOOD_AUDIO_OK || stream == NULL) {
        open_ctx_release_locked(ctx, true);
        open_permit_release();
        cancel_restore(old_cancel);
        out->os_error = os_err;
        return (status != BLOOD_AUDIO_OK) ? status : BLOOD_AUDIO_ERR_BACKEND;
    }
    (void)pthread_mutex_unlock(&ctx->mu);

    /* Copy negotiated metadata before exposing the handle in `g_table`. */
    uint32_t sample_rate = stream->sample_rate;
    uint16_t channels = stream->channels;
    uint64_t capacity_frames = stream->ring.cap_frames;

    uint64_t handle = 0u;
    int32_t alloc_rc = blood_audio_table_alloc(table, stream, stream_wake_close, &handle);

    (void)pthread_mutex_lock(&ctx->mu);
    ctx->keep_stream = (alloc_rc == BLOOD_AUDIO_OK);
    ctx->caller_released = true;
    (void)pthread_cond_signal(&ctx->cv);
    if (alloc_rc != BLOOD_AUDIO_OK) {
        while (!ctx->abort_done) {
            int awrc = cond_timedwait_until_ns(&ctx->cv, &ctx->mu, deadline_ns);
            if (awrc == ETIMEDOUT || (awrc != 0 && awrc != EINTR)) {
                break;
            }
        }
        if (!ctx->abort_done) {
            atomic_store_explicit(&ctx->abandoned_flag, 1u, memory_order_release);
            (void)atomic_fetch_add_explicit(&g_orphaned_opens, 1u, memory_order_acq_rel);
            ctx->abandoned = true;
            open_ctx_release_locked(ctx, true);
            cancel_restore(old_cancel);
            return alloc_rc;
        }
    }
    open_ctx_release_locked(ctx, true);
    open_permit_release();
    cancel_restore(old_cancel);

    if (alloc_rc != BLOOD_AUDIO_OK) {
        return alloc_rc;
    }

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
    uint64_t deadline_ns = deadline_ns_from_ms(timeout_ms);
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

    rc = stream_io_lock_until(s, timeout_ms, deadline_ns, false);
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
    uint64_t deadline_ns = deadline_ns_from_ms(timeout_ms);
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

    rc = stream_io_lock_until(s, timeout_ms, deadline_ns, false);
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
    cancel_restore(old_cancel);
    return rc;
}

int32_t blood_audio_drain(uint64_t handle, uint64_t timeout_ms) {
    uint64_t deadline_ns = deadline_ns_from_ms(timeout_ms);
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

    rc = stream_io_lock_until(s, timeout_ms, deadline_ns, true);
    if (rc != BLOOD_AUDIO_OK) {
        if (rc == BLOOD_AUDIO_ERR_TIMEOUT &&
            atomic_load_explicit(&s->state, memory_order_acquire) ==
                BLOOD_AUDIO_STATE_DISCONNECTED) {
            rc = BLOOD_AUDIO_ERR_DISCONNECTED;
        }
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
    cancel_restore(old_cancel);
    return rc;
}

int32_t blood_audio_set_paused(uint64_t handle, uint32_t paused) {
    if (paused > 1u) {
        return BLOOD_AUDIO_ERR_INVALID;
    }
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
        atomic_store_explicit(&s->paused, paused, memory_order_release);
        if (paused != 0u) {
            (void)pthread_mutex_lock(&s->io_mu);
            (void)pthread_cond_broadcast(&s->io_cv);
            (void)pthread_mutex_unlock(&s->io_mu);
        }
        blood_audio_signal_wake(&s->signal);
        rc = BLOOD_AUDIO_OK;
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
    cancel_restore(old_cancel);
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
    stream_destroy_ex(s, true);
    blood_audio_table_finish_close(table, slot);
    cancel_restore(old_cancel);
}
