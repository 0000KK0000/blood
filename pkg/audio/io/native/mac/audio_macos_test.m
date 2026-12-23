/* Standalone Objective-C/C11 tests for `mac/audio_macos.m` using `-DBLOOD_AUDIO_TEST_HOOKS`.
 *
 * Uses an in-process mock `BloodMacApi` dispatch table for all active-stream tests so zero real
 * `AudioOutputUnitStart` calls happen, zero audio is ever played, and zero TCC dialogs ever pop.
 * The sole test hitting real CoreAudio looks up a bogus nonexistent UID and confirms it fails
 * with `BLOOD_AUDIO_ERR_NOT_FOUND` before creating any `AudioUnit`.
 */
#if !__has_feature(objc_arc)
#error "pkg/audio/io/native/mac/audio_macos_test.m must be compiled with -fobjc-arc"
#endif

#ifndef BLOOD_AUDIO_TEST_HOOKS
#define BLOOD_AUDIO_TEST_HOOKS 1
#endif

#include "audio_macos.m"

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

/* ---------- Mock CoreAudio / AudioToolbox / AVFoundation state ---------- */

#define MOCK_DEV_OUT      ((AudioDeviceID)101u)
#define MOCK_DEV_IN       ((AudioDeviceID)102u)
#define MOCK_DEV_OUT_ONLY ((AudioDeviceID)103u)
#define MOCK_DEV_IN_ONLY  ((AudioDeviceID)104u)
#define MOCK_DEV_DEAD     ((AudioDeviceID)105u)

#define MOCK_MAX_LISTENERS 512u
#define MOCK_MAX_UNITS     128u

typedef struct MockListener {
    bool                            active;
    AudioObjectID                   obj;
    AudioObjectPropertyAddress      addr;
    AudioObjectPropertyListenerProc proc;
    void                           *client_data;
} MockListener;

typedef struct MockUnit {
    bool                        in_use;
    bool                        enable_in_set;
    bool                        enable_out_set;
    UInt32                      enable_in;
    UInt32                      enable_out;
    AudioDeviceID               current_device;
    bool                        device_set_after_enable_io;
    AudioStreamBasicDescription hw_asbd_out;
    AudioStreamBasicDescription hw_asbd_in;
    AudioStreamBasicDescription app_asbd_out;
    AudioStreamBasicDescription app_asbd_in;
    AURenderCallback            render_cb;
    void                       *render_refcon;
    AURenderCallback            input_cb;
    void                       *input_refcon;
    UInt32                      max_slice;
    bool                        initialized;
    bool                        started;
    uint32_t                    fmt_attempts;
} MockUnit;

typedef struct MockState {
    pthread_mutex_t       mu;
    pthread_cond_t        cv;

    AVAuthorizationStatus auth_status;
    AudioDeviceID         default_out;
    AudioDeviceID         default_in;

    UInt32                dev_alive[200];
    uint32_t              dev_out_ch[200];
    uint32_t              dev_in_ch[200];
    double                dev_rate[200];

    bool                  comp_missing;
    UInt32                max_slice;
    uint32_t              reject_first_n_formats;
    bool                  reject_all_interleaved;
    bool                  return_bad_actual_asbd;
    OSStatus              force_format_err;
    OSStatus              force_init_err;
    OSStatus              force_start_err;
    OSStatus              force_stop_err;
    OSStatus              force_dispose_err;
    OSStatus              force_add_listener_err;
    OSStatus              force_remove_listener_err;
    bool                  return_bad_stride_asbd;
    bool                  return_unpacked_asbd;
    bool                  fail_nominal_rate_once;
    OSStatus              force_nominal_rate_err;
    bool                  truncate_stream_cfg;
    bool                  reject_set_max_slice;
    double                mutate_rate_on_add_listener;
    OSStatus              force_alive_err;
    bool                  arm_alive_not_ready_on_add_listener;
    bool                  arm_alive_dead_on_add_listener;
    bool                  arm_rate_not_ready_on_add_listener;
    OSStatus              force_set_max_slice_err;
    uint32_t              stop_order_seq;
    uint32_t              remove_order_seq;
    uint32_t              order_counter;

    bool                  block_init;
    uint32_t              blocked_in_init;
    uint32_t              max_blocked_in_init;

    uint32_t              unit_new_calls;
    uint32_t              unit_init_calls;
    uint32_t              unit_uninit_calls;
    uint32_t              unit_start_calls;
    uint32_t              unit_stop_calls;
    uint32_t              unit_dispose_calls;
    uint32_t              get_data_calls;
    _Atomic uint32_t     *abandon_on_stop;
    AudioDeviceID         block_alive_dev;
    uint32_t              block_alive_entered;
    bool                  block_alive_release;
    uint32_t              block_alive_done;
    uint32_t              unit_render_calls;
    uint32_t              uid_lookup_calls;

    OSStatus              input_render_status;
    bool                  input_render_silence;
    float                 input_render_fill[4096];
    uint32_t              input_render_fill_frames;
    uint32_t              input_render_channels;
    bool                  input_render_planar;

    MockUnit              units[MOCK_MAX_UNITS];
    MockUnit             *last_unit;
    MockListener          listeners[MOCK_MAX_LISTENERS];
} MockState;

static MockState g_mock = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .cv = PTHREAD_COND_INITIALIZER,
};

static AudioStreamBasicDescription mock_make_asbd(double rate, UInt32 ch, bool planar) {
    AudioStreamBasicDescription a;
    memset(&a, 0, sizeof(a));
    a.mSampleRate = rate;
    a.mFormatID = kAudioFormatLinearPCM;
    a.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked |
                     kAudioFormatFlagsNativeEndian;
    if (planar) {
        a.mFormatFlags |= kAudioFormatFlagIsNonInterleaved;
        a.mBytesPerFrame = (UInt32)sizeof(float);
    } else {
        a.mBytesPerFrame = ch * (UInt32)sizeof(float);
    }
    a.mFramesPerPacket = 1u;
    a.mBytesPerPacket = a.mBytesPerFrame;
    a.mChannelsPerFrame = ch;
    a.mBitsPerChannel = 32u;
    return a;
}

static void mock_reset(void) {
    (void)pthread_mutex_lock(&g_mock.mu);
    memset(&g_mock.auth_status, 0, sizeof(g_mock) - offsetof(MockState, auth_status));

    g_mock.auth_status = AVAuthorizationStatusAuthorized;
    g_mock.default_out = MOCK_DEV_OUT;
    g_mock.default_in = MOCK_DEV_IN;
    g_mock.max_slice = 512u;

    g_mock.dev_alive[MOCK_DEV_OUT] = 1u;
    g_mock.dev_out_ch[MOCK_DEV_OUT] = 2u;
    g_mock.dev_in_ch[MOCK_DEV_OUT] = 2u;
    g_mock.dev_rate[MOCK_DEV_OUT] = 48000.0;

    g_mock.dev_alive[MOCK_DEV_IN] = 1u;
    g_mock.dev_out_ch[MOCK_DEV_IN] = 0u;
    g_mock.dev_in_ch[MOCK_DEV_IN] = 2u;
    g_mock.dev_rate[MOCK_DEV_IN] = 48000.0;

    g_mock.dev_alive[MOCK_DEV_OUT_ONLY] = 1u;
    g_mock.dev_out_ch[MOCK_DEV_OUT_ONLY] = 2u;
    g_mock.dev_in_ch[MOCK_DEV_OUT_ONLY] = 0u;
    g_mock.dev_rate[MOCK_DEV_OUT_ONLY] = 48000.0;

    g_mock.dev_alive[MOCK_DEV_IN_ONLY] = 1u;
    g_mock.dev_out_ch[MOCK_DEV_IN_ONLY] = 0u;
    g_mock.dev_in_ch[MOCK_DEV_IN_ONLY] = 1u;
    g_mock.dev_rate[MOCK_DEV_IN_ONLY] = 48000.0;

    g_mock.dev_alive[MOCK_DEV_DEAD] = 0u;
    g_mock.dev_out_ch[MOCK_DEV_DEAD] = 2u;
    g_mock.dev_in_ch[MOCK_DEV_DEAD] = 2u;
    g_mock.dev_rate[MOCK_DEV_DEAD] = 48000.0;

    (void)pthread_mutex_unlock(&g_mock.mu);
}

static AVAuthorizationStatus mock_av_auth(void) {
    (void)pthread_mutex_lock(&g_mock.mu);
    AVAuthorizationStatus st = g_mock.auth_status;
    (void)pthread_mutex_unlock(&g_mock.mu);
    return st;
}

static Boolean mock_has_prop(AudioObjectID obj, const AudioObjectPropertyAddress *addr) {
    (void)pthread_mutex_lock(&g_mock.mu);
    Boolean ok = false;
    if (obj == kAudioObjectSystemObject) {
        ok = (addr->mSelector == kAudioHardwarePropertyDefaultOutputDevice ||
              addr->mSelector == kAudioHardwarePropertyDefaultInputDevice ||
              addr->mSelector == kAudioHardwarePropertyTranslateUIDToDevice ||
              addr->mSelector == kAudioHardwarePropertyServiceRestarted);
    } else if (obj < 200u && (obj == MOCK_DEV_OUT || obj == MOCK_DEV_IN ||
                              obj == MOCK_DEV_OUT_ONLY || obj == MOCK_DEV_IN_ONLY ||
                              obj == MOCK_DEV_DEAD)) {
        ok = (addr->mSelector == kAudioDevicePropertyDeviceIsAlive ||
              addr->mSelector == kAudioDevicePropertyNominalSampleRate ||
              addr->mSelector == kAudioDevicePropertyStreamConfiguration);
    }
    (void)pthread_mutex_unlock(&g_mock.mu);
    return ok;
}

static OSStatus mock_get_data_size(
    AudioObjectID obj,
    const AudioObjectPropertyAddress *addr,
    UInt32 qsz,
    const void *q,
    UInt32 *out_sz
) {
    (void)qsz;
    (void)q;
    (void)pthread_mutex_lock(&g_mock.mu);
    OSStatus st = noErr;
    if (addr->mSelector == kAudioDevicePropertyStreamConfiguration && obj < 200u) {
        uint32_t ch = (addr->mScope == kAudioObjectPropertyScopeOutput)
            ? g_mock.dev_out_ch[obj]
            : g_mock.dev_in_ch[obj];
        if (ch == 0u) {
            *out_sz = (UInt32)offsetof(AudioBufferList, mBuffers);
        } else {
            *out_sz = (UInt32)(offsetof(AudioBufferList, mBuffers) + sizeof(AudioBuffer));
        }
    } else {
        st = kAudioHardwareUnknownPropertyError;
    }
    (void)pthread_mutex_unlock(&g_mock.mu);
    return st;
}

static OSStatus mock_get_data(
    AudioObjectID obj,
    const AudioObjectPropertyAddress *addr,
    UInt32 qsz,
    const void *q,
    UInt32 *io_sz,
    void *out
) {
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.get_data_calls++;
    OSStatus st = noErr;
    if (obj == kAudioObjectSystemObject) {
        if (addr->mSelector == kAudioHardwarePropertyDefaultOutputDevice) {
            *(AudioDeviceID *)out = g_mock.default_out;
            *io_sz = (UInt32)sizeof(AudioDeviceID);
        } else if (addr->mSelector == kAudioHardwarePropertyDefaultInputDevice) {
            *(AudioDeviceID *)out = g_mock.default_in;
            *io_sz = (UInt32)sizeof(AudioDeviceID);
        } else if (addr->mSelector == kAudioHardwarePropertyTranslateUIDToDevice) {
            g_mock.uid_lookup_calls++;
            assert(qsz == sizeof(CFStringRef) && q != NULL);
            CFStringRef uid = *(const CFStringRef *)q;
            AudioDeviceID found = kAudioObjectUnknown;
            if (CFEqual(uid, CFSTR("mock-uid-out"))) {
                found = MOCK_DEV_OUT;
            } else if (CFEqual(uid, CFSTR("mock-uid-in"))) {
                found = MOCK_DEV_IN;
            } else if (CFEqual(uid, CFSTR("mock-uid-out-only"))) {
                found = MOCK_DEV_OUT_ONLY;
            } else if (CFEqual(uid, CFSTR("mock-uid-in-only"))) {
                found = MOCK_DEV_IN_ONLY;
            } else if (CFEqual(uid, CFSTR("mock-uid-dead"))) {
                found = MOCK_DEV_DEAD;
            }
            *(AudioDeviceID *)out = found;
            *io_sz = (UInt32)sizeof(AudioDeviceID);
        } else {
            st = kAudioHardwareUnknownPropertyError;
        }
    } else if (obj < 200u) {
        if (addr->mSelector == kAudioDevicePropertyDeviceIsAlive) {
            if (g_mock.block_alive_dev == obj && g_mock.force_alive_err == noErr &&
                !g_mock.block_alive_release) {
                g_mock.block_alive_entered++;
                (void)pthread_cond_broadcast(&g_mock.cv);
                while (!g_mock.block_alive_release) {
                    (void)pthread_cond_wait(&g_mock.cv, &g_mock.mu);
                }
                g_mock.block_alive_done++;
                (void)pthread_cond_broadcast(&g_mock.cv);
            }
            if (g_mock.force_alive_err != noErr) {
                st = g_mock.force_alive_err;
            } else {
                *(UInt32 *)out = g_mock.dev_alive[obj];
                *io_sz = (UInt32)sizeof(UInt32);
            }
        } else if (addr->mSelector == kAudioDevicePropertyNominalSampleRate) {
            if (g_mock.fail_nominal_rate_once) {
                g_mock.fail_nominal_rate_once = false;
                st = kAudioHardwareNotReadyError;
            } else if (g_mock.force_nominal_rate_err != noErr) {
                st = g_mock.force_nominal_rate_err;
            } else {
                *(Float64 *)out = g_mock.dev_rate[obj];
                *io_sz = (UInt32)sizeof(Float64);
            }
        } else if (addr->mSelector == kAudioDevicePropertyStreamConfiguration) {
            uint32_t ch = (addr->mScope == kAudioObjectPropertyScopeOutput)
                ? g_mock.dev_out_ch[obj]
                : g_mock.dev_in_ch[obj];
            AudioBufferList *list = (AudioBufferList *)out;
            if (g_mock.truncate_stream_cfg) {
                list->mNumberBuffers = 4u;
                *io_sz = (UInt32)(offsetof(AudioBufferList, mBuffers) + sizeof(AudioBuffer));
            } else if (ch == 0u) {
                list->mNumberBuffers = 0u;
                *io_sz = (UInt32)offsetof(AudioBufferList, mBuffers);
            } else {
                list->mNumberBuffers = 1u;
                AudioBuffer *b = abl_buffer_at(list, 0u);
                b->mNumberChannels = ch;
                b->mDataByteSize = 0u;
                b->mData = NULL;
                *io_sz = (UInt32)(offsetof(AudioBufferList, mBuffers) + sizeof(AudioBuffer));
            }
        } else {
            st = kAudioHardwareUnknownPropertyError;
        }
    } else {
        st = kAudioHardwareBadObjectError;
    }
    (void)pthread_mutex_unlock(&g_mock.mu);
    return st;
}

static OSStatus mock_add_listener(
    AudioObjectID obj,
    const AudioObjectPropertyAddress *addr,
    AudioObjectPropertyListenerProc proc,
    void *client_data
) {
    (void)pthread_mutex_lock(&g_mock.mu);
    if (g_mock.force_add_listener_err != noErr) {
        OSStatus err = g_mock.force_add_listener_err;
        (void)pthread_mutex_unlock(&g_mock.mu);
        return err;
    }
    if (g_mock.mutate_rate_on_add_listener > 0.0 &&
        addr->mSelector == kAudioDevicePropertyNominalSampleRate && obj < 200u) {
        g_mock.dev_rate[obj] = g_mock.mutate_rate_on_add_listener;
        g_mock.mutate_rate_on_add_listener = 0.0;
    }
    if (g_mock.arm_alive_not_ready_on_add_listener &&
        addr->mSelector == kAudioDevicePropertyStreamConfiguration) {
        g_mock.force_alive_err = kAudioHardwareNotReadyError;
        g_mock.arm_alive_not_ready_on_add_listener = false;
    }
    if (g_mock.arm_alive_dead_on_add_listener &&
        addr->mSelector == kAudioDevicePropertyStreamConfiguration && obj < 200u) {
        g_mock.dev_alive[obj] = 0u;
        g_mock.arm_alive_dead_on_add_listener = false;
    }
    if (g_mock.arm_rate_not_ready_on_add_listener &&
        addr->mSelector == kAudioDevicePropertyStreamConfiguration) {
        g_mock.force_nominal_rate_err = kAudioHardwareNotReadyError;
        g_mock.arm_rate_not_ready_on_add_listener = false;
    }
    for (uint32_t i = 0u; i < MOCK_MAX_LISTENERS; i++) {
        if (!g_mock.listeners[i].active) {
            g_mock.listeners[i].active = true;
            g_mock.listeners[i].obj = obj;
            g_mock.listeners[i].addr = *addr;
            g_mock.listeners[i].proc = proc;
            g_mock.listeners[i].client_data = client_data;
            (void)pthread_mutex_unlock(&g_mock.mu);
            return noErr;
        }
    }
    (void)pthread_mutex_unlock(&g_mock.mu);
    return kAudio_MemFullError;
}

static OSStatus mock_remove_listener(
    AudioObjectID obj,
    const AudioObjectPropertyAddress *addr,
    AudioObjectPropertyListenerProc proc,
    void *client_data
) {
    (void)pthread_mutex_lock(&g_mock.mu);
    if (g_mock.remove_order_seq == 0u) {
        g_mock.remove_order_seq = ++g_mock.order_counter;
    }
    if (g_mock.force_remove_listener_err != noErr) {
        OSStatus err = g_mock.force_remove_listener_err;
        (void)pthread_mutex_unlock(&g_mock.mu);
        return err;
    }
    for (uint32_t i = 0u; i < MOCK_MAX_LISTENERS; i++) {
        MockListener *ml = &g_mock.listeners[i];
        if (ml->active && ml->obj == obj && ml->addr.mSelector == addr->mSelector &&
            ml->addr.mScope == addr->mScope && ml->proc == proc &&
            ml->client_data == client_data) {
            ml->active = false;
            break;
        }
    }
    (void)pthread_mutex_unlock(&g_mock.mu);
    return noErr;
}

static AudioComponent mock_comp_find(AudioComponent c, const AudioComponentDescription *d) {
    (void)c;
    assert(d != NULL);
    assert(d->componentType == kAudioUnitType_Output);
    assert(d->componentSubType == kAudioUnitSubType_HALOutput);
    assert(d->componentManufacturer == kAudioUnitManufacturer_Apple);
    (void)pthread_mutex_lock(&g_mock.mu);
    bool missing = g_mock.comp_missing;
    (void)pthread_mutex_unlock(&g_mock.mu);
    return missing ? NULL : (AudioComponent)(uintptr_t)0x1234u;
}

static OSStatus mock_comp_new(AudioComponent c, AudioComponentInstance *out) {
    (void)c;
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.unit_new_calls++;
    for (uint32_t i = 0u; i < MOCK_MAX_UNITS; i++) {
        if (!g_mock.units[i].in_use) {
            memset(&g_mock.units[i], 0, sizeof(MockUnit));
            g_mock.units[i].in_use = true;
            g_mock.units[i].max_slice = g_mock.max_slice;
            g_mock.last_unit = &g_mock.units[i];
            *out = (AudioComponentInstance)&g_mock.units[i];
            (void)pthread_mutex_unlock(&g_mock.mu);
            return noErr;
        }
    }
    (void)pthread_mutex_unlock(&g_mock.mu);
    return kAudio_MemFullError;
}

static OSStatus mock_comp_dispose(AudioComponentInstance inst) {
    MockUnit *u = (MockUnit *)inst;
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.unit_dispose_calls++;
    OSStatus st = g_mock.force_dispose_err;
    if (u != NULL && st == noErr) {
        u->in_use = false;
    }
    (void)pthread_mutex_unlock(&g_mock.mu);
    return st;
}

static OSStatus mock_unit_set_prop(
    AudioUnit unit,
    AudioUnitPropertyID pid,
    AudioUnitScope scope,
    AudioUnitElement elem,
    const void *data,
    UInt32 sz
) {
    MockUnit *u = (MockUnit *)unit;
    (void)pthread_mutex_lock(&g_mock.mu);
    OSStatus st = noErr;
    if (pid == kAudioOutputUnitProperty_EnableIO) {
        assert(sz == sizeof(UInt32));
        UInt32 val = *(const UInt32 *)data;
        if (scope == kAudioUnitScope_Input && elem == 1u) {
            u->enable_in_set = true;
            u->enable_in = val;
        } else if (scope == kAudioUnitScope_Output && elem == 0u) {
            u->enable_out_set = true;
            u->enable_out = val;
        } else {
            st = kAudioUnitErr_InvalidScope;
        }
    } else if (pid == kAudioOutputUnitProperty_CurrentDevice) {
        assert(sz == sizeof(AudioDeviceID));
        AudioDeviceID dev = *(const AudioDeviceID *)data;
        u->current_device = dev;
        u->device_set_after_enable_io = (u->enable_in_set && u->enable_out_set);
        if (dev < 200u) {
            u->hw_asbd_out = mock_make_asbd(g_mock.dev_rate[dev], g_mock.dev_out_ch[dev], false);
            u->hw_asbd_in = mock_make_asbd(g_mock.dev_rate[dev], g_mock.dev_in_ch[dev], false);
        }
    } else if (pid == kAudioUnitProperty_StreamFormat) {
        assert(sz == sizeof(AudioStreamBasicDescription));
        AudioStreamBasicDescription a = *(const AudioStreamBasicDescription *)data;
        u->fmt_attempts++;
        if (g_mock.force_format_err != noErr) {
            st = g_mock.force_format_err;
        } else if (g_mock.reject_first_n_formats > 0u) {
            g_mock.reject_first_n_formats--;
            st = kAudioUnitErr_FormatNotSupported;
        } else if (g_mock.reject_all_interleaved &&
                   (a.mFormatFlags & kAudioFormatFlagIsNonInterleaved) == 0u) {
            st = kAudioUnitErr_FormatNotSupported;
        } else if (scope == kAudioUnitScope_Input && elem == 0u) {
            u->app_asbd_out = a;
        } else if (scope == kAudioUnitScope_Output && elem == 1u) {
            u->app_asbd_in = a;
        } else {
            st = kAudioUnitErr_InvalidScope;
        }
    } else if (pid == kAudioUnitProperty_SetRenderCallback) {
        assert(sz == sizeof(AURenderCallbackStruct));
        const AURenderCallbackStruct *cb = (const AURenderCallbackStruct *)data;
        u->render_cb = cb->inputProc;
        u->render_refcon = cb->inputProcRefCon;
    } else if (pid == kAudioOutputUnitProperty_SetInputCallback) {
        assert(sz == sizeof(AURenderCallbackStruct));
        const AURenderCallbackStruct *cb = (const AURenderCallbackStruct *)data;
        u->input_cb = cb->inputProc;
        u->input_refcon = cb->inputProcRefCon;
    } else if (pid == kAudioUnitProperty_MaximumFramesPerSlice) {
        assert(sz == sizeof(UInt32));
        if (u->initialized) {
            st = kAudioUnitErr_Initialized;
        } else if (g_mock.force_set_max_slice_err != noErr) {
            st = g_mock.force_set_max_slice_err;
        } else if (g_mock.reject_set_max_slice) {
            st = kAudioUnitErr_InvalidPropertyValue;
        } else {
            u->max_slice = *(const UInt32 *)data;
        }
    } else {
        st = kAudioUnitErr_InvalidProperty;
    }
    (void)pthread_mutex_unlock(&g_mock.mu);
    return st;
}

static OSStatus mock_unit_get_prop(
    AudioUnit unit,
    AudioUnitPropertyID pid,
    AudioUnitScope scope,
    AudioUnitElement elem,
    void *out,
    UInt32 *io_sz
) {
    MockUnit *u = (MockUnit *)unit;
    (void)pthread_mutex_lock(&g_mock.mu);
    OSStatus st = noErr;
    if (pid == kAudioUnitProperty_StreamFormat) {
        assert(*io_sz >= sizeof(AudioStreamBasicDescription));
        if (scope == kAudioUnitScope_Output && elem == 0u) {
            *(AudioStreamBasicDescription *)out = u->hw_asbd_out;
        } else if (scope == kAudioUnitScope_Input && elem == 1u) {
            *(AudioStreamBasicDescription *)out = u->hw_asbd_in;
        } else if (scope == kAudioUnitScope_Input && elem == 0u) {
            AudioStreamBasicDescription a = u->app_asbd_out;
            if (g_mock.return_bad_actual_asbd) {
                a.mFormatFlags = kAudioFormatFlagIsSignedInteger;
            } else if (g_mock.return_bad_stride_asbd) {
                a.mBytesPerFrame *= 2u;
                a.mBytesPerPacket *= 2u;
            } else if (g_mock.return_unpacked_asbd) {
                a.mFormatFlags &= ~(AudioFormatFlags)kAudioFormatFlagIsPacked;
            }
            *(AudioStreamBasicDescription *)out = a;
        } else if (scope == kAudioUnitScope_Output && elem == 1u) {
            AudioStreamBasicDescription a = u->app_asbd_in;
            if (g_mock.return_bad_actual_asbd) {
                a.mFormatFlags = kAudioFormatFlagIsSignedInteger;
            }
            *(AudioStreamBasicDescription *)out = a;
        } else {
            st = kAudioUnitErr_InvalidScope;
        }
        *io_sz = (UInt32)sizeof(AudioStreamBasicDescription);
    } else if (pid == kAudioUnitProperty_MaximumFramesPerSlice) {
        *(UInt32 *)out = u->max_slice;
        *io_sz = (UInt32)sizeof(UInt32);
    } else {
        st = kAudioUnitErr_InvalidProperty;
    }
    (void)pthread_mutex_unlock(&g_mock.mu);
    return st;
}

static OSStatus mock_unit_init(AudioUnit unit) {
    MockUnit *u = (MockUnit *)unit;
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.unit_init_calls++;
    if (g_mock.block_init) {
        g_mock.blocked_in_init++;
        if (g_mock.blocked_in_init > g_mock.max_blocked_in_init) {
            g_mock.max_blocked_in_init = g_mock.blocked_in_init;
        }
        (void)pthread_cond_broadcast(&g_mock.cv);
        while (g_mock.block_init) {
            (void)pthread_cond_wait(&g_mock.cv, &g_mock.mu);
        }
        g_mock.blocked_in_init--;
        (void)pthread_cond_broadcast(&g_mock.cv);
    }
    OSStatus st = g_mock.force_init_err;
    if (st == noErr) {
        u->initialized = true;
    }
    (void)pthread_mutex_unlock(&g_mock.mu);
    return st;
}

static OSStatus mock_unit_uninit(AudioUnit unit) {
    MockUnit *u = (MockUnit *)unit;
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.unit_uninit_calls++;
    if (u != NULL) {
        u->initialized = false;
    }
    (void)pthread_mutex_unlock(&g_mock.mu);
    return noErr;
}

static OSStatus mock_unit_start(AudioUnit unit) {
    MockUnit *u = (MockUnit *)unit;
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.unit_start_calls++;
    OSStatus st = g_mock.force_start_err;
    if (st == noErr) {
        u->started = true;
    }
    (void)pthread_mutex_unlock(&g_mock.mu);
    return st;
}

static OSStatus mock_unit_stop(AudioUnit unit) {
    MockUnit *u = (MockUnit *)unit;
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.unit_stop_calls++;
    if (g_mock.stop_order_seq == 0u) {
        g_mock.stop_order_seq = ++g_mock.order_counter;
    }
    OSStatus st = g_mock.force_stop_err;
    if (u != NULL && st == noErr) {
        u->started = false;
    }
    if (g_mock.abandon_on_stop != NULL) {
        atomic_store_explicit(g_mock.abandon_on_stop, 1u, memory_order_release);
        g_mock.abandon_on_stop = NULL;
    }
    (void)pthread_mutex_unlock(&g_mock.mu);
    return st;
}

static OSStatus mock_unit_render(
    AudioUnit unit,
    AudioUnitRenderActionFlags *ioActionFlags,
    const AudioTimeStamp *inTimeStamp,
    UInt32 inBus,
    UInt32 inFrames,
    AudioBufferList *ioData
) {
    (void)unit;
    (void)inTimeStamp;
    assert(inBus == 1u);
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.unit_render_calls++;
    OSStatus st = g_mock.input_render_status;
    bool sil = g_mock.input_render_silence;
    bool planar = g_mock.input_render_planar;
    uint32_t ch = g_mock.input_render_channels;
    uint32_t avail = g_mock.input_render_fill_frames;
    float local[4096];
    size_t copy_n = (size_t)avail * (size_t)ch;
    if (copy_n > 4096u) {
        copy_n = 4096u;
    }
    if (copy_n > 0u) {
        memcpy(local, g_mock.input_render_fill, copy_n * sizeof(float));
    }
    (void)pthread_mutex_unlock(&g_mock.mu);

    if (st != noErr) {
        return st;
    }
    uint32_t n = (inFrames < avail) ? inFrames : avail;
    if (sil) {
        *ioActionFlags |= kAudioUnitRenderAction_OutputIsSilence;
        /* Deliberately write non-zero garbage to confirm callback clears it on OutputIsSilence. */
        if (!planar) {
            AudioBuffer *b0 = abl_buffer_at(ioData, 0u);
            float *dst = (float *)b0->mData;
            for (uint32_t i = 0u; i < n * ch; i++) {
                dst[i] = 999.0f;
            }
            b0->mDataByteSize = n * ch * (UInt32)sizeof(float);
        } else {
            for (uint32_t c = 0u; c < ch; c++) {
                AudioBuffer *bc = abl_buffer_at(ioData, c);
                float *dst = (float *)bc->mData;
                for (uint32_t f = 0u; f < n; f++) {
                    dst[f] = 999.0f;
                }
                bc->mDataByteSize = n * (UInt32)sizeof(float);
            }
        }
        return noErr;
    }
    if (!planar) {
        AudioBuffer *b0 = abl_buffer_at(ioData, 0u);
        assert(b0->mDataByteSize >= n * ch * (UInt32)sizeof(float));
        if (n * ch > 0u) {
            memcpy(b0->mData, local, (size_t)(n * ch) * sizeof(float));
        }
        b0->mDataByteSize = n * ch * (UInt32)sizeof(float);
    } else {
        for (uint32_t c = 0u; c < ch; c++) {
            AudioBuffer *bc = abl_buffer_at(ioData, c);
            assert(bc->mDataByteSize >= n * (UInt32)sizeof(float));
            float *dst = (float *)bc->mData;
            for (uint32_t f = 0u; f < n; f++) {
                dst[f] = local[(size_t)f * (size_t)ch + (size_t)c];
            }
            bc->mDataByteSize = n * (UInt32)sizeof(float);
        }
    }
    return noErr;
}

static const BloodMacApi *mock_api_provider(void) {
    static const BloodMacApi k_mock = {
        .av_audio_auth_status = mock_av_auth,
        .object_get_data = mock_get_data,
        .object_get_data_size = mock_get_data_size,
        .object_has_property = mock_has_prop,
        .object_add_listener = mock_add_listener,
        .object_remove_listener = mock_remove_listener,
        .comp_find_next = mock_comp_find,
        .comp_instance_new = mock_comp_new,
        .comp_instance_dispose = mock_comp_dispose,
        .unit_set_property = mock_unit_set_prop,
        .unit_get_property = mock_unit_get_prop,
        .unit_initialize = mock_unit_init,
        .unit_uninitialize = mock_unit_uninit,
        .unit_start = mock_unit_start,
        .unit_stop = mock_unit_stop,
        .unit_render = mock_unit_render,
    };
    return &k_mock;
}

static void mock_fire_listeners(AudioObjectPropertySelector sel) {
    MockListener snap[MOCK_MAX_LISTENERS];
    uint32_t n = 0u;
    (void)pthread_mutex_lock(&g_mock.mu);
    for (uint32_t i = 0u; i < MOCK_MAX_LISTENERS; i++) {
        if (g_mock.listeners[i].active && g_mock.listeners[i].addr.mSelector == sel) {
            snap[n++] = g_mock.listeners[i];
        }
    }
    (void)pthread_mutex_unlock(&g_mock.mu);
    for (uint32_t i = 0u; i < n; i++) {
        (void)snap[i].proc(snap[i].obj, 1u, &snap[i].addr, snap[i].client_data);
    }
}

static uint32_t mock_active_listener_count(void) {
    uint32_t n = 0u;
    (void)pthread_mutex_lock(&g_mock.mu);
    for (uint32_t i = 0u; i < MOCK_MAX_LISTENERS; i++) {
        if (g_mock.listeners[i].active) {
            n++;
        }
    }
    (void)pthread_mutex_unlock(&g_mock.mu);
    return n;
}

static void mock_wait_orphans_zero(void) {
    for (int i = 0; i < 200; i++) {
        if (blood_audio_mac_test_orphan_count() == 0u &&
            blood_audio_mac_test_permit_count() == 0u) {
            return;
        }
        sleep_ms(10u);
    }
    assert(blood_audio_mac_test_orphan_count() == 0u);
    assert(blood_audio_mac_test_permit_count() == 0u);
}

/* ---------- Tests ---------- */

static void test_status_and_auth_mapping(void) {
    assert(blood_audio_mac_test_map_av_auth(AVAuthorizationStatusAuthorized) == BLOOD_AUDIO_OK);
    assert(blood_audio_mac_test_map_av_auth(AVAuthorizationStatusDenied) == BLOOD_AUDIO_ERR_PERMISSION);
    assert(blood_audio_mac_test_map_av_auth(AVAuthorizationStatusRestricted) == BLOOD_AUDIO_ERR_PERMISSION);
    assert(blood_audio_mac_test_map_av_auth(AVAuthorizationStatusNotDetermined) == BLOOD_AUDIO_ERR_PERMISSION);
    assert(blood_audio_mac_test_map_av_auth((AVAuthorizationStatus)99) == BLOOD_AUDIO_ERR_PERMISSION);

    assert(blood_audio_mac_test_map_osstatus(noErr, false, false, true) == BLOOD_AUDIO_OK);
    assert(blood_audio_mac_test_map_osstatus(kAudioHardwareBadDeviceError, false, false, true) == BLOOD_AUDIO_ERR_NO_DEVICE);
    assert(blood_audio_mac_test_map_osstatus(kAudioHardwareBadDeviceError, false, false, false) == BLOOD_AUDIO_ERR_NOT_FOUND);
    assert(blood_audio_mac_test_map_osstatus(kAudioHardwareBadDeviceError, false, true, false) == BLOOD_AUDIO_ERR_DISCONNECTED);
    assert(blood_audio_mac_test_map_osstatus(kAudioHardwareBadObjectError, false, true, true) == BLOOD_AUDIO_ERR_DISCONNECTED);
    assert(blood_audio_mac_test_map_osstatus(kAudioHardwareNotRunningError, false, true, true) == BLOOD_AUDIO_ERR_DISCONNECTED);
    assert(blood_audio_mac_test_map_osstatus(kAudioHardwareNotRunningError, false, false, true) == BLOOD_AUDIO_ERR_BACKEND);
    assert(blood_audio_mac_test_map_osstatus(kAudioHardwareIllegalOperationError, false, true, true) == BLOOD_AUDIO_ERR_DISCONNECTED);
    assert(blood_audio_mac_test_map_osstatus(kAudioHardwareIllegalOperationError, false, false, true) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_mac_test_map_osstatus(kAudioDeviceUnsupportedFormatError, false, false, true) == BLOOD_AUDIO_ERR_FORMAT);
    assert(blood_audio_mac_test_map_osstatus(kAudioUnitErr_FormatNotSupported, false, false, true) == BLOOD_AUDIO_ERR_FORMAT);
    assert(blood_audio_mac_test_map_osstatus(kAudioUnitErr_InvalidPropertyValue, true, false, true) == BLOOD_AUDIO_ERR_FORMAT);
    assert(blood_audio_mac_test_map_osstatus(kAudioUnitErr_InvalidPropertyValue, false, false, true) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_mac_test_map_osstatus(kAudioDevicePermissionsError, false, false, true) == BLOOD_AUDIO_ERR_BUSY);
    assert(blood_audio_mac_test_map_osstatus(kAudioHardwareNotReadyError, false, false, true) == BLOOD_AUDIO_ERR_BUSY);
    assert(blood_audio_mac_test_map_osstatus(kAudioComponentErr_NotPermitted, false, false, true) == BLOOD_AUDIO_ERR_PERMISSION);
    assert(blood_audio_mac_test_map_osstatus(kAudio_FilePermissionError, false, false, true) == BLOOD_AUDIO_ERR_PERMISSION);
    assert(blood_audio_mac_test_map_osstatus(kAudioUnitErr_Unauthorized, false, false, true) == BLOOD_AUDIO_ERR_PERMISSION);
    assert(blood_audio_mac_test_map_osstatus(kAudioUnitErr_NoConnection, false, false, true) == BLOOD_AUDIO_ERR_DISCONNECTED);
    assert(blood_audio_mac_test_map_osstatus(kAudio_UnimplementedError, false, false, true) == BLOOD_AUDIO_ERR_UNSUPPORTED);
    assert(blood_audio_mac_test_map_osstatus(kAudio_UnimplementedError, true, false, true) == BLOOD_AUDIO_ERR_FORMAT);
    assert(blood_audio_mac_test_map_osstatus(kAudio_FileNotFoundError, false, false, false) == BLOOD_AUDIO_ERR_NOT_FOUND);
    assert(blood_audio_mac_test_map_osstatus(-99999, false, false, true) == BLOOD_AUDIO_ERR_BACKEND);
}

static void test_input_validation(void) {
    mock_reset();
    blood_audio_mac_test_set_api(mock_api_provider);

    struct OpenInfo info;
    uint8_t def[1] = { 0u };
    assert(blood_audio_open(0u, 48000u, 2u, 100u, 100u, def, 1u, NULL) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_open(2u, 48000u, 2u, 100u, 100u, def, 1u, &info) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_open(0u, BLOOD_AUDIO_MAX_RATE + 1u, 2u, 100u, 100u, def, 1u, &info) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_open(0u, 48000u, BLOOD_AUDIO_MAX_CHANNELS + 1u, 100u, 100u, def, 1u, &info) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_open(0u, 48000u, 2u, BLOOD_AUDIO_MAX_BUFFER_MS + 1u, 100u, def, 1u, &info) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_open(0u, 48000u, 2u, 100u, BLOOD_AUDIO_MAX_OPEN_MS + 1u, def, 1u, &info) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_open(0u, 48000u, 2u, 100u, 100u, NULL, 1u, &info) == BLOOD_AUDIO_ERR_INVALID);

    uint8_t nul_uid[3] = { 'a', 0u, 'b' };
    assert(blood_audio_open(0u, 48000u, 2u, 100u, 100u, nul_uid, 3u, &info) == BLOOD_AUDIO_ERR_INVALID);

    uint8_t big_uid[BLOOD_AUDIO_MAX_DEVICE_ID + 1u];
    memset(big_uid, 'x', sizeof(big_uid));
    assert(blood_audio_open(0u, 48000u, 2u, 100u, 100u, big_uid, sizeof(big_uid), &info) == BLOOD_AUDIO_ERR_INVALID);

    uint8_t bad_utf8[2] = { 0xFFu, 0xFEu };
    assert(blood_audio_open(0u, 48000u, 2u, 100u, 100u, bad_utf8, 2u, &info) == BLOOD_AUDIO_ERR_INVALID);
    assert(g_mock.unit_new_calls == 0u);

    /* Ring size overflow (> 64 MiB): 384000 Hz * 32 ch * 60 s * 4 B >> 64 MiB. */
    assert(blood_audio_open(0u, BLOOD_AUDIO_MAX_RATE, BLOOD_AUDIO_MAX_CHANNELS,
                            BLOOD_AUDIO_MAX_BUFFER_MS, 500u, def, 1u, &info) == BLOOD_AUDIO_ERR_INVALID);
    assert(g_mock.unit_start_calls == 0u);
    assert(g_mock.unit_dispose_calls == g_mock.unit_new_calls);

    uint64_t frames = 99u;
    float buf[2] = { 0.0f, 0.0f };
    struct RawStats st;
    assert(blood_audio_write(0u, buf, 2u, 0u, NULL) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_write(0u, NULL, 2u, 0u, &frames) == BLOOD_AUDIO_ERR_INVALID && frames == 0u);
    assert(blood_audio_read(0u, buf, 2u, 0u, NULL) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_read(0u, NULL, 2u, 0u, &frames) == BLOOD_AUDIO_ERR_INVALID && frames == 0u);
    assert(blood_audio_stats(0u, NULL) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_set_paused(0u, 2u) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_set_paused(0u, 3u) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_set_paused(0u, UINT32_MAX) == BLOOD_AUDIO_ERR_INVALID);

    uint64_t fake = 0x0000000100000001uLL;
    assert(blood_audio_write(fake, buf, 2u, 0u, &frames) == BLOOD_AUDIO_ERR_CLOSED);
    assert(blood_audio_read(fake, buf, 2u, 0u, &frames) == BLOOD_AUDIO_ERR_CLOSED);
    assert(blood_audio_drain(fake, 0u) == BLOOD_AUDIO_ERR_CLOSED);
    assert(blood_audio_set_paused(fake, 1u) == BLOOD_AUDIO_ERR_CLOSED);
    assert(blood_audio_stats(fake, &st) == BLOOD_AUDIO_ERR_CLOSED);
    blood_audio_close(0u);
    blood_audio_close(fake);
}

static void test_tcc_and_device_lookup(void) {
    mock_reset();
    blood_audio_mac_test_set_api(mock_api_provider);

    struct OpenInfo info;
    uint8_t def[1] = { 0u };
    const char *bogus = "no-such-uid";

    /* TCC checked BEFORE UID lookup or AudioUnit creation, never prompting. */
    AVAuthorizationStatus denied_cases[3] = {
        AVAuthorizationStatusDenied,
        AVAuthorizationStatusRestricted,
        AVAuthorizationStatusNotDetermined,
    };
    for (int i = 0; i < 3; i++) {
        g_mock.auth_status = denied_cases[i];
        int32_t rc = blood_audio_open(
            BLOOD_AUDIO_DIR_INPUT, 48000u, 1u, 100u, 500u,
            (const uint8_t *)bogus, strlen(bogus), &info);
        assert(rc == BLOOD_AUDIO_ERR_PERMISSION);
        assert(g_mock.uid_lookup_calls == 0u);
        assert(g_mock.unit_new_calls == 0u);
    }
    g_mock.auth_status = AVAuthorizationStatusAuthorized;

    /* Bogus UID returns NOT_FOUND before instantiating any AudioUnit. */
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 500u,
                            (const uint8_t *)bogus, strlen(bogus), &info) == BLOOD_AUDIO_ERR_NOT_FOUND);
    assert(g_mock.uid_lookup_calls == 1u);
    assert(g_mock.unit_new_calls == 0u);

    /* Missing default device returns NO_DEVICE. */
    g_mock.default_out = kAudioObjectUnknown;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 500u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_NO_DEVICE);
    assert(g_mock.unit_new_calls == 0u);
    g_mock.default_out = MOCK_DEV_OUT;

    /* Dead device returns NOT_FOUND (explicit) / NO_DEVICE (default). */
    const char *dead = "mock-uid-dead";
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 500u,
                            (const uint8_t *)dead, strlen(dead), &info) == BLOOD_AUDIO_ERR_NOT_FOUND);
    g_mock.default_out = MOCK_DEV_DEAD;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 500u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_NO_DEVICE);
    g_mock.default_out = MOCK_DEV_OUT;
    assert(g_mock.unit_new_calls == 0u);

    /* Wrong direction (0 channels for requested scope). */
    const char *out_only = "mock-uid-out-only";
    const char *in_only = "mock-uid-in-only";
    assert(blood_audio_open(BLOOD_AUDIO_DIR_INPUT, 48000u, 1u, 100u, 500u,
                            (const uint8_t *)out_only, strlen(out_only), &info) == BLOOD_AUDIO_ERR_NOT_FOUND);
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 500u,
                            (const uint8_t *)in_only, strlen(in_only), &info) == BLOOD_AUDIO_ERR_NOT_FOUND);
    assert(g_mock.unit_new_calls == 0u);

    /* Default via (NULL, 0). */
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 0u, 0u, 0u, 0u, NULL, 0u, &info) == BLOOD_AUDIO_OK);
    assert(info.handle != 0u && info.sample_rate == 48000u && info.channels == 2u);
    assert(g_mock.last_unit->device_set_after_enable_io);
    assert(g_mock.last_unit->enable_out == 1u && g_mock.last_unit->enable_in == 0u);
    assert(g_mock.last_unit->current_device == MOCK_DEV_OUT);
    blood_audio_close(info.handle);

    /* Explicit UID lookup + fallback to hw_rate when requested rate rejected. */
    const char *uid_in = "mock-uid-in";
    g_mock.reject_first_n_formats = 1u;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_INPUT, 44100u, 2u, 100u, 500u,
                            (const uint8_t *)uid_in, strlen(uid_in), &info) == BLOOD_AUDIO_OK);
    assert(info.sample_rate == 48000u && info.channels == 2u);
    assert(g_mock.last_unit->enable_in == 1u && g_mock.last_unit->enable_out == 0u);
    assert(g_mock.last_unit->current_device == MOCK_DEV_IN);
    blood_audio_close(info.handle);

    /* Fallback to non-interleaved when all interleaved formats rejected (preserves requested format). */
    g_mock.reject_all_interleaved = true;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_INPUT, 44100u, 2u, 100u, 500u,
                            (const uint8_t *)in_only, strlen(in_only), &info) == BLOOD_AUDIO_OK);
    assert(info.sample_rate == 44100u && info.channels == 2u);
    assert((g_mock.last_unit->app_asbd_in.mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0u);
    blood_audio_close(info.handle);
    g_mock.reject_all_interleaved = false;

    /* Invalid actual ASBD fails FORMAT and disposes unit. */
    g_mock.return_bad_actual_asbd = true;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 500u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_FORMAT);
    g_mock.return_bad_actual_asbd = false;

    /* Non-retryable error during StreamFormat stops after 1 attempt. */
    g_mock.force_format_err = kAudioHardwareBadDeviceError;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 44100u, 1u, 100u, 500u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_NO_DEVICE);
    assert(g_mock.last_unit->fmt_attempts == 1u);
    assert(info.os_error == (int32_t)kAudioHardwareBadDeviceError);
    g_mock.force_format_err = noErr;

    /* Missing AudioComponent -> UNSUPPORTED. */
    g_mock.comp_missing = true;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 500u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_UNSUPPORTED);
    g_mock.comp_missing = false;

    assert(g_mock.unit_dispose_calls == g_mock.unit_new_calls);
    assert(blood_audio_mac_test_listener_count() == 0u);
    assert(mock_active_listener_count() == 0u);
}

typedef struct InflightReleaseArgs {
    BloodAudioStream *s;
} InflightReleaseArgs;

static void *inflight_release_thread(void *arg) {
    InflightReleaseArgs *a = (InflightReleaseArgs *)arg;
    sleep_ms(30u);
    atomic_store_explicit(&a->s->inflight_app_frames, 0u, memory_order_release);
    blood_audio_signal_wake(&a->s->signal);
    return NULL;
}

static void test_output_render_and_drain(void) {
    mock_reset();
    blood_audio_mac_test_set_api(mock_api_provider);

    struct OpenInfo info;
    uint8_t def[1] = { 0u };
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 200u, 500u, def, 1u, &info)
           == BLOOD_AUDIO_OK);
    MockUnit *u = g_mock.last_unit;
    assert(u->render_cb != NULL && u->render_refcon != NULL);

    struct RawStats st;
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.paused == 0u && st.state == BLOOD_AUDIO_STATE_RUNNING);
    assert(st.capacity_frames == info.capacity_frames);
    assert((info.capacity_frames & (info.capacity_frames - 1u)) == 0u);

    /* Reject bad flag values and direction/alignment errors. */
    uint64_t frames = 0u;
    float dummy[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    assert(blood_audio_set_paused(info.handle, 2u) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_set_paused(info.handle, 0x3u) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_read(info.handle, dummy, 4u, 0u, &frames) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_write(info.handle, dummy, 3u, 0u, &frames) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_write(info.handle, NULL, 0u, 0u, &frames) == BLOOD_AUDIO_OK && frames == 0u);

    /* Write 4 stereo frames including NaN, +Inf, -Inf -> sanitized to 0.0f. */
    float in_pcm[8] = { 0.25f, -0.5f, NAN, INFINITY, -INFINITY, 0.75f, 1.0f, -1.0f };
    assert(blood_audio_write(info.handle, in_pcm, 8u, 0u, &frames) == BLOOD_AUDIO_OK && frames == 4u);

    AudioTimeStamp ts;
    memset(&ts, 0, sizeof(ts));
    float out_pcm[20];
    for (int i = 0; i < 20; i++) {
        out_pcm[i] = 7.0f;
    }
    BloodAudioBufferListStorage abl_s;
    memset(&abl_s, 0, sizeof(abl_s));
    abl_s.abl.mNumberBuffers = 1u;
    abl_buffer_at(&abl_s.abl, 0u)->mNumberChannels = 2u;
    abl_buffer_at(&abl_s.abl, 0u)->mDataByteSize = 10u * 2u * (UInt32)sizeof(float);
    abl_buffer_at(&abl_s.abl, 0u)->mData = out_pcm;

    /* Partial underrun: 4 valid frames + 6 silence frames -> OutputIsSilence NOT set. */
    AudioUnitRenderActionFlags flags = 0u;
    assert(u->render_cb(u->render_refcon, &flags, &ts, 0u, 10u, &abl_s.abl) == noErr);
    assert((flags & kAudioUnitRenderAction_OutputIsSilence) == 0u);
    assert(out_pcm[0] == 0.25f && out_pcm[1] == -0.5f);
    assert(out_pcm[2] == 0.0f && out_pcm[3] == 0.0f);
    assert(out_pcm[4] == 0.0f && out_pcm[5] == 0.75f);
    assert(out_pcm[6] == 1.0f && out_pcm[7] == -1.0f);
    for (int i = 8; i < 20; i++) {
        assert(out_pcm[i] == 0.0f);
    }
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.buffered_frames == 0u && st.dropped_frames == 6u && st.xruns == 1u);

    /* Full underrun -> OutputIsSilence IS set. */
    out_pcm[0] = 5.0f;
    flags = 0u;
    assert(u->render_cb(u->render_refcon, &flags, &ts, 0u, 4u, &abl_s.abl) == noErr);
    assert((flags & kAudioUnitRenderAction_OutputIsSilence) != 0u);
    for (int i = 0; i < 8; i++) {
        assert(out_pcm[i] == 0.0f);
    }
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.dropped_frames == 10u && st.xruns == 2u);

    /* Pause: does not dequeue or bump xruns; drain fails INVALID. */
    assert(blood_audio_write(info.handle, in_pcm, 8u, 0u, &frames) == BLOOD_AUDIO_OK && frames == 4u);
    assert(blood_audio_set_paused(info.handle, 1u) == BLOOD_AUDIO_OK);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.paused == BLOOD_AUDIO_STATS_FLAG_PAUSED && st.buffered_frames == 4u);
    assert(blood_audio_drain(info.handle, 0u) == BLOOD_AUDIO_ERR_INVALID);

    out_pcm[0] = 3.0f;
    flags = 0u;
    assert(u->render_cb(u->render_refcon, &flags, &ts, 0u, 4u, &abl_s.abl) == noErr);
    assert((flags & kAudioUnitRenderAction_OutputIsSilence) != 0u);
    assert(out_pcm[0] == 0.0f);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.buffered_frames == 4u && st.xruns == 2u);

    /* Resume: stale incoming OutputIsSilence MUST be cleared when non-silent audio is rendered. */
    assert(blood_audio_set_paused(info.handle, 0u) == BLOOD_AUDIO_OK);
    static float plane_l[5000];
    static float plane_r[5000];
    static float big_in[10000];
    for (uint32_t f = 0u; f < 5000u; f++) {
        big_in[f * 2u] = (float)f * 0.0001f;
        big_in[f * 2u + 1u] = -(float)f * 0.0001f;
    }
    flags = kAudioUnitRenderAction_OutputIsSilence;
    assert(u->render_cb(u->render_refcon, &flags, &ts, 0u, 4u, &abl_s.abl) == noErr);
    assert((flags & kAudioUnitRenderAction_OutputIsSilence) == 0u);
    assert(out_pcm[0] == 0.25f && out_pcm[7] == -1.0f);

    /* Malformed interleaved ABL (wrong mNumberChannels=1 on stereo stream) zeroes without consuming ring. */
    assert(blood_audio_write(info.handle, in_pcm, 8u, 0u, &frames) == BLOOD_AUDIO_OK && frames == 4u);
    out_pcm[0] = 5.5f;
    abl_buffer_at(&abl_s.abl, 0u)->mNumberChannels = 1u;
    abl_buffer_at(&abl_s.abl, 0u)->mDataByteSize = 4u * 2u * (UInt32)sizeof(float);
    flags = 0u;
    assert(u->render_cb(u->render_refcon, &flags, &ts, 0u, 4u, &abl_s.abl) == noErr);
    assert((flags & kAudioUnitRenderAction_OutputIsSilence) != 0u && out_pcm[0] == 0.0f);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK && st.buffered_frames == 4u && st.xruns == 3u);
    abl_buffer_at(&abl_s.abl, 0u)->mNumberChannels = 2u;
    assert(u->render_cb(u->render_refcon, &flags, &ts, 0u, 4u, &abl_s.abl) == noErr);

    /* Negotiated non-interleaved output stream across chunk boundary (1500 > out_scratch_frames=512). */
    g_mock.reject_all_interleaved = true;
    struct OpenInfo pinfo;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 200u, 500u, def, 1u, &pinfo) == BLOOD_AUDIO_OK);
    g_mock.reject_all_interleaved = false;
    MockUnit *pu = g_mock.last_unit;
    assert(blood_audio_write(pinfo.handle, big_in, 2400u, 0u, &frames) == BLOOD_AUDIO_OK && frames == 1200u);
    BloodAudioBufferListStorage pabl;
    memset(&pabl, 0, sizeof(pabl));
    pabl.list32.mNumberBuffers = 2u;
    pabl.list32.mBuffers[0].mNumberChannels = 1u;
    pabl.list32.mBuffers[0].mDataByteSize = 1500u * (UInt32)sizeof(float);
    pabl.list32.mBuffers[0].mData = plane_l;
    pabl.list32.mBuffers[1].mNumberChannels = 1u;
    pabl.list32.mBuffers[1].mDataByteSize = 1600u * (UInt32)sizeof(float);
    pabl.list32.mBuffers[1].mData = plane_r;
    for (uint32_t f = 0u; f < 1600u; f++) {
        plane_l[f] = -9.0f;
        plane_r[f] = 9.0f;
    }
    flags = kAudioUnitRenderAction_OutputIsSilence;
    assert(pu->render_cb(pu->render_refcon, &flags, &ts, 0u, 1500u, &pabl.abl) == noErr);
    assert((flags & kAudioUnitRenderAction_OutputIsSilence) == 0u);
    for (uint32_t f = 0u; f < 1200u; f++) {
        assert(plane_l[f] == big_in[f * 2u]);
        assert(plane_r[f] == big_in[f * 2u + 1u]);
    }
    for (uint32_t f = 1200u; f < 1500u; f++) {
        assert(plane_l[f] == 0.0f && plane_r[f] == 0.0f);
    }
    for (uint32_t f = 1500u; f < 1600u; f++) {
        assert(plane_r[f] == 0.0f);
    }
    assert(blood_audio_stats(pinfo.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.xruns == 1u && st.dropped_frames == 300u);
    blood_audio_close(pinfo.handle);

    /* Guard against NULL ioData / 0 buffers / NULL mData / short mDataByteSize. */
    flags = 0u;
    assert(u->render_cb(u->render_refcon, &flags, &ts, 0u, 64u, NULL) == noErr);
    assert((flags & kAudioUnitRenderAction_OutputIsSilence) != 0u);
    abl_s.abl.mNumberBuffers = 0u;
    flags = 0u;
    assert(u->render_cb(u->render_refcon, &flags, &ts, 0u, 64u, &abl_s.abl) == noErr);
    assert((flags & kAudioUnitRenderAction_OutputIsSilence) != 0u);
    abl_s.abl.mNumberBuffers = 1u;
    abl_buffer_at(&abl_s.abl, 0u)->mNumberChannels = 2u;
    abl_buffer_at(&abl_s.abl, 0u)->mData = NULL;
    abl_buffer_at(&abl_s.abl, 0u)->mDataByteSize = 128u;
    flags = 0u;
    assert(u->render_cb(u->render_refcon, &flags, &ts, 0u, 16u, &abl_s.abl) == noErr);
    assert((flags & kAudioUnitRenderAction_OutputIsSilence) != 0u);
    /* Short buffer (less than 1 stereo frame = 8 bytes). */
    abl_buffer_at(&abl_s.abl, 0u)->mData = out_pcm;
    abl_buffer_at(&abl_s.abl, 0u)->mDataByteSize = 4u;
    flags = 0u;
    assert(u->render_cb(u->render_refcon, &flags, &ts, 0u, 16u, &abl_s.abl) == noErr);
    assert((flags & kAudioUnitRenderAction_OutputIsSilence) != 0u);

    /* Oversized interleaved inNumberFrames clamped cleanly to mDataByteSize. */
    assert(blood_audio_write(info.handle, big_in, 16u, 0u, &frames) == BLOOD_AUDIO_OK && frames == 8u);
    abl_buffer_at(&abl_s.abl, 0u)->mData = out_pcm;
    abl_buffer_at(&abl_s.abl, 0u)->mDataByteSize = 4u * 2u * (UInt32)sizeof(float);
    out_pcm[8] = 42.0f;
    flags = 0u;
    assert(u->render_cb(u->render_refcon, &flags, &ts, 0u, 2000u, &abl_s.abl) == noErr);
    assert(out_pcm[8] == 42.0f); /* Not overwritten past mDataByteSize! */
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK && st.buffered_frames == 4u);
    /* Drain remaining 4 frames. */
    assert(u->render_cb(u->render_refcon, &flags, &ts, 0u, 4u, &abl_s.abl) == noErr);
    assert(blood_audio_drain(info.handle, 0u) == BLOOD_AUDIO_OK);

    /* Drain inflight sentinel: blocks even when ring is empty until sentinel clears. */
    BloodAudioStream *stream = (BloodAudioStream *)u->render_refcon;
    atomic_store_explicit(&stream->inflight_app_frames, BLOOD_AUDIO_INFLIGHT_READING, memory_order_release);
    assert(blood_audio_drain(info.handle, 25u) == BLOOD_AUDIO_ERR_TIMEOUT);
    InflightReleaseArgs rel_args = { .s = stream };
    pthread_t rt;
    assert(pthread_create(&rt, NULL, inflight_release_thread, &rel_args) == 0);
    assert(blood_audio_drain(info.handle, 2000u) == BLOOD_AUDIO_OK);
    assert(pthread_join(rt, NULL) == 0);

    blood_audio_close(info.handle);
    blood_audio_close(info.handle);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_ERR_CLOSED);
    assert(g_mock.unit_stop_calls == 2u && g_mock.unit_uninit_calls == 2u && g_mock.unit_dispose_calls == 2u);
    assert(g_mock.stop_order_seq > 0u && g_mock.remove_order_seq > 0u && g_mock.stop_order_seq < g_mock.remove_order_seq);
    assert(blood_audio_mac_test_listener_count() == 0u);
    assert(mock_active_listener_count() == 0u);
}

static void test_input_callback_and_planar(void) {
    mock_reset();
    g_mock.max_slice = 64u;
    blood_audio_mac_test_set_api(mock_api_provider);

    /* Request tiny 1 ms buffer at 48 kHz -> 48 frames -> pow2 capacity 64 frames. */
    struct OpenInfo info;
    uint8_t def[1] = { 0u };
    assert(blood_audio_open(BLOOD_AUDIO_DIR_INPUT, 48000u, 2u, 1u, 500u, def, 1u, &info)
           == BLOOD_AUDIO_OK);
    assert(info.capacity_frames == 64u);
    MockUnit *u = g_mock.last_unit;

    struct RawStats st;
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.paused == BLOOD_AUDIO_STATS_FLAG_INPUT && st.state == BLOOD_AUDIO_STATE_RUNNING);

    uint64_t frames = 0u;
    float buf[128];
    assert(blood_audio_write(info.handle, buf, 4u, 0u, &frames) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_drain(info.handle, 0u) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_set_paused(info.handle, 1u) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_set_paused(info.handle, 0u) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_read(info.handle, buf, 3u, 0u, &frames) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_read(info.handle, NULL, 0u, 0u, &frames) == BLOOD_AUDIO_OK && frames == 0u);

    /* Normal interleaved capture. */
    g_mock.input_render_status = noErr;
    g_mock.input_render_silence = false;
    g_mock.input_render_planar = false;
    g_mock.input_render_channels = 2u;
    g_mock.input_render_fill_frames = 40u;
    for (uint32_t i = 0u; i < 80u; i++) {
        g_mock.input_render_fill[i] = (float)i * 0.01f;
    }
    AudioTimeStamp ts;
    memset(&ts, 0, sizeof(ts));
    AudioUnitRenderActionFlags flags = 0u;
    assert(u->input_cb(u->input_refcon, &flags, &ts, 1u, 40u, NULL) == noErr);

    /* Overflow: ring cap 64, 40 buffered, push 40 more -> 24 kept, 16 dropped, 1 overrun. */
    assert(u->input_cb(u->input_refcon, &flags, &ts, 1u, 40u, NULL) == noErr);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.buffered_frames == 64u && st.dropped_frames == 16u && st.xruns == 1u);

    assert(blood_audio_read(info.handle, buf, 128u, 0u, &frames) == BLOOD_AUDIO_OK && frames == 64u);
    for (uint32_t i = 0u; i < 80u; i++) {
        assert(buf[i] == g_mock.input_render_fill[i]);
    }
    for (uint32_t i = 0u; i < 48u; i++) {
        assert(buf[80u + i] == g_mock.input_render_fill[i]);
    }

    /* OutputIsSilence overrides garbage written by mock render. */
    g_mock.input_render_silence = true;
    g_mock.input_render_fill_frames = 8u;
    assert(u->input_cb(u->input_refcon, &flags, &ts, 1u, 8u, NULL) == noErr);
    assert(blood_audio_read(info.handle, buf, 16u, 0u, &frames) == BLOOD_AUDIO_OK && frames == 8u);
    for (int i = 0; i < 16; i++) {
        assert(buf[i] == 0.0f);
    }
    g_mock.input_render_silence = false;

    /* Oversized inNumberFrames (> max_slice=64): dropped without invoking AudioUnitRender! */
    uint32_t before_render = g_mock.unit_render_calls;
    assert(u->input_cb(u->input_refcon, &flags, &ts, 1u, 200u, NULL) == noErr);
    assert(g_mock.unit_render_calls == before_render);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.dropped_frames == 216u && st.xruns == 2u && st.state == BLOOD_AUDIO_STATE_RUNNING);

    /* Transient render error bumps dropped/xruns without disconnecting. */
    g_mock.input_render_status = kAudioUnitErr_CannotDoInCurrentContext;
    g_mock.input_render_fill_frames = 10u;
    assert(u->input_cb(u->input_refcon, &flags, &ts, 1u, 10u, NULL) == kAudioUnitErr_CannotDoInCurrentContext);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.dropped_frames == 226u && st.xruns == 3u && st.state == BLOOD_AUDIO_STATE_RUNNING);

    /* Fatal render error transitions to DISCONNECTED; stats still returns OK. */
    g_mock.input_render_status = kAudioHardwareBadDeviceError;
    assert(u->input_cb(u->input_refcon, &flags, &ts, 1u, 10u, NULL) == kAudioHardwareBadDeviceError);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.state == BLOOD_AUDIO_STATE_DISCONNECTED && st.paused == BLOOD_AUDIO_STATS_FLAG_INPUT);
    assert(blood_audio_read(info.handle, buf, 16u, 0u, &frames) == BLOOD_AUDIO_ERR_DISCONNECTED);
    assert(blood_audio_read(info.handle, NULL, 0u, 0u, &frames) == BLOOD_AUDIO_OK && frames == 0u);
    blood_audio_close(info.handle);

    /* Non-interleaved stereo input capture. */
    mock_reset();
    g_mock.max_slice = 64u;
    g_mock.reject_all_interleaved = true;
    g_mock.input_render_planar = true;
    g_mock.input_render_channels = 2u;
    g_mock.input_render_fill_frames = 4u;
    float expected[8] = { 0.1f, -0.1f, 0.2f, -0.2f, 0.3f, -0.3f, 0.4f, -0.4f };
    memcpy(g_mock.input_render_fill, expected, sizeof(expected));
    assert(blood_audio_open(BLOOD_AUDIO_DIR_INPUT, 48000u, 2u, 10u, 500u, def, 1u, &info) == BLOOD_AUDIO_OK);
    u = g_mock.last_unit;
    assert(u->input_cb(u->input_refcon, &flags, &ts, 1u, 4u, NULL) == noErr);
    assert(blood_audio_read(info.handle, buf, 8u, 0u, &frames) == BLOOD_AUDIO_OK && frames == 4u);
    for (int i = 0; i < 8; i++) {
        assert(buf[i] == expected[i]);
    }
    blood_audio_close(info.handle);
}

typedef struct BlockedOpArgs {
    uint64_t handle;
    int      kind; /* 0=write, 1=read, 2=drain */
    int32_t  rc;
    uint64_t frames;
} BlockedOpArgs;

static void *blocked_op_thread(void *arg) {
    BlockedOpArgs *a = (BlockedOpArgs *)arg;
    float buf[16];
    memset(buf, 0, sizeof(buf));
    if (a->kind == 0) {
        a->rc = blood_audio_write(a->handle, buf, 16u, 5000u, &a->frames);
    } else if (a->kind == 1) {
        a->rc = blood_audio_read(a->handle, buf, 16u, 5000u, &a->frames);
    } else {
        a->rc = blood_audio_drain(a->handle, 5000u);
    }
    return NULL;
}

static void fill_output_ring(uint64_t h, uint64_t cap) {
    float buf[128];
    memset(buf, 0, sizeof(buf));
    uint64_t done = 0u;
    while (done < cap) {
        uint64_t w = 0u;
        assert(blood_audio_write(h, buf, 128u, 0u, &w) == BLOOD_AUDIO_OK);
        if (w == 0u) {
            break;
        }
        done += w;
    }
}

static void test_blocking_wakeups_and_listeners(void) {
    uint8_t def[1] = { 0u };
    struct OpenInfo info;
    struct RawStats st;
    pthread_t t;
    pthread_t t2;

    /* 1. close() wakes blocked write. */
    mock_reset();
    blood_audio_mac_test_set_api(mock_api_provider);
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 1u, 500u, def, 1u, &info) == BLOOD_AUDIO_OK);
    fill_output_ring(info.handle, info.capacity_frames);
    BlockedOpArgs w_args = { .handle = info.handle, .kind = 0, .rc = 999, .frames = 99u };
    assert(pthread_create(&t, NULL, blocked_op_thread, &w_args) == 0);
    sleep_ms(30u);
    /* Concurrent zero-timeout write while first writer is blocked returns OK + 0 immediately. */
    uint64_t zf = 99u;
    float zbuf[2] = { 0.0f, 0.0f };
    assert(blood_audio_write(info.handle, zbuf, 2u, 0u, &zf) == BLOOD_AUDIO_OK && zf == 0u);
    /* Concurrent drain queued behind blocked write aborts INVALID on pause. */
    BlockedOpArgs d_args = { .handle = info.handle, .kind = 2, .rc = 999 };
    assert(pthread_create(&t2, NULL, blocked_op_thread, &d_args) == 0);
    sleep_ms(20u);
    assert(blood_audio_set_paused(info.handle, 1u) == BLOOD_AUDIO_OK);
    assert(pthread_join(t2, NULL) == 0);
    assert(d_args.rc == BLOOD_AUDIO_ERR_INVALID);
    blood_audio_close(info.handle);
    assert(pthread_join(t, NULL) == 0);
    assert(w_args.rc == BLOOD_AUDIO_ERR_CLOSED);

    /* 2. close() wakes blocked read. */
    assert(blood_audio_open(BLOOD_AUDIO_DIR_INPUT, 48000u, 2u, 1u, 500u, def, 1u, &info) == BLOOD_AUDIO_OK);
    BlockedOpArgs r_args = { .handle = info.handle, .kind = 1, .rc = 999 };
    assert(pthread_create(&t, NULL, blocked_op_thread, &r_args) == 0);
    sleep_ms(30u);
    blood_audio_close(info.handle);
    assert(pthread_join(t, NULL) == 0);
    assert(r_args.rc == BLOOD_AUDIO_ERR_CLOSED);

    /* 3. close() and set_paused(1) wake blocked drain. */
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 1u, 500u, def, 1u, &info) == BLOOD_AUDIO_OK);
    assert(blood_audio_write(info.handle, zbuf, 2u, 0u, &zf) == BLOOD_AUDIO_OK && zf == 1u);
    BlockedOpArgs d1 = { .handle = info.handle, .kind = 2, .rc = 999 };
    assert(pthread_create(&t, NULL, blocked_op_thread, &d1) == 0);
    sleep_ms(30u);
    assert(blood_audio_set_paused(info.handle, 1u) == BLOOD_AUDIO_OK);
    assert(pthread_join(t, NULL) == 0);
    assert(d1.rc == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_set_paused(info.handle, 0u) == BLOOD_AUDIO_OK);
    BlockedOpArgs d2 = { .handle = info.handle, .kind = 2, .rc = 999 };
    assert(pthread_create(&t, NULL, blocked_op_thread, &d2) == 0);
    sleep_ms(30u);
    blood_audio_close(info.handle);
    assert(pthread_join(t, NULL) == 0);
    assert(d2.rc == BLOOD_AUDIO_ERR_CLOSED);

    /* 4. DeviceIsAlive == 0 wakes blocked write with DISCONNECTED; stats still OK. */
    mock_reset();
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 1u, 500u, def, 1u, &info) == BLOOD_AUDIO_OK);
    fill_output_ring(info.handle, info.capacity_frames);
    /* Spurious unchanged notifications keep stream RUNNING. */
    mock_fire_listeners(kAudioDevicePropertyDeviceIsAlive);
    mock_fire_listeners(kAudioDevicePropertyNominalSampleRate);
    mock_fire_listeners(kAudioDevicePropertyStreamConfiguration);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK && st.state == BLOOD_AUDIO_STATE_RUNNING);

    BlockedOpArgs w2 = { .handle = info.handle, .kind = 0, .rc = 999 };
    assert(pthread_create(&t, NULL, blocked_op_thread, &w2) == 0);
    sleep_ms(30u);
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.dev_alive[MOCK_DEV_OUT] = 0u;
    (void)pthread_mutex_unlock(&g_mock.mu);
    mock_fire_listeners(kAudioDevicePropertyDeviceIsAlive);
    assert(pthread_join(t, NULL) == 0);
    assert(w2.rc == BLOOD_AUDIO_ERR_DISCONNECTED);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK && st.state == BLOOD_AUDIO_STATE_DISCONNECTED);
    assert(blood_audio_drain(info.handle, 0u) == BLOOD_AUDIO_ERR_DISCONNECTED);
    assert(blood_audio_set_paused(info.handle, 0u) == BLOOD_AUDIO_ERR_DISCONNECTED);
    assert(blood_audio_write(info.handle, NULL, 0u, 0u, &zf) == BLOOD_AUDIO_OK && zf == 0u);
    blood_audio_close(info.handle);

    /* 5. ServiceRestarted wakes blocked read. */
    mock_reset();
    assert(blood_audio_open(BLOOD_AUDIO_DIR_INPUT, 48000u, 2u, 1u, 500u, def, 1u, &info) == BLOOD_AUDIO_OK);
    BlockedOpArgs r2 = { .handle = info.handle, .kind = 1, .rc = 999 };
    assert(pthread_create(&t, NULL, blocked_op_thread, &r2) == 0);
    sleep_ms(30u);
    mock_fire_listeners(kAudioHardwarePropertyServiceRestarted);
    assert(pthread_join(t, NULL) == 0);
    assert(r2.rc == BLOOD_AUDIO_ERR_DISCONNECTED);
    blood_audio_close(info.handle);

    /* 6. NominalSampleRate change and StreamConfiguration change disconnect stream. */
    mock_reset();
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 1u, 500u, def, 1u, &info) == BLOOD_AUDIO_OK);
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.dev_rate[MOCK_DEV_OUT] = 96000.0;
    (void)pthread_mutex_unlock(&g_mock.mu);
    mock_fire_listeners(kAudioDevicePropertyNominalSampleRate);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK && st.state == BLOOD_AUDIO_STATE_DISCONNECTED);
    blood_audio_close(info.handle);

    mock_reset();
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 1u, 500u, def, 1u, &info) == BLOOD_AUDIO_OK);
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.dev_out_ch[MOCK_DEV_OUT] = 1u;
    (void)pthread_mutex_unlock(&g_mock.mu);
    mock_fire_listeners(kAudioDevicePropertyStreamConfiguration);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK && st.state == BLOOD_AUDIO_STATE_DISCONNECTED);
    blood_audio_close(info.handle);
}

typedef struct ListenerHammerArgs {
    MockListener ml;
} ListenerHammerArgs;

static void *listener_hammer_thread(void *arg) {
    ListenerHammerArgs *a = (ListenerHammerArgs *)arg;
    for (int i = 0; i < 64; i++) {
        (void)a->ml.proc(a->ml.obj, 1u, &a->ml.addr, a->ml.client_data);
    }
    return NULL;
}

static void test_concurrent_listener_during_close(void) {
    mock_reset();
    blood_audio_mac_test_set_api(mock_api_provider);
    uint8_t def[1] = { 0u };

    for (int iter = 0; iter < 64; iter++) {
        struct OpenInfo info;
        assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 10u, 500u, def, 1u, &info)
               == BLOOD_AUDIO_OK);
        MockListener alive_ml;
        MockListener restart_ml;
        bool got_alive = false;
        bool got_restart = false;
        (void)pthread_mutex_lock(&g_mock.mu);
        for (uint32_t i = 0u; i < MOCK_MAX_LISTENERS; i++) {
            if (!g_mock.listeners[i].active) {
                continue;
            }
            if (g_mock.listeners[i].addr.mSelector == kAudioDevicePropertyDeviceIsAlive) {
                alive_ml = g_mock.listeners[i];
                got_alive = true;
            } else if (g_mock.listeners[i].addr.mSelector == kAudioHardwarePropertyServiceRestarted) {
                restart_ml = g_mock.listeners[i];
                got_restart = true;
            }
        }
        (void)pthread_mutex_unlock(&g_mock.mu);
        assert(got_alive && got_restart);

        ListenerHammerArgs ha = { .ml = alive_ml };
        ListenerHammerArgs hr = { .ml = restart_ml };
        pthread_t ta;
        pthread_t tr;
        assert(pthread_create(&ta, NULL, listener_hammer_thread, &ha) == 0);
        assert(pthread_create(&tr, NULL, listener_hammer_thread, &hr) == 0);
        blood_audio_close(info.handle);
        assert(pthread_join(ta, NULL) == 0);
        assert(pthread_join(tr, NULL) == 0);

        /* Late callbacks after close + free must be completely harmless (no UAF). */
        (void)alive_ml.proc(alive_ml.obj, 1u, &alive_ml.addr, alive_ml.client_data);
        (void)restart_ml.proc(restart_ml.obj, 1u, &restart_ml.addr, restart_ml.client_data);
    }
    assert(blood_audio_mac_test_listener_count() == 0u);
    assert(mock_active_listener_count() == 0u);
}

typedef struct BarrierOpenArgs {
    pthread_mutex_t *mu;
    pthread_cond_t  *cv;
    bool            *go;
    uint32_t        *ready;
    int32_t          rc;
} BarrierOpenArgs;

static void *barrier_open_thread(void *arg) {
    BarrierOpenArgs *a = (BarrierOpenArgs *)arg;
    (void)pthread_mutex_lock(a->mu);
    (*a->ready)++;
    (void)pthread_cond_broadcast(a->cv);
    while (!*a->go) {
        (void)pthread_cond_wait(a->cv, a->mu);
    }
    (void)pthread_mutex_unlock(a->mu);

    uint8_t def[1] = { 0u };
    struct OpenInfo info;
    a->rc = blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 10u, 60u, def, 1u, &info);
    if (a->rc == BLOOD_AUDIO_OK) {
        blood_audio_close(info.handle);
    }
    return NULL;
}

static void test_open_timeout_and_orphan_cap(void) {
    mock_reset();
    blood_audio_mac_test_set_api(mock_api_provider);
    uint8_t def[1] = { 0u };
    struct OpenInfo info;

    /* Single hung open -> TIMEOUT, orphan_count == 1, release -> 0. */
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.block_init = true;
    (void)pthread_mutex_unlock(&g_mock.mu);

    uint64_t t0 = blood_audio_now_ms();
    int32_t rc = blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 10u, 50u, def, 1u, &info);
    uint64_t elapsed = blood_audio_now_ms() - t0;
    assert(rc == BLOOD_AUDIO_ERR_TIMEOUT);
    assert(elapsed >= 40u && elapsed < 2000u);
    assert(blood_audio_mac_test_orphan_count() == 1u);
    assert(blood_audio_mac_test_permit_count() == 1u);

    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.block_init = false;
    (void)pthread_cond_broadcast(&g_mock.cv);
    (void)pthread_mutex_unlock(&g_mock.mu);
    mock_wait_orphans_zero();
    assert(g_mock.unit_dispose_calls == g_mock.unit_new_calls);
    assert(blood_audio_mac_test_listener_count() == 0u);

    /* 12 simultaneous blocked opens -> at most 8 TIMEOUT, at least 4 BUSY, never > 8 blocked. */
    mock_reset();
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.block_init = true;
    (void)pthread_mutex_unlock(&g_mock.mu);

    pthread_mutex_t bmu = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t bcv = PTHREAD_COND_INITIALIZER;
    bool go = false;
    uint32_t ready = 0u;
    pthread_t threads[12];
    BarrierOpenArgs args[12];
    for (int i = 0; i < 12; i++) {
        args[i] = (BarrierOpenArgs){ .mu = &bmu, .cv = &bcv, .go = &go, .ready = &ready, .rc = 999 };
        assert(pthread_create(&threads[i], NULL, barrier_open_thread, &args[i]) == 0);
    }
    (void)pthread_mutex_lock(&bmu);
    while (ready < 12u) {
        (void)pthread_cond_wait(&bcv, &bmu);
    }
    go = true;
    (void)pthread_cond_broadcast(&bcv);
    (void)pthread_mutex_unlock(&bmu);

    uint32_t timeouts = 0u;
    uint32_t busys = 0u;
    for (int i = 0; i < 12; i++) {
        assert(pthread_join(threads[i], NULL) == 0);
        if (args[i].rc == BLOOD_AUDIO_ERR_TIMEOUT) {
            timeouts++;
        } else if (args[i].rc == BLOOD_AUDIO_ERR_BUSY) {
            busys++;
        } else {
            assert(false);
        }
    }
    assert(timeouts <= BLOOD_AUDIO_MAX_ORPHANS);
    assert(busys >= 4u);
    assert(timeouts + busys == 12u);
    assert(blood_audio_mac_test_orphan_count() == timeouts);
    assert(blood_audio_mac_test_permit_count() == timeouts);

    (void)pthread_mutex_lock(&g_mock.mu);
    assert(g_mock.max_blocked_in_init <= BLOOD_AUDIO_MAX_ORPHANS);
    g_mock.block_init = false;
    (void)pthread_cond_broadcast(&g_mock.cv);
    (void)pthread_mutex_unlock(&g_mock.mu);
    mock_wait_orphans_zero();
    assert(g_mock.unit_dispose_calls == g_mock.unit_new_calls);
    assert(blood_audio_mac_test_listener_count() == 0u);
    assert(mock_active_listener_count() == 0u);

    (void)pthread_cond_destroy(&bcv);
    (void)pthread_mutex_destroy(&bmu);
}

static const BloodMacApi *null_api_provider(void) {
    return NULL;
}

static void test_hardening_regressions(void) {
    uint8_t def[1] = { 0u };
    struct OpenInfo info;
    struct RawStats st;
    AudioTimeStamp ts;
    memset(&ts, 0, sizeof(ts));

    /* 1. Missing or NULL test provider fails closed (never falls through to real hardware). */
    blood_audio_mac_test_set_api(NULL);
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 100u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_UNSUPPORTED);
    blood_audio_mac_test_set_api(null_api_provider);
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 100u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_UNSUPPORTED);

    blood_audio_mac_test_set_api(mock_api_provider);

    /* 2. Bad stride & unpacked ASBD rejected. */
    mock_reset();
    g_mock.return_bad_stride_asbd = true;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 200u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_FORMAT);
    g_mock.return_bad_stride_asbd = false;
    g_mock.return_unpacked_asbd = true;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 200u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_FORMAT);
    g_mock.return_unpacked_asbd = false;

    /* 3. Truncated StreamConfiguration AudioBufferList rejected (not silently clamped). */
    mock_reset();
    g_mock.truncate_stream_cfg = true;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 200u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_INVALID);
    g_mock.truncate_stream_cfg = false;

    /* 4. Persistent NotReady on both nominal-rate queries fails closed (BUSY + os_error) when
     *    hw_asbd provided a baseline; a one-shot discovery failure opens cleanly with hw_asbd
     *    (44100) and detects a subsequent change to 96000 via the single-source retry timer; and
     *    when NominalSampleRate is unsupported during open, hw_asbd still serves as provisional
     *    baseline so even the VERY FIRST rate notification at 96000 disconnects immediately. */
    mock_reset();
    g_mock.dev_rate[MOCK_DEV_OUT] = 44100.0;
    g_mock.force_nominal_rate_err = kAudioHardwareNotReadyError;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 44100u, 2u, 100u, 200u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_BUSY);
    assert(info.os_error == (int32_t)kAudioHardwareNotReadyError);

    mock_reset();
    g_mock.dev_rate[MOCK_DEV_OUT] = 44100.0;
    g_mock.force_nominal_rate_err = kAudioHardwareUnknownPropertyError;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 44100u, 2u, 100u, 200u, def, 1u, &info)
           == BLOOD_AUDIO_OK);
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.dev_rate[MOCK_DEV_OUT] = 96000.0;
    g_mock.force_nominal_rate_err = noErr;
    (void)pthread_mutex_unlock(&g_mock.mu);
    mock_fire_listeners(kAudioDevicePropertyNominalSampleRate);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK && st.state == BLOOD_AUDIO_STATE_DISCONNECTED);
    blood_audio_close(info.handle);

    mock_reset();
    g_mock.dev_rate[MOCK_DEV_OUT] = 44100.0;
    g_mock.fail_nominal_rate_once = true;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 44100u, 2u, 100u, 200u, def, 1u, &info)
           == BLOOD_AUDIO_OK);
    mock_fire_listeners(kAudioDevicePropertyNominalSampleRate);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK && st.state == BLOOD_AUDIO_STATE_RUNNING);
    /* Subsequent change to 96000 masked by transient NotReady: still RUNNING right away,
     * then caught by the bounded reschedulable retry timer once NotReady clears. */
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.dev_rate[MOCK_DEV_OUT] = 96000.0;
    g_mock.force_nominal_rate_err = kAudioHardwareNotReadyError;
    (void)pthread_mutex_unlock(&g_mock.mu);
    mock_fire_listeners(kAudioDevicePropertyNominalSampleRate);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK && st.state == BLOOD_AUDIO_STATE_RUNNING);
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.force_nominal_rate_err = noErr;
    (void)pthread_mutex_unlock(&g_mock.mu);
    for (int wait_i = 0; wait_i < 100; wait_i++) {
        assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
        if (st.state == BLOOD_AUDIO_STATE_DISCONNECTED) {
            break;
        }
        sleep_ms(10u);
    }
    assert(st.state == BLOOD_AUDIO_STATE_DISCONNECTED);
    blood_audio_close(info.handle);
    sleep_ms(30u);

    /* 5. Mid-open rate mutation is caught as DISCONNECTED; unrelated NotReady on recheck
     *    preserves BUSY and os_error instead of collapsing to DISCONNECTED. */
    mock_reset();
    g_mock.mutate_rate_on_add_listener = 96000.0;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 200u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_DISCONNECTED);
    assert(g_mock.unit_start_calls == 0u);
    assert(blood_audio_mac_test_listener_count() == 0u);

    mock_reset();
    g_mock.arm_alive_not_ready_on_add_listener = true;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 200u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_BUSY);
    assert(info.os_error == (int32_t)kAudioHardwareNotReadyError);
    assert(g_mock.unit_start_calls == 0u);
    g_mock.force_alive_err = noErr;

    /* 6. Input MaximumFramesPerSlice > cap is lowered via uninit->set->reinit, or fails FORMAT. */
    mock_reset();
    g_mock.max_slice = BLOOD_AUDIO_MAX_SLICE_FRAMES + 1024u;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_INPUT, 48000u, 1u, 100u, 200u, def, 1u, &info)
           == BLOOD_AUDIO_OK);
    assert(g_mock.last_unit->max_slice == BLOOD_AUDIO_MAX_SLICE_FRAMES);
    blood_audio_close(info.handle);
    mock_reset();
    g_mock.max_slice = BLOOD_AUDIO_MAX_SLICE_FRAMES + 1024u;
    g_mock.reject_set_max_slice = true;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_INPUT, 48000u, 1u, 100u, 200u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_FORMAT);
    assert(g_mock.unit_start_calls == 0u);

    /* 7. Stale input OutputIsSilence cleared, short capture accounted, permanent error disconnects. */
    mock_reset();
    g_mock.max_slice = 64u;
    g_mock.input_render_status = noErr;
    g_mock.input_render_silence = false;
    g_mock.input_render_planar = false;
    g_mock.input_render_channels = 2u;
    g_mock.input_render_fill_frames = 4u;
    float cap_vals[8] = { 0.5f, -0.5f, 0.25f, -0.25f, 0.1f, -0.1f, 0.9f, -0.9f };
    memcpy(g_mock.input_render_fill, cap_vals, sizeof(cap_vals));
    assert(blood_audio_open(BLOOD_AUDIO_DIR_INPUT, 48000u, 2u, 10u, 200u, def, 1u, &info) == BLOOD_AUDIO_OK);
    MockUnit *u = g_mock.last_unit;
    AudioUnitRenderActionFlags flags = kAudioUnitRenderAction_OutputIsSilence;
    assert(u->input_cb(u->input_refcon, &flags, &ts, 1u, 10u, NULL) == noErr);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.buffered_frames == 4u && st.dropped_frames == 6u && st.xruns == 1u);
    float rbuf[8];
    uint64_t got = 0u;
    assert(blood_audio_read(info.handle, rbuf, 8u, 0u, &got) == BLOOD_AUDIO_OK && got == 4u);
    assert(rbuf[0] == 0.5f && rbuf[7] == -0.9f);
    g_mock.input_render_status = kAudioUnitErr_Unauthorized;
    assert(u->input_cb(u->input_refcon, &flags, &ts, 1u, 4u, NULL) == kAudioUnitErr_Unauthorized);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK && st.state == BLOOD_AUDIO_STATE_DISCONNECTED);
    blood_audio_close(info.handle);

    /* 8. Failed AudioObjectRemovePropertyListener reserves capacity with backpressure (zero
     *    silently dropped removals) and drains completely once removal recovers. */
    mock_reset();
    g_mock.force_remove_listener_err = kAudioHardwareNotReadyError;
    bool hit_busy = false;
    for (uint32_t i = 0u; i < 200u; i++) {
        int32_t orc = blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 10u, 200u, def, 1u, &info);
        if (orc == BLOOD_AUDIO_ERR_BUSY) {
            hit_busy = true;
            break;
        }
        assert(orc == BLOOD_AUDIO_OK);
        blood_audio_close(info.handle);
    }
    assert(hit_busy);
    assert(blood_audio_mac_test_listener_count() == 0u);
    assert(blood_audio_mac_test_pending_removal_count() == mock_active_listener_count());
    assert(blood_audio_mac_test_pending_removal_count() == BLOOD_AUDIO_PENDING_REMOVAL_CAP);
    g_mock.force_remove_listener_err = noErr;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 10u, 200u, def, 1u, &info) == BLOOD_AUDIO_OK);
    blood_audio_close(info.handle);
    assert(blood_audio_mac_test_pending_removal_count() == 0u);
    assert(mock_active_listener_count() == 0u);

    /* 9. Failed AudioOutputUnitStop quarantines stream so a lingering callback never UAFs. */
    mock_reset();
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 10u, 200u, def, 1u, &info) == BLOOD_AUDIO_OK);
    u = g_mock.last_unit;
    AURenderCallback saved_cb = u->render_cb;
    void *saved_ref = u->render_refcon;
    g_mock.force_stop_err = kAudioHardwareNotReadyError;
    blood_audio_close(info.handle);
    assert(blood_audio_mac_test_quarantine_count() == 1u);
    assert(blood_audio_mac_test_listener_count() == 0u);
    float sil_buf[8] = { 1, 1, 1, 1, 1, 1, 1, 1 };
    BloodAudioBufferListStorage sabl;
    memset(&sabl, 0, sizeof(sabl));
    sabl.list32.mNumberBuffers = 1u;
    sabl.list32.mBuffers[0].mNumberChannels = 2u;
    sabl.list32.mBuffers[0].mDataByteSize = sizeof(sil_buf);
    sabl.list32.mBuffers[0].mData = sil_buf;
    flags = 0u;
    assert(saved_cb(saved_ref, &flags, &ts, 0u, 4u, &sabl.abl) == noErr);
    assert((flags & kAudioUnitRenderAction_OutputIsSilence) != 0u && sil_buf[0] == 0.0f);
    /* Once stop recovers, a subsequent open drains the quarantine and disposes the unit. */
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.force_stop_err = noErr;
    (void)pthread_mutex_unlock(&g_mock.mu);
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 10u, 200u, def, 1u, &info) == BLOOD_AUDIO_OK);
    assert(blood_audio_mac_test_quarantine_count() == 0u);
    blood_audio_close(info.handle);
    assert(g_mock.unit_dispose_calls == g_mock.unit_new_calls);

    /* 10. Timed-out capture open NEVER calls AudioOutputUnitStart once unblocked. */
    mock_reset();
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.block_init = true;
    (void)pthread_mutex_unlock(&g_mock.mu);
    assert(blood_audio_open(BLOOD_AUDIO_DIR_INPUT, 48000u, 1u, 10u, 40u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_TIMEOUT);
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.block_init = false;
    (void)pthread_cond_broadcast(&g_mock.cv);
    (void)pthread_mutex_unlock(&g_mock.mu);
    mock_wait_orphans_zero();
    assert(g_mock.unit_start_calls == 0u);
    assert(g_mock.unit_dispose_calls == g_mock.unit_new_calls);

    /* 11. Planar fallback preserves requested mono channel before dropping to stereo hw. */
    mock_reset();
    g_mock.dev_in_ch[MOCK_DEV_IN] = 2u;
    g_mock.reject_all_interleaved = true;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_INPUT, 48000u, 1u, 100u, 200u, def, 1u, &info)
           == BLOOD_AUDIO_OK);
    assert(info.channels == 1u);
    blood_audio_close(info.handle);
    g_mock.reject_all_interleaved = false;

    /* 12. Disconnect from listener wakes a second caller queued behind blocked io_busy. */
    mock_reset();
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 1u, 500u, def, 1u, &info) == BLOOD_AUDIO_OK);
    fill_output_ring(info.handle, info.capacity_frames);
    BlockedOpArgs ba1 = { .handle = info.handle, .kind = 0, .rc = 999 };
    BlockedOpArgs ba2 = { .handle = info.handle, .kind = 2, .rc = 999 };
    pthread_t bt1;
    pthread_t bt2;
    assert(pthread_create(&bt1, NULL, blocked_op_thread, &ba1) == 0);
    sleep_ms(20u);
    assert(pthread_create(&bt2, NULL, blocked_op_thread, &ba2) == 0);
    sleep_ms(20u);
    mock_fire_listeners(kAudioHardwarePropertyServiceRestarted);
    assert(pthread_join(bt1, NULL) == 0);
    assert(pthread_join(bt2, NULL) == 0);
    assert(ba1.rc == BLOOD_AUDIO_ERR_DISCONNECTED);
    assert(ba2.rc == BLOOD_AUDIO_ERR_DISCONNECTED);
    blood_audio_close(info.handle);

    /* 13. Consecutive oversized or zero-progress capture slices hit cap and disconnect. */
    mock_reset();
    g_mock.max_slice = 64u;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_INPUT, 48000u, 1u, 10u, 200u, def, 1u, &info) == BLOOD_AUDIO_OK);
    u = g_mock.last_unit;
    for (uint32_t i = 0u; i < BLOOD_AUDIO_MAX_CONSEC_RENDER_ERRS; i++) {
        flags = 0u;
        assert(u->input_cb(u->input_refcon, &flags, &ts, 1u, 128u, NULL) == noErr);
    }
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK && st.state == BLOOD_AUDIO_STATE_DISCONNECTED);
    blood_audio_close(info.handle);

    mock_reset();
    g_mock.max_slice = 64u;
    g_mock.input_render_status = noErr;
    g_mock.input_render_channels = 1u;
    g_mock.input_render_fill_frames = 0u; /* zero-progress renders */
    assert(blood_audio_open(BLOOD_AUDIO_DIR_INPUT, 48000u, 1u, 10u, 200u, def, 1u, &info) == BLOOD_AUDIO_OK);
    u = g_mock.last_unit;
    for (uint32_t i = 0u; i < BLOOD_AUDIO_MAX_CONSEC_RENDER_ERRS; i++) {
        flags = 0u;
        assert(u->input_cb(u->input_refcon, &flags, &ts, 1u, 16u, NULL) == noErr);
    }
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK && st.state == BLOOD_AUDIO_STATE_DISCONNECTED);
    blood_audio_close(info.handle);

    /* 14. Post-registration liveness loss returns DISCONNECTED (not NO_DEVICE), and nonfatal
     *     nominal-rate recheck failure on an established baseline returns BUSY + os_error. */
    mock_reset();
    g_mock.arm_alive_dead_on_add_listener = true;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 200u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_DISCONNECTED);
    mock_reset();
    g_mock.arm_rate_not_ready_on_add_listener = true;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 200u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_BUSY);
    assert(info.os_error == (int32_t)kAudioHardwareNotReadyError);

    /* 15. Early AudioUnit disposal failure is quarantined and recovered on the next open. */
    mock_reset();
    g_mock.force_format_err = kAudioUnitErr_FormatNotSupported;
    g_mock.force_dispose_err = kAudioHardwareNotReadyError;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 200u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_FORMAT);
    assert(blood_audio_mac_test_quarantine_count() == 1u);
    g_mock.force_format_err = noErr;
    g_mock.force_dispose_err = noErr;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 200u, def, 1u, &info)
           == BLOOD_AUDIO_OK);
    assert(blood_audio_mac_test_quarantine_count() == 0u);
    blood_audio_close(info.handle);

    /* 16. Max-slice renegotiation preserves BUSY + os_error on kAudioHardwareNotReadyError. */
    mock_reset();
    g_mock.max_slice = BLOOD_AUDIO_MAX_SLICE_FRAMES + 1024u;
    g_mock.force_set_max_slice_err = kAudioHardwareNotReadyError;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_INPUT, 48000u, 1u, 100u, 200u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_BUSY);
    assert(info.os_error == (int32_t)kAudioHardwareNotReadyError);

    /* 17. Per-property retry budgets are independent (alive 1st failure does not inherit rate's 4). */
    mock_reset();
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 10u, 200u, def, 1u, &info) == BLOOD_AUDIO_OK);
    (void)pthread_mutex_lock(&g_listener_mu);
    for (uint32_t i = 0u; i < BLOOD_AUDIO_LISTENER_CAP; i++) {
        if (g_listeners[i].token != 0u) {
            g_listeners[i].attempts[BLOOD_LISTENER_PROP_RATE] = 4u;
        }
    }
    (void)pthread_mutex_unlock(&g_listener_mu);
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.force_alive_err = kAudioHardwareNotReadyError;
    (void)pthread_mutex_unlock(&g_mock.mu);
    mock_fire_listeners(kAudioDevicePropertyDeviceIsAlive);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK && st.state == BLOOD_AUDIO_STATE_RUNNING);
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.force_alive_err = noErr;
    (void)pthread_mutex_unlock(&g_mock.mu);
    blood_audio_close(info.handle);
    sleep_ms(30u);

    /* 18. In-flight drain reservations enforce admission backpressure for both queues. */
    mock_reset();
    (void)pthread_mutex_lock(&g_quarantine_mu);
    g_quarantine_in_flight = BLOOD_AUDIO_MAX_QUARANTINED;
    (void)pthread_mutex_unlock(&g_quarantine_mu);
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 10u, 200u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_BUSY);
    (void)pthread_mutex_lock(&g_quarantine_mu);
    g_quarantine_in_flight = 0u;
    (void)pthread_mutex_unlock(&g_quarantine_mu);

    (void)pthread_mutex_lock(&g_listener_mu);
    g_pending_in_flight = BLOOD_AUDIO_PENDING_REMOVAL_CAP;
    (void)pthread_mutex_unlock(&g_listener_mu);
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 10u, 200u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_BUSY);
    (void)pthread_mutex_lock(&g_listener_mu);
    g_pending_in_flight = 0u;
    (void)pthread_mutex_unlock(&g_listener_mu);

    /* 19. Pre-expired deadline stops quarantine & pending-removal drains without touching them. */
    mock_reset();
    g_mock.force_format_err = kAudioUnitErr_FormatNotSupported;
    g_mock.force_dispose_err = kAudioHardwareNotReadyError;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 10u, 200u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_FORMAT);
    g_mock.force_format_err = noErr;
    g_mock.force_dispose_err = noErr;
    uint32_t disp_before = g_mock.unit_dispose_calls;
    _Atomic uint32_t ab = 1u;
    quarantine_drain_until(&ab, UINT64_MAX);
    assert(g_mock.unit_dispose_calls == disp_before);
    assert(blood_audio_mac_test_quarantine_count() == 1u);
    quarantine_drain_until(NULL, UINT64_MAX);
    assert(blood_audio_mac_test_quarantine_count() == 0u);
    assert(g_mock.unit_dispose_calls == disp_before + 1u);

    /* 20. Mid-drain expiry in verify_device_alive & query_device_channels stops before get_data. */
    mock_reset();
    BloodMacApi mapi;
    assert(mac_get_api(&mapi));
    int32_t tmp_os = 0;
    uint32_t tmp_ch = 0u;
    bool tmp_exp = false;
    uint32_t get_before = g_mock.get_data_calls;
    assert(verify_device_alive(&mapi, MOCK_DEV_OUT, true, false, &ab, UINT64_MAX, &tmp_os)
           == BLOOD_AUDIO_ERR_TIMEOUT);
    assert(g_mock.get_data_calls == get_before);
    (void)query_device_channels(
        &mapi, MOCK_DEV_OUT, kAudioObjectPropertyScopeOutput, &tmp_ch, &ab, UINT64_MAX, &tmp_exp);
    assert(tmp_exp);
    assert(g_mock.get_data_calls == get_before);

    /* 21. Burst of 6 notifications while NotReady coalesces into attempt 1 without disconnecting. */
    mock_reset();
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 10u, 200u, def, 1u, &info) == BLOOD_AUDIO_OK);
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.force_nominal_rate_err = kAudioHardwareNotReadyError;
    (void)pthread_mutex_unlock(&g_mock.mu);
    for (int k = 0; k < 6; k++) {
        mock_fire_listeners(kAudioDevicePropertyNominalSampleRate);
    }
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK && st.state == BLOOD_AUDIO_STATE_RUNNING);
    (void)pthread_mutex_lock(&g_listener_mu);
    uint8_t rate_att = 0u;
    for (uint32_t i = 0u; i < BLOOD_AUDIO_LISTENER_CAP; i++) {
        if (g_listeners[i].token != 0u) {
            rate_att = g_listeners[i].attempts[BLOOD_LISTENER_PROP_RATE];
        }
    }
    (void)pthread_mutex_unlock(&g_listener_mu);
    assert(rate_att == 1u);

    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.force_nominal_rate_err = noErr;
    (void)pthread_mutex_unlock(&g_mock.mu);
    blood_audio_close(info.handle);
    sleep_ms(30u);

    /* 22. Fresh stream (no leftover timer): earlier retry deadline (ALIVE 15 ms) reschedules the
     *     single dispatch_source_t down from a genuinely armed +5000 ms RATE deadline. */
    mock_reset();
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 10u, 200u, def, 1u, &info) == BLOOD_AUDIO_OK);
    uint64_t far_due = 0u;
    (void)pthread_mutex_lock(&g_listener_mu);
    assert(g_retry_armed_due_ns == 0u);
    uint64_t t_now = now_monotonic_ns();
    far_due = t_now + 5000000000u;
    for (uint32_t i = 0u; i < BLOOD_AUDIO_LISTENER_CAP; i++) {
        if (g_listeners[i].token != 0u) {
            g_listeners[i].next_due_ns[BLOOD_LISTENER_PROP_RATE] = far_due;
        }
    }
    listener_reschedule_timer_locked(t_now);
    assert(g_retry_armed_due_ns == far_due);
    (void)pthread_mutex_unlock(&g_listener_mu);
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.force_alive_err = kAudioHardwareNotReadyError;
    (void)pthread_mutex_unlock(&g_mock.mu);
    mock_fire_listeners(kAudioDevicePropertyDeviceIsAlive);
    (void)pthread_mutex_lock(&g_listener_mu);
    assert(g_retry_armed_due_ns != 0u && g_retry_armed_due_ns < far_due);
    (void)pthread_mutex_unlock(&g_listener_mu);
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.dev_alive[MOCK_DEV_OUT] = 0u;
    g_mock.force_alive_err = noErr;
    (void)pthread_mutex_unlock(&g_mock.mu);
    for (int w = 0; w < 50; w++) {
        assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
        if (st.state == BLOOD_AUDIO_STATE_DISCONNECTED) {
            break;
        }
        sleep_ms(10u);
    }
    assert(st.state == BLOOD_AUDIO_STATE_DISCONNECTED);
    blood_audio_close(info.handle);
    (void)pthread_mutex_lock(&g_listener_mu);
    assert(g_retry_armed_due_ns == 0u);
    (void)pthread_mutex_unlock(&g_listener_mu);
    sleep_ms(30u);

    /* 23. Terminal transient capture render failure still accounts for dropped_frames and xruns. */
    mock_reset();
    g_mock.max_slice = 64u;
    g_mock.input_render_status = kAudioHardwareNotReadyError;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_INPUT, 48000u, 1u, 10u, 200u, def, 1u, &info) == BLOOD_AUDIO_OK);
    u = g_mock.last_unit;
    for (uint32_t i = 0u; i < BLOOD_AUDIO_MAX_CONSEC_RENDER_ERRS; i++) {
        flags = 0u;
        assert(u->input_cb(u->input_refcon, &flags, &ts, 1u, 10u, NULL) == kAudioHardwareNotReadyError);
    }
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.state == BLOOD_AUDIO_STATE_DISCONNECTED);
    assert(st.dropped_frames == 640u);
    assert(st.xruns == 64u);
    blood_audio_close(info.handle);

    /* 24. Mid-drain expiry inside quarantine_drain_until stops between stop and uninitialize,
     *     preserving need_stop == false so a later drain finishes without calling stop again. */
    mock_reset();
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 10u, 200u, def, 1u, &info) == BLOOD_AUDIO_OK);
    g_mock.force_stop_err = kAudioHardwareNotReadyError;
    blood_audio_close(info.handle);
    assert(blood_audio_mac_test_quarantine_count() == 1u);
    g_mock.force_stop_err = noErr;
    _Atomic uint32_t mid_ab = 0u;
    g_mock.abandon_on_stop = &mid_ab;
    uint32_t stop_before = g_mock.unit_stop_calls;
    uint32_t uninit_before = g_mock.unit_uninit_calls;
    uint32_t disp2_before = g_mock.unit_dispose_calls;
    quarantine_drain_until(&mid_ab, UINT64_MAX);
    assert(g_mock.unit_stop_calls == stop_before + 1u);
    assert(g_mock.unit_uninit_calls == uninit_before);
    assert(g_mock.unit_dispose_calls == disp2_before);
    assert(blood_audio_mac_test_quarantine_count() == 1u);
    quarantine_drain_until(NULL, UINT64_MAX);
    assert(g_mock.unit_stop_calls == stop_before + 1u);
    assert(g_mock.unit_uninit_calls == uninit_before + 1u);
    assert(g_mock.unit_dispose_calls == disp2_before + 1u);
    assert(blood_audio_mac_test_quarantine_count() == 0u);

    /* 25. kAudioHardwareNotRunningError on listener removal retains retry records (not discarded). */
    mock_reset();
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 10u, 200u, def, 1u, &info) == BLOOD_AUDIO_OK);
    g_mock.force_remove_listener_err = kAudioHardwareNotRunningError;
    blood_audio_close(info.handle);
    assert(blood_audio_mac_test_pending_removal_count() == 4u);
    assert(mock_active_listener_count() == 4u);
    g_mock.force_remove_listener_err = noErr;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 10u, 200u, def, 1u, &info) == BLOOD_AUDIO_OK);
    blood_audio_close(info.handle);
    assert(blood_audio_mac_test_pending_removal_count() == 0u);
    assert(mock_active_listener_count() == 0u);

    /* 26. Blocked retry on stream A's device does NOT starve stream B's retry on another device. */
    mock_reset();
    struct OpenInfo info_a, info_b;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 10u, 200u, def, 1u, &info_a) == BLOOD_AUDIO_OK);
    const uint8_t *uid_b = (const uint8_t *)"mock-uid-out-only";
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 10u, 200u, uid_b, 17u, &info_b) == BLOOD_AUDIO_OK);
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.force_alive_err = kAudioHardwareNotReadyError;
    g_mock.block_alive_dev = MOCK_DEV_OUT;
    (void)pthread_mutex_unlock(&g_mock.mu);
    mock_fire_listeners(kAudioDevicePropertyDeviceIsAlive);
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.dev_alive[MOCK_DEV_OUT_ONLY] = 0u;
    g_mock.force_alive_err = noErr;
    (void)pthread_mutex_unlock(&g_mock.mu);
    /* Wait for A's retry worker to enter the blocked query, and verify B still disconnects. */
    bool a_blocked = false;
    bool b_disc = false;
    for (int w = 0; w < 100; w++) {
        (void)pthread_mutex_lock(&g_mock.mu);
        a_blocked = (g_mock.block_alive_entered >= 1u);
        (void)pthread_mutex_unlock(&g_mock.mu);
        assert(blood_audio_stats(info_b.handle, &st) == BLOOD_AUDIO_OK);
        b_disc = (st.state == BLOOD_AUDIO_STATE_DISCONNECTED);
        if (a_blocked && b_disc) {
            break;
        }
        sleep_ms(10u);
    }
    assert(a_blocked && b_disc);
    /* Stream A is still blocked inside its worker while B already disconnected. */
    assert(blood_audio_stats(info_a.handle, &st) == BLOOD_AUDIO_OK && st.state == BLOOD_AUDIO_STATE_RUNNING);
    /* Close A while its retry worker remains blocked; reservation must stay held across close. */
    blood_audio_close(info_a.handle);
    blood_audio_close(info_b.handle);
    assert(blood_audio_mac_test_listener_count() == 0u);
    (void)pthread_mutex_lock(&g_listener_mu);
    assert(g_retry_workers_active == 1u);
    (void)pthread_mutex_unlock(&g_listener_mu);
    /* Repeat close-and-reopen until all BLOOD_AUDIO_LISTENER_MAX_WORKERS slots are held by
     * blocked orphaned workers, then verify an additional due retry fails closed (DISCONNECTED)
     * without spawning a worker beyond the cap. */
    for (uint32_t k = 1u; k < BLOOD_AUDIO_LISTENER_MAX_WORKERS; k++) {
        (void)pthread_mutex_lock(&g_mock.mu);
        g_mock.block_alive_dev = kAudioObjectUnknown;
        (void)pthread_mutex_unlock(&g_mock.mu);
        assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 10u, 200u, def, 1u, &info_a) == BLOOD_AUDIO_OK);
        (void)pthread_mutex_lock(&g_mock.mu);
        g_mock.force_alive_err = kAudioHardwareNotReadyError;
        g_mock.block_alive_dev = MOCK_DEV_OUT;
        (void)pthread_mutex_unlock(&g_mock.mu);
        mock_fire_listeners(kAudioDevicePropertyDeviceIsAlive);
        (void)pthread_mutex_lock(&g_mock.mu);
        g_mock.force_alive_err = noErr;
        (void)pthread_mutex_unlock(&g_mock.mu);
        for (int w = 0; w < 100; w++) {
            (void)pthread_mutex_lock(&g_mock.mu);
            uint32_t ent = g_mock.block_alive_entered;
            (void)pthread_mutex_unlock(&g_mock.mu);
            if (ent >= k + 1u) {
                break;
            }
            sleep_ms(10u);
        }
        (void)pthread_mutex_lock(&g_mock.mu);
        assert(g_mock.block_alive_entered == k + 1u);
        (void)pthread_mutex_unlock(&g_mock.mu);
        blood_audio_close(info_a.handle);
    }
    assert(blood_audio_mac_test_listener_count() == 0u);
    (void)pthread_mutex_lock(&g_listener_mu);
    assert(g_retry_workers_active == BLOOD_AUDIO_LISTENER_MAX_WORKERS);
    (void)pthread_mutex_unlock(&g_listener_mu);

    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.dev_alive[MOCK_DEV_OUT_ONLY] = 1u;
    g_mock.block_alive_dev = kAudioObjectUnknown;
    (void)pthread_mutex_unlock(&g_mock.mu);
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 10u, 200u, uid_b, 17u, &info_b) == BLOOD_AUDIO_OK);
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.force_alive_err = kAudioHardwareNotReadyError;
    (void)pthread_mutex_unlock(&g_mock.mu);
    mock_fire_listeners(kAudioDevicePropertyDeviceIsAlive);
    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.force_alive_err = noErr;
    (void)pthread_mutex_unlock(&g_mock.mu);
    for (int w = 0; w < 100; w++) {
        assert(blood_audio_stats(info_b.handle, &st) == BLOOD_AUDIO_OK);
        if (st.state == BLOOD_AUDIO_STATE_DISCONNECTED) {
            break;
        }
        sleep_ms(10u);
    }
    assert(st.state == BLOOD_AUDIO_STATE_DISCONNECTED);
    blood_audio_close(info_b.handle);

    (void)pthread_mutex_lock(&g_mock.mu);
    g_mock.block_alive_release = true;
    (void)pthread_cond_broadcast(&g_mock.cv);
    while (g_mock.block_alive_done < BLOOD_AUDIO_LISTENER_MAX_WORKERS) {
        (void)pthread_cond_wait(&g_mock.cv, &g_mock.mu);
    }
    (void)pthread_mutex_unlock(&g_mock.mu);
    for (int w = 0; w < 100; w++) {
        (void)pthread_mutex_lock(&g_listener_mu);
        uint32_t act = g_retry_workers_active;
        (void)pthread_mutex_unlock(&g_listener_mu);
        if (act == 0u) {
            break;
        }
        sleep_ms(5u);
    }
    (void)pthread_mutex_lock(&g_listener_mu);
    assert(g_retry_workers_active == 0u);
    (void)pthread_mutex_unlock(&g_listener_mu);

    /* 27. Persistent non-unsupported nominal-rate recheck error fails closed even when neither
     *     discovery nominal rate nor hw_asbd supplied a valid baseline (dev_rate == 0.0). */
    mock_reset();
    g_mock.dev_rate[MOCK_DEV_OUT] = 0.0;
    g_mock.mutate_rate_on_add_listener = 48000.0;
    g_mock.force_nominal_rate_err = kAudioHardwareNotReadyError;
    assert(blood_audio_open(BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 200u, def, 1u, &info)
           == BLOOD_AUDIO_ERR_BUSY);
    assert(info.os_error == (int32_t)kAudioHardwareNotReadyError);
    g_mock.force_nominal_rate_err = noErr;
}

static AVAuthorizationStatus trap_av_auth(void) { abort(); }
static OSStatus trap_get_data_size(
    AudioObjectID a, const AudioObjectPropertyAddress *b, UInt32 c, const void *d, UInt32 *e) {
    (void)a; (void)b; (void)c; (void)d; (void)e; abort();
}
static Boolean trap_has_prop(AudioObjectID a, const AudioObjectPropertyAddress *b) {
    (void)a; (void)b; abort();
}
static OSStatus trap_listener(
    AudioObjectID a, const AudioObjectPropertyAddress *b, AudioObjectPropertyListenerProc c, void *d) {
    (void)a; (void)b; (void)c; (void)d; abort();
}
static AudioComponent trap_comp_find(AudioComponent a, const AudioComponentDescription *b) {
    (void)a; (void)b; abort();
}
static OSStatus trap_comp_new(AudioComponent a, AudioComponentInstance *b) {
    (void)a; (void)b; abort();
}
static OSStatus trap_unit_op(AudioUnit a) { (void)a; abort(); }
static OSStatus trap_unit_set(
    AudioUnit a, AudioUnitPropertyID b, AudioUnitScope c, AudioUnitElement d, const void *e, UInt32 f) {
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; abort();
}
static OSStatus trap_unit_get(
    AudioUnit a, AudioUnitPropertyID b, AudioUnitScope c, AudioUnitElement d, void *e, UInt32 *f) {
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; abort();
}
static OSStatus trap_unit_render(
    AudioUnit a, AudioUnitRenderActionFlags *b, const AudioTimeStamp *c, UInt32 d, UInt32 e, AudioBufferList *f) {
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; abort();
}
static OSStatus real_uid_only_get_data(
    AudioObjectID obj, const AudioObjectPropertyAddress *addr, UInt32 qsz, const void *q, UInt32 *io_sz, void *out) {
    assert(obj == kAudioObjectSystemObject);
    assert(addr->mSelector == kAudioHardwarePropertyTranslateUIDToDevice);
    return AudioObjectGetPropertyData(obj, addr, qsz, q, io_sz, out);
}
static const BloodMacApi *real_uid_only_api(void) {
    static const BloodMacApi k_uid_only = {
        .av_audio_auth_status = trap_av_auth,
        .object_get_data = real_uid_only_get_data,
        .object_get_data_size = trap_get_data_size,
        .object_has_property = trap_has_prop,
        .object_add_listener = trap_listener,
        .object_remove_listener = trap_listener,
        .comp_find_next = trap_comp_find,
        .comp_instance_new = trap_comp_new,
        .comp_instance_dispose = trap_unit_op,
        .unit_set_property = trap_unit_set,
        .unit_get_property = trap_unit_get,
        .unit_initialize = trap_unit_op,
        .unit_uninitialize = trap_unit_op,
        .unit_start = trap_unit_op,
        .unit_stop = trap_unit_op,
        .unit_render = trap_unit_render,
    };
    return &k_uid_only;
}

static void test_real_nonexistent_uid_no_start(void) {
    /* Only kAudioHardwarePropertyTranslateUIDToDevice reaches real CoreAudio; any other call traps. */
    blood_audio_mac_test_set_api(real_uid_only_api);
    const char *bogus = "blood-nonexistent-uid-0000";
    struct OpenInfo info;
    int32_t rc = blood_audio_open(
        BLOOD_AUDIO_DIR_OUTPUT, 48000u, 2u, 100u, 1000u,
        (const uint8_t *)bogus, strlen(bogus), &info);
    assert(rc == BLOOD_AUDIO_ERR_NOT_FOUND);
    assert(info.handle == 0u);
    assert(blood_audio_mac_test_orphan_count() == 0u);
    assert(blood_audio_mac_test_permit_count() == 0u);
    assert(blood_audio_mac_test_listener_count() == 0u);
    blood_audio_mac_test_set_api(NULL);
}

int main(void) {
    test_status_and_auth_mapping();
    test_input_validation();
    test_tcc_and_device_lookup();
    test_output_render_and_drain();
    test_input_callback_and_planar();
    test_blocking_wakeups_and_listeners();
    test_concurrent_listener_during_close();
    test_open_timeout_and_orphan_cap();
    test_hardening_regressions();
    test_real_nonexistent_uid_no_start();
    assert(blood_audio_mac_test_quarantine_count() == 0u);
    assert(blood_audio_mac_test_pending_removal_count() == 0u);
    assert(blood_audio_mac_test_listener_count() == 0u);
    printf("audio_macos_test: all tests passed\n");
    return 0;
}
