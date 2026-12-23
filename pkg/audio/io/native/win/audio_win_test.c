/* Standalone host-compilable C11 test harness for `win/audio_win.c` using
 * `-DBLOOD_AUDIO_TEST_HOOKS`. Runs on Linux/macOS (POSIX PAL) and Windows (Win32 PAL) without
 * opening real audio hardware or emitting audible sound. */
#if !defined(_WIN32) && !defined(__APPLE__)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <unistd.h>
#elif defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#include <unistd.h>
#endif

#ifndef BLOOD_AUDIO_TEST_HOOKS
#define BLOOD_AUDIO_TEST_HOOKS 1
#endif

#include "audio_win.c"

#include <assert.h>
#include <math.h>
#include <stdio.h>

/* Portable short sleep for test pacing (milliseconds). */
static void test_sleep_ms(uint32_t ms) {
#if defined(_WIN32)
    Sleep((DWORD)ms);
#else
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
#endif
}

/* =========================================================================
 * Mock COM / WASAPI state (refcount- & leak-tracked, thread-safe)
 * ========================================================================= */

#define MOCK_MAX_PACKETS 16u
#define MOCK_BUF_BYTES   (16384u * 4u)

typedef struct MockPacket {
    uint8_t  data[4096];
    uint32_t frames;
    uint32_t flags;
    bool     null_data;
    bool     buffer_empty;
} MockPacket;

typedef struct MockState {
    OsMutex mu;
    OsCond  cv;
    bool    init_done;

    /* COM / allocation counters */
    int32_t com_init_calls;
    int32_t com_uninit_calls;
    int32_t com_refs;
    int32_t fmt_allocs;
    int32_t fmt_frees;
    int32_t start_calls;
    int32_t stop_calls;

    /* Caller-thread COM assertion */
#if defined(_WIN32)
    DWORD     caller_tid;
#else
    pthread_t caller_tid;
#endif
    bool      check_not_caller_thread;
    bool      com_called_on_caller_thread;

    /* Additional regression gates */
    bool      block_in_com_uninit;
    bool      in_com_uninit;
    bool      release_com_uninit;
    bool      block_render_get;
    bool      in_render_get;
    bool      release_render_get;
    uint32_t  render_rel_zero_calls;
    bool      cap_alternate_fail_empty;
    uint32_t  cap_alt_step;

    /* Configurable failure injections */
    int32_t com_init_hr;
    int32_t create_enum_hr;
    int32_t get_default_hr;
    int32_t get_device_hr;
    int32_t get_flow_hr;
    uint32_t device_flow;
    int32_t activate_hr;
    int32_t get_mix_hr;
    int32_t get_period_hr;
    int64_t device_period_100ns;
    int32_t initialize_hr;
    int32_t get_buf_size_hr;
    uint32_t buffer_frames;
    int32_t set_event_hr;
    int32_t get_service_hr;
    int32_t prefill_get_buf_hr;
    int32_t prefill_rel_buf_hr;
    int32_t start_hr;
    int32_t stop_hr;
    int32_t padding_hr;
    uint32_t padding_frames;
    int32_t render_get_hr;
    int32_t render_rel_hr;
    bool    render_null_data;
    int32_t next_pkt_hr;
    int32_t cap_get_hr;
    int32_t cap_rel_hr;
    int32_t fail_next_pkt_after;

    /* Mix format returned by GetMixFormat */
    BloodWasapiMixFormat mix_fmt;

    /* Last device ID observed */
    char   last_device_id[BLOOD_AUDIO_MAX_DEVICE_ID + 1u];
    size_t last_device_id_len;
    bool   saw_default_call;

    /* Active audio event handle */
    void *audio_event;

    /* Blocking gate for open_timeout_ms / orphan tests */
    bool     block_in_initialize;
    uint32_t blocked_open_count;
    bool     release_blocked_opens;
    uint32_t max_concurrent_blocked;

    /* Blocking gate for render_release_buffer (drain inflight sentinel test) */
    bool     block_render_release;
    bool     in_render_release;
    bool     release_render_gate;
    uint32_t render_rel_calls;
    uint32_t render_rel_silent_calls;
    uint32_t render_rel_nonzero_calls;
    bool     first_render_done;
    uint8_t  render_staging[MOCK_BUF_BYTES];
    uint8_t  rendered_log[MOCK_BUF_BYTES];
    size_t   rendered_bytes;
    uint32_t rendered_frames;

    /* Capture packet queue */
    MockPacket pkts[MOCK_MAX_PACKETS];
    uint32_t   pkt_head;
    uint32_t   pkt_count;
    uint32_t   next_pkt_calls;
    uint32_t   cap_get_calls;
    uint32_t   cap_rel_calls;
    bool       cap_always_report_nonzero;
    uint32_t   cap_reported_zero_frame_get;
    bool       cap_auto_resignal_empty;
    uint32_t   cap_empty_resignal_limit;
    uint32_t   cap_infinite_packets_left;

    /* Distinct dummy pointers for COM objects (allocated to let ASan catch UAF/double-free) */
} MockState;

static MockState g_mock;

typedef struct MockObj {
    uint32_t kind;
    uint32_t magic;
} MockObj;

#define MOCK_OBJ_MAGIC 0x57415341u

static void mock_note_thread(void) {
    if (!g_mock.check_not_caller_thread) {
        return;
    }
#if defined(_WIN32)
    if (GetCurrentThreadId() == g_mock.caller_tid) {
        g_mock.com_called_on_caller_thread = true;
    }
#else
    if (pthread_equal(pthread_self(), g_mock.caller_tid) != 0) {
        g_mock.com_called_on_caller_thread = true;
    }
#endif
}

static void *mock_alloc_obj(uint32_t kind) {
    MockObj *o = (MockObj *)calloc(1u, sizeof(*o));
    assert(o != NULL);
    o->kind = kind;
    o->magic = MOCK_OBJ_MAGIC;
    g_mock.com_refs++;
    return o;
}

static void mock_reset(void) {
    if (!g_mock.init_done) {
        assert(os_mutex_init(&g_mock.mu));
        assert(os_cond_init(&g_mock.cv));
        g_mock.init_done = true;
    }
    os_mutex_lock(&g_mock.mu);
    OsMutex saved_mu = g_mock.mu;
    OsCond saved_cv = g_mock.cv;
    memset(&g_mock, 0, sizeof(g_mock));
    g_mock.mu = saved_mu;
    g_mock.cv = saved_cv;
    g_mock.init_done = true;

    g_mock.com_init_hr = BLOOD_HR_FROM_U32(BLOOD_HR_S_OK);
    g_mock.device_flow = BLOOD_WASAPI_FLOW_RENDER;
    g_mock.device_period_100ns = 100000; /* 10 ms */
    g_mock.buffer_frames = 480u;
    g_mock.fail_next_pkt_after = -1;
    g_mock.mix_fmt.format_tag = BLOOD_WAVE_FORMAT_IEEE_FLOAT;
    g_mock.mix_fmt.channels = 2u;
    g_mock.mix_fmt.sample_rate = 48000u;
    g_mock.mix_fmt.bits_per_sample = 32u;
    g_mock.mix_fmt.block_align = 8u;
#if defined(_WIN32)
    g_mock.caller_tid = GetCurrentThreadId();
#else
    g_mock.caller_tid = pthread_self();
#endif
    g_mock.check_not_caller_thread = true;
    os_mutex_unlock(&g_mock.mu);
}

static void mock_assert_clean(void) {
    os_mutex_lock(&g_mock.mu);
    assert(g_mock.com_refs == 0);
    assert(g_mock.fmt_allocs == g_mock.fmt_frees);
    assert(!g_mock.com_called_on_caller_thread);
    os_mutex_unlock(&g_mock.mu);
    assert(blood_audio_win_test_orphan_count() == 0u);
    assert(blood_audio_win_test_permit_count() == 0u);
}

static int32_t mock_com_init(bool *out_need_uninit) {
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    g_mock.com_init_calls++;
    int32_t hr = g_mock.com_init_hr;
    *out_need_uninit = ((uint32_t)hr == BLOOD_HR_S_OK || (uint32_t)hr == BLOOD_HR_S_FALSE);
    os_mutex_unlock(&g_mock.mu);
    return hr;
}

static void mock_com_uninit(void) {
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    if (g_mock.block_in_com_uninit) {
        g_mock.in_com_uninit = true;
        os_cond_broadcast(&g_mock.cv);
        while (!g_mock.release_com_uninit) {
            (void)os_cond_wait_until_ms(&g_mock.cv, &g_mock.mu, BLOOD_AUDIO_TIMEOUT_INFINITE);
        }
        g_mock.in_com_uninit = false;
    }
    g_mock.com_uninit_calls++;
    os_cond_broadcast(&g_mock.cv);
    os_mutex_unlock(&g_mock.mu);
}

static void mock_co_task_mem_free(void *ptr) {
    if (ptr == NULL) {
        return;
    }
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    g_mock.fmt_frees++;
    os_mutex_unlock(&g_mock.mu);
    free(ptr);
}

static int32_t mock_create_enumerator(void **out_enum) {
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    int32_t hr = g_mock.create_enum_hr;
    if (BLOOD_HR_SUCCEEDED(hr)) {
        *out_enum = mock_alloc_obj((uint32_t)BLOOD_WASAPI_OBJ_ENUMERATOR);
    } else {
        *out_enum = NULL;
    }
    os_mutex_unlock(&g_mock.mu);
    return hr;
}

static int32_t mock_get_default_endpoint(void *enumerator, uint32_t dir, void **out_dev) {
    (void)enumerator;
    (void)dir;
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    g_mock.saw_default_call = true;
    int32_t hr = g_mock.get_default_hr;
    if (BLOOD_HR_SUCCEEDED(hr)) {
        *out_dev = mock_alloc_obj((uint32_t)BLOOD_WASAPI_OBJ_DEVICE);
    } else {
        *out_dev = NULL;
    }
    os_mutex_unlock(&g_mock.mu);
    return hr;
}

static int32_t mock_get_device(
    void *enumerator, const char *utf8_id, size_t utf8_len, void **out_dev
) {
    (void)enumerator;
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    size_t copy = (utf8_len <= BLOOD_AUDIO_MAX_DEVICE_ID) ? utf8_len : BLOOD_AUDIO_MAX_DEVICE_ID;
    if (copy > 0u) {
        memcpy(g_mock.last_device_id, utf8_id, copy);
    }
    g_mock.last_device_id[copy] = '\0';
    g_mock.last_device_id_len = copy;
    int32_t hr = g_mock.get_device_hr;
    if (BLOOD_HR_SUCCEEDED(hr)) {
        *out_dev = mock_alloc_obj((uint32_t)BLOOD_WASAPI_OBJ_DEVICE);
    } else {
        *out_dev = NULL;
    }
    os_mutex_unlock(&g_mock.mu);
    return hr;
}

static int32_t mock_device_get_data_flow(void *device, uint32_t *out_flow) {
    (void)device;
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    int32_t hr = g_mock.get_flow_hr;
    *out_flow = g_mock.device_flow;
    os_mutex_unlock(&g_mock.mu);
    return hr;
}

static int32_t mock_device_activate_client(void *device, void **out_client) {
    (void)device;
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    int32_t hr = g_mock.activate_hr;
    if (BLOOD_HR_SUCCEEDED(hr)) {
        *out_client = mock_alloc_obj((uint32_t)BLOOD_WASAPI_OBJ_CLIENT);
    } else {
        *out_client = NULL;
    }
    os_mutex_unlock(&g_mock.mu);
    return hr;
}

static void mock_release(void *obj, uint32_t kind) {
    if (obj == NULL) {
        return;
    }
    MockObj *o = (MockObj *)obj;
    assert(o->magic == MOCK_OBJ_MAGIC);
    assert(o->kind == kind);
    o->magic = 0u;
    free(o);
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    assert(g_mock.com_refs > 0);
    g_mock.com_refs--;
    os_cond_broadcast(&g_mock.cv);
    os_mutex_unlock(&g_mock.mu);
}

static int32_t mock_client_get_mix_format(
    void *client, void **out_raw_fmt, BloodWasapiMixFormat *out_info
) {
    (void)client;
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    int32_t hr = g_mock.get_mix_hr;
    if (BLOOD_HR_SUCCEEDED(hr)) {
        *out_raw_fmt = malloc(40u);
        assert(*out_raw_fmt != NULL);
        *out_info = g_mock.mix_fmt;
        g_mock.fmt_allocs++;
    } else {
        *out_raw_fmt = NULL;
        memset(out_info, 0, sizeof(*out_info));
    }
    os_mutex_unlock(&g_mock.mu);
    return hr;
}

static int32_t mock_client_get_device_period(void *client, int64_t *out_def) {
    (void)client;
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    int32_t hr = g_mock.get_period_hr;
    *out_def = g_mock.device_period_100ns;
    os_mutex_unlock(&g_mock.mu);
    return hr;
}

static int32_t mock_client_initialize(void *client, int64_t buffer_100ns, const void *raw_fmt) {
    (void)client;
    assert(buffer_100ns == 0);
    assert(raw_fmt != NULL);
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    if (g_mock.block_in_initialize) {
        g_mock.blocked_open_count++;
        if (g_mock.blocked_open_count > g_mock.max_concurrent_blocked) {
            g_mock.max_concurrent_blocked = g_mock.blocked_open_count;
        }
        os_cond_broadcast(&g_mock.cv);
        while (!g_mock.release_blocked_opens) {
            (void)os_cond_wait_until_ms(&g_mock.cv, &g_mock.mu, BLOOD_AUDIO_TIMEOUT_INFINITE);
        }
        g_mock.blocked_open_count--;
        os_cond_broadcast(&g_mock.cv);
    }
    int32_t hr = g_mock.initialize_hr;
    os_mutex_unlock(&g_mock.mu);
    return hr;
}

static int32_t mock_client_set_event_handle(void *client, void *audio_event) {
    (void)client;
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    g_mock.audio_event = audio_event;
    int32_t hr = g_mock.set_event_hr;
    os_cond_broadcast(&g_mock.cv);
    os_mutex_unlock(&g_mock.mu);
    return hr;
}

static int32_t mock_client_get_buffer_size(void *client, uint32_t *out_frames) {
    (void)client;
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    *out_frames = g_mock.buffer_frames;
    int32_t hr = g_mock.get_buf_size_hr;
    os_mutex_unlock(&g_mock.mu);
    return hr;
}

static int32_t mock_client_get_current_padding(void *client, uint32_t *out_frames) {
    (void)client;
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    *out_frames = g_mock.padding_frames;
    int32_t hr = g_mock.padding_hr;
    os_mutex_unlock(&g_mock.mu);
    return hr;
}

static int32_t mock_client_get_service(void *client, uint32_t dir, void **out_svc) {
    (void)client;
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    int32_t hr = g_mock.get_service_hr;
    if (BLOOD_HR_SUCCEEDED(hr)) {
        uint32_t kind = (dir == BLOOD_AUDIO_DIR_OUTPUT)
            ? (uint32_t)BLOOD_WASAPI_OBJ_RENDER
            : (uint32_t)BLOOD_WASAPI_OBJ_CAPTURE;
        *out_svc = mock_alloc_obj(kind);
    } else {
        *out_svc = NULL;
    }
    os_mutex_unlock(&g_mock.mu);
    return hr;
}

static int32_t mock_client_start(void *client) {
    (void)client;
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    g_mock.start_calls++;
    int32_t hr = g_mock.start_hr;
    os_cond_broadcast(&g_mock.cv);
    os_mutex_unlock(&g_mock.mu);
    return hr;
}

static int32_t mock_client_stop(void *client) {
    (void)client;
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    g_mock.stop_calls++;
    int32_t hr = g_mock.stop_hr;
    os_cond_broadcast(&g_mock.cv);
    os_mutex_unlock(&g_mock.mu);
    return hr;
}

static int32_t mock_render_get_buffer(void *render, uint32_t frames, uint8_t **out_data) {
    (void)render;
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    if (g_mock.first_render_done && g_mock.block_render_get) {
        g_mock.in_render_get = true;
        os_cond_broadcast(&g_mock.cv);
        while (!g_mock.release_render_get) {
            (void)os_cond_wait_until_ms(&g_mock.cv, &g_mock.mu, BLOOD_AUDIO_TIMEOUT_INFINITE);
        }
        g_mock.in_render_get = false;
        g_mock.block_render_get = false;
    }
    int32_t hr = g_mock.first_render_done ? g_mock.render_get_hr : g_mock.prefill_get_buf_hr;
    size_t bps = (g_mock.mix_fmt.bits_per_sample == 16u) ? 2u : 4u;
    size_t need = (size_t)frames * (size_t)g_mock.mix_fmt.channels * bps;
    assert(need <= sizeof(g_mock.render_staging));
    if (BLOOD_HR_SUCCEEDED(hr) && !g_mock.render_null_data) {
        memset(g_mock.render_staging, 0xAA, need);
        *out_data = g_mock.render_staging;
    } else {
        *out_data = NULL;
    }
    os_mutex_unlock(&g_mock.mu);
    return hr;
}

static int32_t mock_render_release_buffer(void *render, uint32_t frames, uint32_t flags) {
    (void)render;
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    bool is_prefill = !g_mock.first_render_done;
    g_mock.first_render_done = true;
    int32_t hr = is_prefill ? g_mock.prefill_rel_buf_hr : g_mock.render_rel_hr;

    if (!is_prefill && g_mock.block_render_release) {
        g_mock.in_render_release = true;
        os_cond_broadcast(&g_mock.cv);
        while (!g_mock.release_render_gate) {
            (void)os_cond_wait_until_ms(&g_mock.cv, &g_mock.mu, BLOOD_AUDIO_TIMEOUT_INFINITE);
        }
        g_mock.in_render_release = false;
    }

    if (!is_prefill && BLOOD_HR_SUCCEEDED(hr)) {
        g_mock.render_rel_calls++;
        if (frames == 0u) {
            g_mock.render_rel_zero_calls++;
        } else if ((flags & BLOOD_AUDCLNT_BUFFERFLAGS_SILENT) != 0u) {
            g_mock.render_rel_silent_calls++;
        } else {
            g_mock.render_rel_nonzero_calls++;
            size_t bps = (g_mock.mix_fmt.bits_per_sample == 16u) ? 2u : 4u;
            size_t nbytes = (size_t)frames * (size_t)g_mock.mix_fmt.channels * bps;
            if (g_mock.rendered_bytes + nbytes <= sizeof(g_mock.rendered_log)) {
                memcpy(g_mock.rendered_log + g_mock.rendered_bytes, g_mock.render_staging, nbytes);
                g_mock.rendered_bytes += nbytes;
                g_mock.rendered_frames += frames;
            }
        }
    }
    os_cond_broadcast(&g_mock.cv);
    os_mutex_unlock(&g_mock.mu);
    return hr;
}

static int32_t mock_capture_get_next_packet_size(void *capture, uint32_t *out_frames) {
    (void)capture;
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    g_mock.next_pkt_calls++;
    if (g_mock.fail_next_pkt_after >= 0 && (int32_t)g_mock.next_pkt_calls > g_mock.fail_next_pkt_after) {
        *out_frames = 0u;
        int32_t fhr = g_mock.next_pkt_hr;
        os_cond_broadcast(&g_mock.cv);
        os_mutex_unlock(&g_mock.mu);
        return fhr;
    }
    int32_t hr = (g_mock.fail_next_pkt_after < 0) ? g_mock.next_pkt_hr : BLOOD_HR_FROM_U32(BLOOD_HR_S_OK);
    if (g_mock.cap_alternate_fail_empty) {
        uint32_t step = g_mock.cap_alt_step++;
        *out_frames = 0u;
        hr = ((step % 2u) == 0u) ? BLOOD_HR_FROM_U32(BLOOD_HR_E_FAIL) : BLOOD_HR_FROM_U32(BLOOD_HR_S_OK);
        os_cond_broadcast(&g_mock.cv);
        os_mutex_unlock(&g_mock.mu);
        return hr;
    }
    if (!BLOOD_HR_SUCCEEDED(hr)) {
        *out_frames = 0u;
    } else if (g_mock.pkt_count > 0u) {
        *out_frames = g_mock.pkts[g_mock.pkt_head].frames;
    } else if (g_mock.cap_infinite_packets_left > 0u) {
        *out_frames = 1u;
    } else if (g_mock.cap_always_report_nonzero) {
        *out_frames = 16u;
    } else {
        *out_frames = 0u;
        if (g_mock.cap_auto_resignal_empty && g_mock.next_pkt_calls < g_mock.cap_empty_resignal_limit) {
            void *ev = g_mock.audio_event;
            os_mutex_unlock(&g_mock.mu);
            blood_audio_win_test_signal_event(ev);
            return hr;
        }
    }
    os_cond_broadcast(&g_mock.cv);
    os_mutex_unlock(&g_mock.mu);
    return hr;
}

static int32_t mock_capture_get_buffer(
    void *capture, uint8_t **out_data, uint32_t *out_frames, uint32_t *out_flags
) {
    (void)capture;
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    g_mock.cap_get_calls++;
    int32_t hr = g_mock.cap_get_hr;
    if (!BLOOD_HR_SUCCEEDED(hr)) {
        *out_data = NULL;
        *out_frames = 0u;
        *out_flags = 0u;
        os_mutex_unlock(&g_mock.mu);
        return hr;
    }
    if (g_mock.pkt_count > 0u) {
        MockPacket *p = &g_mock.pkts[g_mock.pkt_head];
        if (p->buffer_empty) {
            *out_data = NULL;
            *out_frames = 0u;
            *out_flags = 0u;
            g_mock.pkt_head = (g_mock.pkt_head + 1u) % MOCK_MAX_PACKETS;
            g_mock.pkt_count--;
            os_mutex_unlock(&g_mock.mu);
            return BLOOD_HR_FROM_U32(BLOOD_HR_AUDCLNT_S_BUFFER_EMPTY);
        }
        *out_data = p->null_data ? NULL : p->data;
        *out_frames = p->frames;
        *out_flags = p->flags;
        os_mutex_unlock(&g_mock.mu);
        return BLOOD_HR_FROM_U32(BLOOD_HR_S_OK);
    }
    if (g_mock.cap_infinite_packets_left > 0u) {
        g_mock.cap_infinite_packets_left--;
        *out_data = NULL;
        *out_frames = 1u;
        *out_flags = BLOOD_AUDCLNT_BUFFERFLAGS_SILENT;
        os_mutex_unlock(&g_mock.mu);
        return BLOOD_HR_FROM_U32(BLOOD_HR_S_OK);
    }
    if (g_mock.cap_always_report_nonzero) {
        g_mock.cap_reported_zero_frame_get++;
        *out_data = NULL;
        *out_frames = 0u;
        *out_flags = 0u;
        os_mutex_unlock(&g_mock.mu);
        return BLOOD_HR_FROM_U32(BLOOD_HR_S_OK);
    }
    *out_data = NULL;
    *out_frames = 0u;
    *out_flags = 0u;
    os_mutex_unlock(&g_mock.mu);
    return BLOOD_HR_FROM_U32(BLOOD_HR_AUDCLNT_S_BUFFER_EMPTY);
}

static int32_t mock_capture_release_buffer(void *capture, uint32_t frames) {
    (void)capture;
    (void)frames;
    os_mutex_lock(&g_mock.mu);
    mock_note_thread();
    g_mock.cap_rel_calls++;
    if (g_mock.pkt_count > 0u) {
        g_mock.pkt_head = (g_mock.pkt_head + 1u) % MOCK_MAX_PACKETS;
        g_mock.pkt_count--;
    }
    int32_t hr = g_mock.cap_rel_hr;
    os_cond_broadcast(&g_mock.cv);
    os_mutex_unlock(&g_mock.mu);
    return hr;
}

static const BloodWasapiOps g_mock_ops = {
    .com_init = mock_com_init,
    .com_uninit = mock_com_uninit,
    .co_task_mem_free = mock_co_task_mem_free,
    .create_enumerator = mock_create_enumerator,
    .get_default_endpoint = mock_get_default_endpoint,
    .get_device = mock_get_device,
    .device_get_data_flow = mock_device_get_data_flow,
    .device_activate_client = mock_device_activate_client,
    .release = mock_release,
    .client_get_mix_format = mock_client_get_mix_format,
    .client_get_device_period = mock_client_get_device_period,
    .client_initialize = mock_client_initialize,
    .client_set_event_handle = mock_client_set_event_handle,
    .client_get_buffer_size = mock_client_get_buffer_size,
    .client_get_current_padding = mock_client_get_current_padding,
    .client_get_service = mock_client_get_service,
    .client_start = mock_client_start,
    .client_stop = mock_client_stop,
    .render_get_buffer = mock_render_get_buffer,
    .render_release_buffer = mock_render_release_buffer,
    .capture_get_next_packet_size = mock_capture_get_next_packet_size,
    .capture_get_buffer = mock_capture_get_buffer,
    .capture_release_buffer = mock_capture_release_buffer
};

static void mock_push_pkt(
    const void *data, size_t bytes, uint32_t frames, uint32_t flags, bool null_data, bool buf_empty
) {
    os_mutex_lock(&g_mock.mu);
    assert(g_mock.pkt_count < MOCK_MAX_PACKETS);
    uint32_t tail = (g_mock.pkt_head + g_mock.pkt_count) % MOCK_MAX_PACKETS;
    MockPacket *p = &g_mock.pkts[tail];
    memset(p, 0, sizeof(*p));
    assert(bytes <= sizeof(p->data));
    if (data != NULL && bytes > 0u) {
        memcpy(p->data, data, bytes);
    }
    p->frames = frames;
    p->flags = flags;
    p->null_data = null_data;
    p->buffer_empty = buf_empty;
    g_mock.pkt_count++;
    os_mutex_unlock(&g_mock.mu);
}

static void *mock_get_event(void) {
    os_mutex_lock(&g_mock.mu);
    void *ev = g_mock.audio_event;
    os_mutex_unlock(&g_mock.mu);
    return ev;
}

static void wait_for_cond_ms(bool (*pred)(void), uint32_t timeout_ms) {
    uint64_t deadline = blood_audio_deadline_ms((uint64_t)timeout_ms);
    os_mutex_lock(&g_mock.mu);
    while (!pred()) {
        OsWaitResult wr = os_cond_wait_until_ms(&g_mock.cv, &g_mock.mu, deadline);
        assert(wr != OS_WAIT_TIMEOUT && wr != OS_WAIT_ERROR);
    }
    os_mutex_unlock(&g_mock.mu);
}

/* =========================================================================
 * Unit tests
 * ========================================================================= */

static void test_hresult_mapping(void) {
    assert(blood_audio_win_test_map_hresult(0, true, false) == BLOOD_AUDIO_OK);
    assert(blood_audio_win_test_map_hresult(1, false, false) == BLOOD_AUDIO_OK);
    assert(blood_audio_win_test_map_hresult(BLOOD_HR_FROM_U32(0x08890001u), false, false) ==
           BLOOD_AUDIO_OK);

    assert(blood_audio_win_test_map_hresult(BLOOD_HR_FROM_U32(0x80070005u), true, false) ==
           BLOOD_AUDIO_ERR_PERMISSION);
    assert(blood_audio_win_test_map_hresult(BLOOD_HR_FROM_U32(0x80070490u), true, false) ==
           BLOOD_AUDIO_ERR_NO_DEVICE);
    assert(blood_audio_win_test_map_hresult(BLOOD_HR_FROM_U32(0x80070490u), false, true) ==
           BLOOD_AUDIO_ERR_NOT_FOUND);
    assert(blood_audio_win_test_map_hresult(BLOOD_HR_FROM_U32(0x80070057u), false, true) ==
           BLOOD_AUDIO_ERR_NOT_FOUND);
    assert(blood_audio_win_test_map_hresult(BLOOD_HR_FROM_U32(0x80070057u), false, false) ==
           BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_win_test_map_hresult(BLOOD_HR_FROM_U32(0x80004003u), false, false) ==
           BLOOD_AUDIO_ERR_INVALID);

    assert(blood_audio_win_test_map_hresult(BLOOD_HR_FROM_U32(0x88890003u), false, false) ==
           BLOOD_AUDIO_ERR_NOT_FOUND);
    assert(blood_audio_win_test_map_hresult(BLOOD_HR_FROM_U32(0x88890004u), false, false) ==
           BLOOD_AUDIO_ERR_DISCONNECTED);
    assert(blood_audio_win_test_map_hresult(BLOOD_HR_FROM_U32(0x8889000Fu), false, false) ==
           BLOOD_AUDIO_ERR_DISCONNECTED);
    assert(blood_audio_win_test_map_hresult(BLOOD_HR_FROM_U32(0x88890010u), false, false) ==
           BLOOD_AUDIO_ERR_DISCONNECTED);
    assert(blood_audio_win_test_map_hresult(BLOOD_HR_FROM_U32(0x88890026u), false, false) ==
           BLOOD_AUDIO_ERR_DISCONNECTED);

    assert(blood_audio_win_test_map_hresult(BLOOD_HR_FROM_U32(0x8889000Au), false, false) ==
           BLOOD_AUDIO_ERR_BUSY);
    assert(blood_audio_win_test_map_hresult(BLOOD_HR_FROM_U32(0x8889000Eu), false, false) ==
           BLOOD_AUDIO_ERR_BUSY);
    assert(blood_audio_win_test_map_hresult(BLOOD_HR_FROM_U32(0x88890012u), false, false) ==
           BLOOD_AUDIO_ERR_BUSY);

    assert(blood_audio_win_test_map_hresult(BLOOD_HR_FROM_U32(0x88890008u), false, false) ==
           BLOOD_AUDIO_ERR_FORMAT);
    assert(blood_audio_win_test_map_hresult(BLOOD_HR_FROM_U32(0x88890022u), false, false) ==
           BLOOD_AUDIO_ERR_FORMAT);

    assert(blood_audio_win_test_map_hresult(BLOOD_HR_FROM_U32(0x80040154u), false, false) ==
           BLOOD_AUDIO_ERR_UNSUPPORTED);
    assert(blood_audio_win_test_map_hresult(BLOOD_HR_FROM_U32(0x8007000Eu), false, false) ==
           BLOOD_AUDIO_ERR_BACKEND);
    assert(blood_audio_win_test_map_hresult(BLOOD_HR_FROM_U32(0x80004005u), false, false) ==
           BLOOD_AUDIO_ERR_BACKEND);
    assert(blood_audio_win_test_map_hresult(BLOOD_HR_FROM_U32(0x80010106u), false, false) ==
           BLOOD_AUDIO_ERR_BACKEND);
}

static void test_guids(void) {
    static const BloodAudioGuid expected[8] = {
        /* CLSID_MMDeviceEnumerator: BCDE0395-E52F-467C-8E3D-C4579291692E */
        { 0xBCDE0395u, 0xE52Fu, 0x467Cu, { 0x8Eu, 0x3Du, 0xC4u, 0x57u, 0x92u, 0x91u, 0x69u, 0x2Eu } },
        /* IID_IMMDeviceEnumerator: A95664D2-9614-4F35-A746-DE8DB63617E6 */
        { 0xA95664D2u, 0x9614u, 0x4F35u, { 0xA7u, 0x46u, 0xDEu, 0x8Du, 0xB6u, 0x36u, 0x17u, 0xE6u } },
        /* IID_IMMEndpoint: 1BE09788-6894-4089-8586-9A2A6C265AC5 */
        { 0x1BE09788u, 0x6894u, 0x4089u, { 0x85u, 0x86u, 0x9Au, 0x2Au, 0x6Cu, 0x26u, 0x5Au, 0xC5u } },
        /* IID_IAudioClient: 1CB9AD4C-DBFA-4C32-B178-C2F568A703B2 */
        { 0x1CB9AD4Cu, 0xDBFAu, 0x4C32u, { 0xB1u, 0x78u, 0xC2u, 0xF5u, 0x68u, 0xA7u, 0x03u, 0xB2u } },
        /* IID_IAudioRenderClient: F294ACFC-3146-4483-A7BF-ADDCA7C260E2 */
        { 0xF294ACFCu, 0x3146u, 0x4483u, { 0xA7u, 0xBFu, 0xADu, 0xDCu, 0xA7u, 0xC2u, 0x60u, 0xE2u } },
        /* IID_IAudioCaptureClient: C8ADBD64-E71E-48A0-A4DE-185C395CD317 */
        { 0xC8ADBD64u, 0xE71Eu, 0x48A0u, { 0xA4u, 0xDEu, 0x18u, 0x5Cu, 0x39u, 0x5Cu, 0xD3u, 0x17u } },
        /* KSDATAFORMAT_SUBTYPE_PCM: 00000001-0000-0010-8000-00AA00389B71 */
        { 0x00000001u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u } },
        /* KSDATAFORMAT_SUBTYPE_IEEE_FLOAT: 00000003-0000-0010-8000-00AA00389B71 */
        { 0x00000003u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u } }
    };
    for (uint32_t i = 0u; i < 8u; i++) {
        BloodAudioGuid g;
        assert(blood_audio_win_test_get_guid(i, &g));
        assert(g.data1 == expected[i].data1);
        assert(g.data2 == expected[i].data2);
        assert(g.data3 == expected[i].data3);
        assert(memcmp(g.data4, expected[i].data4, 8u) == 0);
    }
    BloodAudioGuid dummy;
    assert(!blood_audio_win_test_get_guid(8u, &dummy));
    assert(!blood_audio_win_test_get_guid(0u, NULL));
}

static void test_mix_format_parsing(void) {
    BloodWasapiMixFormat mf;
    BloodWasapiParsedFormat out;

    /* IEEE float32 */
    memset(&mf, 0, sizeof(mf));
    mf.format_tag = BLOOD_WAVE_FORMAT_IEEE_FLOAT;
    mf.channels = 2u;
    mf.sample_rate = 48000u;
    mf.bits_per_sample = 32u;
    mf.block_align = 8u;
    assert(blood_audio_win_test_parse_mix_format(&mf, &out));
    assert(out.sample_rate == 48000u && out.channels == 2u && !out.is_s16);

    /* float64 rejected */
    mf.bits_per_sample = 64u;
    mf.block_align = 16u;
    assert(!blood_audio_win_test_parse_mix_format(&mf, &out));

    /* PCM16 */
    memset(&mf, 0, sizeof(mf));
    mf.format_tag = BLOOD_WAVE_FORMAT_PCM;
    mf.channels = 1u;
    mf.sample_rate = 44100u;
    mf.bits_per_sample = 16u;
    mf.block_align = 2u;
    assert(blood_audio_win_test_parse_mix_format(&mf, &out));
    assert(out.sample_rate == 44100u && out.channels == 1u && out.is_s16);

    /* PCM24 rejected */
    mf.bits_per_sample = 24u;
    mf.block_align = 3u;
    assert(!blood_audio_win_test_parse_mix_format(&mf, &out));

    /* EXTENSIBLE float32 with valid_bits == 32 and valid_bits == 0 */
    memset(&mf, 0, sizeof(mf));
    mf.format_tag = BLOOD_WAVE_FORMAT_EXTENSIBLE;
    mf.channels = 6u;
    mf.sample_rate = 96000u;
    mf.bits_per_sample = 32u;
    mf.block_align = 24u;
    mf.cb_size = 22u;
    mf.valid_bits_per_sample = 32u;
    mf.subformat = BLOOD_GUID_SUBTYPE_IEEE_FLOAT;
    assert(blood_audio_win_test_parse_mix_format(&mf, &out));
    assert(out.sample_rate == 96000u && out.channels == 6u && !out.is_s16);

    mf.valid_bits_per_sample = 0u;
    assert(blood_audio_win_test_parse_mix_format(&mf, &out));

    /* EXTENSIBLE valid_bits mismatch rejected */
    mf.valid_bits_per_sample = 24u;
    assert(!blood_audio_win_test_parse_mix_format(&mf, &out));

    /* EXTENSIBLE cbSize < 22 rejected */
    mf.valid_bits_per_sample = 32u;
    mf.cb_size = 21u;
    assert(!blood_audio_win_test_parse_mix_format(&mf, &out));

    /* EXTENSIBLE PCM16 */
    mf.cb_size = 22u;
    mf.bits_per_sample = 16u;
    mf.valid_bits_per_sample = 16u;
    mf.block_align = 12u;
    mf.subformat = BLOOD_GUID_SUBTYPE_PCM;
    assert(blood_audio_win_test_parse_mix_format(&mf, &out));
    assert(out.is_s16);

    /* Wrong SubFormat rejected */
    mf.subformat = BLOOD_GUID_IID_IAUDIO_CLIENT;
    assert(!blood_audio_win_test_parse_mix_format(&mf, &out));

    /* Wrong block_align rejected */
    mf.subformat = BLOOD_GUID_SUBTYPE_PCM;
    mf.block_align = 10u;
    assert(!blood_audio_win_test_parse_mix_format(&mf, &out));

    /* Out-of-range sample rate / channels rejected */
    mf.block_align = 12u;
    mf.sample_rate = 0u;
    assert(!blood_audio_win_test_parse_mix_format(&mf, &out));
    mf.sample_rate = BLOOD_AUDIO_MAX_RATE + 1u;
    assert(!blood_audio_win_test_parse_mix_format(&mf, &out));
    mf.sample_rate = 48000u;
    mf.channels = 0u;
    assert(!blood_audio_win_test_parse_mix_format(&mf, &out));
    mf.channels = BLOOD_AUDIO_MAX_CHANNELS + 1u;
    mf.block_align = (uint16_t)(mf.channels * 2u);
    assert(!blood_audio_win_test_parse_mix_format(&mf, &out));

    /* Unknown format tag rejected */
    mf.channels = 2u;
    mf.block_align = 4u;
    mf.format_tag = 0x0002u;
    assert(!blood_audio_win_test_parse_mix_format(&mf, &out));
}

static void test_s16_roundtrip(void) {
    for (int32_t i = -32768; i <= 32767; i++) {
        int16_t s = (int16_t)i;
        float f = blood_audio_win_test_s16_to_f32(s);
        int16_t back = blood_audio_win_test_f32_to_s16(f);
        assert(back == s);
    }
    assert(blood_audio_win_test_f32_to_s16(1.0f) == 32767);
    assert(blood_audio_win_test_f32_to_s16(2.5f) == 32767);
    assert(blood_audio_win_test_f32_to_s16(-1.0f) == -32768);
    assert(blood_audio_win_test_f32_to_s16(-2.5f) == -32768);
    assert(blood_audio_win_test_f32_to_s16(0.0f) == 0);
    assert(blood_audio_win_test_f32_to_s16(-0.0f) == 0);
    assert(blood_audio_win_test_f32_to_s16(NAN) == 0);
    assert(blood_audio_win_test_f32_to_s16(INFINITY) == 0);
    assert(blood_audio_win_test_f32_to_s16(-INFINITY) == 0);
}

static void test_wait_chunk_clamp(void) {
    bool full = false;
    assert(blood_audio_win_test_clamp_wait_ms(0u, &full) == 0u && full);
    assert(blood_audio_win_test_clamp_wait_ms(1234u, &full) == 1234u && full);
    assert(blood_audio_win_test_clamp_wait_ms(0x7FFFFFFEu, &full) == 0x7FFFFFFEu && full);
    /* Must NOT return 0xFFFFFFFF (Win32 INFINITE) for finite UINT32_MAX! */
    assert(blood_audio_win_test_clamp_wait_ms(0x7FFFFFFFu, &full) == 0x7FFFFFFEu && !full);
    assert(blood_audio_win_test_clamp_wait_ms(0xFFFFFFFFu, &full) == 0x7FFFFFFEu && !full);
    assert(blood_audio_win_test_clamp_wait_ms(UINT64_MAX - 1u, &full) == 0x7FFFFFFEu && !full);
    assert(blood_audio_win_test_clamp_wait_ms(BLOOD_AUDIO_TIMEOUT_INFINITE, &full) == UINT32_MAX &&
           full);
}

static void test_validation_and_null_ops(void) {
    OpenInfo info;
    RawStats stats;
    uint64_t frames = 99u;
    float buf[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

    /* NULL ops fails closed with UNSUPPORTED */
    blood_audio_win_test_set_ops(NULL);
    uint8_t def_dev[1] = { 0u };
    assert(blood_audio_open(0u, 0u, 0u, 100u, 500u, def_dev, 1u, &info) ==
           BLOOD_AUDIO_ERR_UNSUPPORTED);

    /* Partial ops (missing one fn ptr) fails closed */
    BloodWasapiOps partial = g_mock_ops;
    partial.client_start = NULL;
    blood_audio_win_test_set_ops(&partial);
    assert(blood_audio_open(0u, 0u, 0u, 100u, 500u, def_dev, 1u, &info) ==
           BLOOD_AUDIO_ERR_UNSUPPORTED);

    blood_audio_win_test_set_ops(&g_mock_ops);
    mock_reset();

    assert(blood_audio_open(0u, 0u, 0u, 100u, 500u, def_dev, 1u, NULL) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_open(2u, 0u, 0u, 100u, 500u, def_dev, 1u, &info) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_open(0u, BLOOD_AUDIO_MAX_RATE + 1u, 0u, 100u, 500u, def_dev, 1u, &info) ==
           BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_open(0u, 0u, BLOOD_AUDIO_MAX_CHANNELS + 1u, 100u, 500u, def_dev, 1u, &info) ==
           BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_open(0u, 0u, 0u, BLOOD_AUDIO_MAX_BUFFER_MS + 1u, 500u, def_dev, 1u, &info) ==
           BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_open(0u, 0u, 0u, 100u, BLOOD_AUDIO_MAX_OPEN_MS + 1u, def_dev, 1u, &info) ==
           BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_open(0u, 0u, 0u, 100u, 500u, NULL, 1u, &info) == BLOOD_AUDIO_ERR_INVALID);

    /* Embedded NUL */
    const uint8_t nul_id[4] = { 'a', '\0', 'b', 'c' };
    assert(blood_audio_open(0u, 0u, 0u, 100u, 500u, nul_id, 4u, &info) == BLOOD_AUDIO_ERR_INVALID);

    /* Oversized ID */
    uint8_t big_id[BLOOD_AUDIO_MAX_DEVICE_ID + 1u];
    memset(big_id, 'x', sizeof(big_id));
    assert(blood_audio_open(0u, 0u, 0u, 100u, 500u, big_id, sizeof(big_id), &info) ==
           BLOOD_AUDIO_ERR_INVALID);

    /* Invalid UTF-8: stray continuation, overlong, surrogate, > U+10FFFF, truncated */
    const uint8_t bad1[1] = { 0x80u };
    const uint8_t bad2[2] = { 0xC0u, 0xAFu };
    const uint8_t bad3[3] = { 0xEDu, 0xA0u, 0x80u };
    const uint8_t bad4[4] = { 0xF4u, 0x90u, 0x80u, 0x80u };
    const uint8_t bad5[2] = { 0xE2u, 0x82u };
    assert(blood_audio_open(0u, 0u, 0u, 100u, 500u, bad1, 1u, &info) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_open(0u, 0u, 0u, 100u, 500u, bad2, 2u, &info) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_open(0u, 0u, 0u, 100u, 500u, bad3, 3u, &info) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_open(0u, 0u, 0u, 100u, 500u, bad4, 4u, &info) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_open(0u, 0u, 0u, 100u, 500u, bad5, 2u, &info) == BLOOD_AUDIO_ERR_INVALID);
    /* Zero COM calls on invalid inputs */
    assert(g_mock.com_init_calls == 0);

    /* Stale / invalid handles */
    assert(blood_audio_write(0u, buf, 2u, 0u, &frames) == BLOOD_AUDIO_ERR_CLOSED);
    assert(blood_audio_write(0u, buf, 2u, 0u, NULL) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_write(0u, NULL, 2u, 0u, &frames) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_read(0u, buf, 2u, 0u, &frames) == BLOOD_AUDIO_ERR_CLOSED);
    assert(blood_audio_read(0u, buf, 2u, 0u, NULL) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_read(0u, NULL, 2u, 0u, &frames) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_drain(0u, 0u) == BLOOD_AUDIO_ERR_CLOSED);
    assert(blood_audio_set_paused(0u, 1u) == BLOOD_AUDIO_ERR_CLOSED);
    assert(blood_audio_set_paused(0u, 2u) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_set_paused(0u, UINT32_MAX) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_stats(0u, &stats) == BLOOD_AUDIO_ERR_CLOSED);
    assert(blood_audio_stats(0u, NULL) == BLOOD_AUDIO_ERR_INVALID);
    blood_audio_close(0u);
    blood_audio_close(0x0000000500000001u);

    mock_assert_clean();
}

static void test_com_init_balance_and_error_paths(void) {
    blood_audio_win_test_set_ops(&g_mock_ops);
    OpenInfo info;
    uint8_t def_dev[1] = { 0u };

    /* S_OK -> com_uninit called once */
    mock_reset();
    assert(blood_audio_open(0u, 0u, 0u, 100u, 500u, def_dev, 1u, &info) == BLOOD_AUDIO_OK);
    blood_audio_close(info.handle);
    assert(g_mock.com_init_calls == 1 && g_mock.com_uninit_calls == 1);
    assert(g_mock.stop_calls == 1);
    mock_assert_clean();

    /* S_FALSE -> com_uninit called once */
    mock_reset();
    g_mock.com_init_hr = BLOOD_HR_FROM_U32(BLOOD_HR_S_FALSE);
    assert(blood_audio_open(0u, 0u, 0u, 100u, 500u, def_dev, 1u, &info) == BLOOD_AUDIO_OK);
    blood_audio_close(info.handle);
    assert(g_mock.com_init_calls == 1 && g_mock.com_uninit_calls == 1);
    mock_assert_clean();

    /* RPC_E_CHANGED_MODE -> fails BACKEND, com_uninit NOT called */
    mock_reset();
    g_mock.com_init_hr = BLOOD_HR_FROM_U32(BLOOD_HR_RPC_E_CHANGED_MODE);
    assert(blood_audio_open(0u, 0u, 0u, 100u, 500u, def_dev, 1u, &info) ==
           BLOOD_AUDIO_ERR_BACKEND);
    assert((uint32_t)info.os_error == BLOOD_HR_RPC_E_CHANGED_MODE);
    assert(g_mock.com_init_calls == 1 && g_mock.com_uninit_calls == 0);
    mock_assert_clean();

    /* Failure at every single open stage leaks 0 COM objects and 0 mix_fmt allocations */
    for (int stage = 0; stage < 13; stage++) {
        mock_reset();
        const uint8_t *id = def_dev;
        size_t id_len = 1u;
        const char *uid = "{0.0.0.00000000}.{11111111}";
        int32_t expect = BLOOD_AUDIO_ERR_BACKEND;
        switch (stage) {
            case 0: g_mock.create_enum_hr = BLOOD_HR_FROM_U32(BLOOD_HR_REGDB_E_CLASSNOTREG); expect = BLOOD_AUDIO_ERR_UNSUPPORTED; break;
            case 1: g_mock.get_default_hr = BLOOD_HR_FROM_U32(BLOOD_HR_E_NOT_FOUND); expect = BLOOD_AUDIO_ERR_NO_DEVICE; break;
            case 2: id = (const uint8_t *)uid; id_len = strlen(uid); g_mock.get_device_hr = BLOOD_HR_FROM_U32(BLOOD_HR_E_NOT_FOUND); expect = BLOOD_AUDIO_ERR_NOT_FOUND; break;
            case 3: id = (const uint8_t *)uid; id_len = strlen(uid); g_mock.get_device_hr = BLOOD_HR_FROM_U32(BLOOD_HR_E_INVALIDARG); expect = BLOOD_AUDIO_ERR_NOT_FOUND; break;
            case 4: id = (const uint8_t *)uid; id_len = strlen(uid); g_mock.device_flow = BLOOD_WASAPI_FLOW_CAPTURE; expect = BLOOD_AUDIO_ERR_NOT_FOUND; break;
            case 5: g_mock.activate_hr = BLOOD_HR_FROM_U32(BLOOD_HR_E_ACCESSDENIED); expect = BLOOD_AUDIO_ERR_PERMISSION; break;
            case 6: g_mock.get_mix_hr = BLOOD_HR_FROM_U32(BLOOD_HR_AUDCLNT_E_DEVICE_INVALIDATED); expect = BLOOD_AUDIO_ERR_DISCONNECTED; break;
            case 7: g_mock.mix_fmt.bits_per_sample = 24u; g_mock.mix_fmt.block_align = 6u; expect = BLOOD_AUDIO_ERR_FORMAT; break;
            case 8: g_mock.get_period_hr = BLOOD_HR_FROM_U32(BLOOD_HR_AUDCLNT_E_SERVICE_NOT_RUNNING); expect = BLOOD_AUDIO_ERR_DISCONNECTED; break;
            case 9: g_mock.initialize_hr = BLOOD_HR_FROM_U32(BLOOD_HR_AUDCLNT_E_DEVICE_IN_USE); expect = BLOOD_AUDIO_ERR_BUSY; break;
            case 10: g_mock.buffer_frames = 0u; expect = BLOOD_AUDIO_ERR_FORMAT; break;
            case 11: g_mock.set_event_hr = BLOOD_HR_FROM_U32(BLOOD_HR_E_FAIL); expect = BLOOD_AUDIO_ERR_BACKEND; break;
            case 12: g_mock.start_hr = BLOOD_HR_FROM_U32(BLOOD_HR_AUDCLNT_E_RESOURCES_INVALIDATED); expect = BLOOD_AUDIO_ERR_DISCONNECTED; break;
            default: break;
        }
        int32_t rc = blood_audio_open(0u, 0u, 0u, 100u, 500u, id, id_len, &info);
        assert(rc == expect);
        assert(g_mock.com_uninit_calls == 1);
        mock_assert_clean();
    }

    /* eAll data flow accepted for both playback and capture, and valid multibyte UTF-8 UID */
    mock_reset();
    g_mock.device_flow = BLOOD_WASAPI_FLOW_ALL;
    g_mock.device_period_100ns = INT64_MAX; /* verifies clamping without uint64 overflow */
    const char *utf8_uid = "dev-\xC3\xA9-\xE2\x9C\x93-\xF0\x9F\x8E\xA7";
    assert(blood_audio_open(
        1u, 0u, 0u, 100u, 500u, (const uint8_t *)utf8_uid, strlen(utf8_uid), &info) ==
           BLOOD_AUDIO_OK);
    assert(strcmp(g_mock.last_device_id, utf8_uid) == 0);
    blood_audio_close(info.handle);
    mock_assert_clean();
}

static bool pred_rendered_nonzero(void) { return g_mock.render_rel_nonzero_calls >= 1u; }
static bool pred_render_calls_2(void) { return g_mock.render_rel_calls >= 2u; }
static bool pred_stopped_1(void) { return g_mock.stop_calls >= 1; }
static bool pred_started_2(void) { return g_mock.start_calls >= 2; }

static void test_playback_float_and_s16_and_pause(void) {
    blood_audio_win_test_set_ops(&g_mock_ops);
    mock_reset();
    g_mock.buffer_frames = 4u;
    g_mock.mix_fmt.channels = 2u;
    g_mock.mix_fmt.sample_rate = 48000u;

    OpenInfo info;
    uint8_t def_dev[1] = { 0u };
    assert(blood_audio_open(0u, 44100u, 1u, 10u, 500u, def_dev, 1u, &info) == BLOOD_AUDIO_OK);
    /* Reports actual mix_fmt rate/channels (not requested) and power-of-two capacity */
    assert(info.sample_rate == 48000u && info.channels == 2u);
    assert(info.capacity_frames > 0u && (info.capacity_frames & (info.capacity_frames - 1u)) == 0u);

    /* Unaligned write and wrong direction read rejected */
    float samples[8] = { 0.25f, -0.25f, NAN, INFINITY, -0.5f, 0.5f, 0.75f, -0.75f };
    uint64_t wrote = 0u;
    assert(blood_audio_write(info.handle, samples, 3u, 0u, &wrote) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_read(info.handle, samples, 2u, 0u, &wrote) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_write(info.handle, samples, 8u, 100u, &wrote) == BLOOD_AUDIO_OK);
    assert(wrote == 4u);

    /* Trigger playback wake -> consumes 4 frames with NaN/Inf sanitized to 0.0f */
    blood_audio_win_test_signal_event(mock_get_event());
    wait_for_cond_ms(pred_rendered_nonzero, 2000u);
    assert(blood_audio_drain(info.handle, 2000u) == BLOOD_AUDIO_OK);

    os_mutex_lock(&g_mock.mu);
    assert(g_mock.rendered_frames == 4u);
    float out_f[8];
    memcpy(out_f, g_mock.rendered_log, sizeof(out_f));
    os_mutex_unlock(&g_mock.mu);
    assert(out_f[0] == 0.25f && out_f[1] == -0.25f);
    assert(out_f[2] == 0.0f && out_f[3] == 0.0f);
    assert(out_f[4] == -0.5f && out_f[5] == 0.5f);
    assert(out_f[6] == 0.75f && out_f[7] == -0.75f);

    /* Next wake with empty ring -> emits SILENT flag and increments xruns/dropped */
    blood_audio_win_test_signal_event(mock_get_event());
    wait_for_cond_ms(pred_render_calls_2, 2000u);
    RawStats st;
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.state == BLOOD_AUDIO_STATE_RUNNING);
    assert(st.paused == 0u);
    assert(st.xruns >= 1u && st.dropped_frames >= 4u);

    /* Pause -> worker calls client_stop; drain fails INVALID while paused */
    assert(blood_audio_set_paused(info.handle, 1u) == BLOOD_AUDIO_OK);
    wait_for_cond_ms(pred_stopped_1, 2000u);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.paused == BLOOD_AUDIO_STATS_FLAG_PAUSED);
    assert(blood_audio_drain(info.handle, 100u) == BLOOD_AUDIO_ERR_INVALID);

    /* Resume -> worker calls client_start again */
    assert(blood_audio_set_paused(info.handle, 0u) == BLOOD_AUDIO_OK);
    wait_for_cond_ms(pred_started_2, 2000u);
    assert(blood_audio_set_paused(info.handle, 0u) == BLOOD_AUDIO_OK); /* redundant unpause */
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.paused == 0u);

    /* Double close is idempotent */
    blood_audio_close(info.handle);
    blood_audio_close(info.handle);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_ERR_CLOSED);
    mock_assert_clean();

    /* S16 EXTENSIBLE playback round-trip */
    mock_reset();
    g_mock.buffer_frames = 2u;
    g_mock.mix_fmt.format_tag = BLOOD_WAVE_FORMAT_EXTENSIBLE;
    g_mock.mix_fmt.channels = 2u;
    g_mock.mix_fmt.sample_rate = 48000u;
    g_mock.mix_fmt.bits_per_sample = 16u;
    g_mock.mix_fmt.block_align = 4u;
    g_mock.mix_fmt.cb_size = 22u;
    g_mock.mix_fmt.valid_bits_per_sample = 16u;
    g_mock.mix_fmt.subformat = BLOOD_GUID_SUBTYPE_PCM;
    assert(blood_audio_open(0u, 0u, 0u, 10u, 500u, def_dev, 1u, &info) == BLOOD_AUDIO_OK);
    float s16_in[4] = { 1.0f, -1.0f, 0.5f, -0.5f };
    assert(blood_audio_write(info.handle, s16_in, 4u, 100u, &wrote) == BLOOD_AUDIO_OK && wrote == 2u);
    blood_audio_win_test_signal_event(mock_get_event());
    wait_for_cond_ms(pred_rendered_nonzero, 2000u);
    assert(blood_audio_drain(info.handle, 2000u) == BLOOD_AUDIO_OK);
    int16_t s16_out[4];
    os_mutex_lock(&g_mock.mu);
    memcpy(s16_out, g_mock.rendered_log, sizeof(s16_out));
    os_mutex_unlock(&g_mock.mu);
    assert(s16_out[0] == 32767 && s16_out[1] == -32768 && s16_out[2] == 16384 && s16_out[3] == -16384);
    blood_audio_close(info.handle);
    mock_assert_clean();
}

static bool pred_next_pkt_1(void) { return g_mock.next_pkt_calls >= 1u; }
static bool pred_pkts_empty(void) { return g_mock.pkt_count == 0u; }
static bool pred_cap_rel_1(void) { return g_mock.cap_rel_calls >= 1u; }
static bool pred_cap_rel_4(void) { return g_mock.cap_rel_calls >= 4u; }

static void test_capture_610_stale_event_and_silence(void) {
    blood_audio_win_test_set_ops(&g_mock_ops);
    mock_reset();
    g_mock.mix_fmt.format_tag = BLOOD_WAVE_FORMAT_IEEE_FLOAT;
    g_mock.mix_fmt.channels = 2u;
    g_mock.mix_fmt.sample_rate = 48000u;
    g_mock.mix_fmt.bits_per_sample = 32u;
    g_mock.mix_fmt.block_align = 8u;

    OpenInfo info;
    uint8_t def_dev[1] = { 0u };
    assert(blood_audio_open(1u, 0u, 0u, 100u, 500u, def_dev, 1u, &info) == BLOOD_AUDIO_OK);

    /* RawStats.paused has INPUT flag (0x2), never PAUSED (0x1); set_paused rejected */
    RawStats st;
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.paused == BLOOD_AUDIO_STATS_FLAG_INPUT);
    assert(blood_audio_set_paused(info.handle, 1u) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_set_paused(info.handle, 0u) == BLOOD_AUDIO_ERR_INVALID);
    assert(blood_audio_drain(info.handle, 0u) == BLOOD_AUDIO_ERR_INVALID);

    /* Stale event: GetNextPacketSize == 0 -> re-waits cleanly with 0 error and 0 GetBuffer calls */
    blood_audio_win_test_signal_event(mock_get_event());
    wait_for_cond_ms(pred_next_pkt_1, 2000u);
    os_mutex_lock(&g_mock.mu);
    assert(g_mock.cap_get_calls == 0u);
    os_mutex_unlock(&g_mock.mu);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.state == BLOOD_AUDIO_STATE_RUNNING && st.xruns == 0u);

    /* Initial silence with data == NULL (must NOT deref NULL or disconnect) */
    mock_push_pkt(NULL, 0u, 3u, BLOOD_AUDCLNT_BUFFERFLAGS_SILENT, true, false);
    blood_audio_win_test_signal_event(mock_get_event());
    wait_for_cond_ms(pred_cap_rel_1, 2000u);

    float rbuf[12];
    for (size_t i = 0u; i < 12u; i++) {
        rbuf[i] = 99.0f;
    }
    uint64_t got = 0u;
    assert(blood_audio_read(info.handle, rbuf, 6u, 500u, &got) == BLOOD_AUDIO_OK && got == 3u);
    for (size_t i = 0u; i < 6u; i++) {
        assert(rbuf[i] == 0.0f);
    }

    /* 3 queued packets drained in ONE wake (including DATA_DISCONTINUITY on packet 2) */
    float p1[2] = { 0.1f, 0.2f };
    float p2[2] = { 0.3f, 0.4f };
    float p3[2] = { 0.5f, 0.6f };
    mock_push_pkt(p1, sizeof(p1), 1u, 0u, false, false);
    mock_push_pkt(p2, sizeof(p2), 1u, BLOOD_AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY, false, false);
    mock_push_pkt(p3, sizeof(p3), 1u, 0u, false, false);
    blood_audio_win_test_signal_event(mock_get_event());
    wait_for_cond_ms(pred_cap_rel_4, 2000u);

    assert(blood_audio_read(info.handle, rbuf, 6u, 500u, &got) == BLOOD_AUDIO_OK && got == 3u);
    assert(rbuf[0] == 0.1f && rbuf[1] == 0.2f && rbuf[2] == 0.3f && rbuf[3] == 0.4f &&
           rbuf[4] == 0.5f && rbuf[5] == 0.6f);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.state == BLOOD_AUDIO_STATE_RUNNING && st.xruns == 1u && st.dropped_frames == 0u);

    /* AUDCLNT_S_BUFFER_EMPTY must NOT call ReleaseBuffer or disconnect */
    os_mutex_lock(&g_mock.mu);
    uint32_t rel_before = g_mock.cap_rel_calls;
    os_mutex_unlock(&g_mock.mu);
    mock_push_pkt(NULL, 0u, 2u, 0u, true, true);
    blood_audio_win_test_signal_event(mock_get_event());
    wait_for_cond_ms(pred_pkts_empty, 2000u);
    test_sleep_ms(10u);
    os_mutex_lock(&g_mock.mu);
    assert(g_mock.cap_rel_calls == rel_before);
    os_mutex_unlock(&g_mock.mu);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.state == BLOOD_AUDIO_STATE_RUNNING);

    /* Overrun drops newest and increments xruns/dropped */
    blood_audio_close(info.handle);
    mock_assert_clean();

    /* Capture S16 + overflow test + 0-frame GetBuffer guard */
    mock_reset();
    g_mock.mix_fmt.format_tag = BLOOD_WAVE_FORMAT_PCM;
    g_mock.mix_fmt.channels = 1u;
    g_mock.mix_fmt.sample_rate = 1000u; /* 1 ms -> 1 frame -> ring cap 1? buffer_ms=1 -> cap 1 */
    g_mock.mix_fmt.bits_per_sample = 16u;
    g_mock.mix_fmt.block_align = 2u;
    assert(blood_audio_open(1u, 0u, 0u, 4u, 500u, def_dev, 1u, &info) == BLOOD_AUDIO_OK);
    assert(info.capacity_frames == 4u);
    int16_t six[6] = { 16384, -16384, 32767, -32768, 100, 200 };
    mock_push_pkt(six, sizeof(six), 6u, 0u, false, false);
    blood_audio_win_test_signal_event(mock_get_event());
    wait_for_cond_ms(pred_cap_rel_1, 2000u);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.buffered_frames == 4u && st.dropped_frames == 2u && st.xruns == 1u);
    float s_out[4];
    assert(blood_audio_read(info.handle, s_out, 4u, 500u, &got) == BLOOD_AUDIO_OK && got == 4u);
    assert(s_out[0] == 0.5f && s_out[1] == -0.5f && s_out[3] == -1.0f);
    blood_audio_close(info.handle);
    mock_assert_clean();
}

static bool pred_cap_zero_frame_seen(void) { return g_mock.cap_reported_zero_frame_get >= 1u; }
static bool pred_empty_resignals_done(void) { return g_mock.next_pkt_calls >= 20u; }
static bool pred_infinite_pkts_done(void) { return g_mock.cap_infinite_packets_left == 0u; }

static void test_capture_pacer_and_packet_cap(void) {
    blood_audio_win_test_set_ops(&g_mock_ops);
    mock_reset();
    g_mock.mix_fmt.channels = 1u;
    g_mock.mix_fmt.sample_rate = 48000u;
    g_mock.mix_fmt.block_align = 4u;
    g_mock.cap_infinite_packets_left = 80u; /* > BLOOD_AUDIO_MAX_PACKETS_PER_WAKE (64) */

    OpenInfo info;
    uint8_t def_dev[1] = { 0u };
    assert(blood_audio_open(1u, 0u, 0u, 100u, 500u, def_dev, 1u, &info) == BLOOD_AUDIO_OK);
    blood_audio_win_test_signal_event(mock_get_event());
    wait_for_cond_ms(pred_infinite_pkts_done, 3000u);
    blood_audio_close(info.handle);
    mock_assert_clean();

    /* Buggy driver: GetNextPacketSize > 0, GetBuffer returns S_OK with 0 frames */
    mock_reset();
    g_mock.cap_always_report_nonzero = true;
    assert(blood_audio_open(1u, 0u, 0u, 100u, 500u, def_dev, 1u, &info) == BLOOD_AUDIO_OK);
    blood_audio_win_test_signal_event(mock_get_event());
    wait_for_cond_ms(pred_cap_zero_frame_seen, 2000u);
    blood_audio_close(info.handle);
    mock_assert_clean();

    /* Rapid empty wakes trigger retry pacer without crashing or starving close */
    mock_reset();
    g_mock.cap_auto_resignal_empty = true;
    g_mock.cap_empty_resignal_limit = 20u;
    assert(blood_audio_open(1u, 0u, 0u, 100u, 500u, def_dev, 1u, &info) == BLOOD_AUDIO_OK);
    uint64_t t0 = blood_audio_now_ms();
    blood_audio_win_test_signal_event(mock_get_event());
    wait_for_cond_ms(pred_empty_resignals_done, 2000u);
    uint64_t elapsed = blood_audio_now_ms() - t0;
    assert(elapsed >= 5u); /* pacer slept ~10 ms after 16 rapid empty wakes */
    blood_audio_close(info.handle);
    mock_assert_clean();
}

static bool pred_com_uninit_1(void) { return g_mock.com_uninit_calls >= 1; }

static void test_disconnect_and_padding_overflow(void) {
    blood_audio_win_test_set_ops(&g_mock_ops);
    OpenInfo info;
    RawStats st;
    uint8_t def_dev[1] = { 0u };

    /* padding > buffer_frames -> DISCONNECTED, stats returns OK with DISCONNECTED */
    mock_reset();
    g_mock.buffer_frames = 100u;
    g_mock.padding_frames = 101u;
    assert(blood_audio_open(0u, 0u, 0u, 100u, 500u, def_dev, 1u, &info) == BLOOD_AUDIO_OK);
    blood_audio_win_test_signal_event(mock_get_event());
    wait_for_cond_ms(pred_com_uninit_1, 2000u);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.state == BLOOD_AUDIO_STATE_DISCONNECTED);
    assert(blood_audio_set_paused(info.handle, 1u) == BLOOD_AUDIO_ERR_DISCONNECTED);
    float f[2] = { 0.0f, 0.0f };
    uint64_t w = 0u;
    assert(blood_audio_write(info.handle, f, 2u, 0u, &w) == BLOOD_AUDIO_ERR_DISCONNECTED);
    assert(blood_audio_drain(info.handle, 0u) == BLOOD_AUDIO_ERR_DISCONNECTED);
    blood_audio_close(info.handle);
    mock_assert_clean();

    /* AUDCLNT_E_DEVICE_INVALIDATED on capture -> DISCONNECTED */
    const uint32_t disc_hrs[2] = {
        BLOOD_HR_AUDCLNT_E_DEVICE_INVALIDATED,
        BLOOD_HR_AUDCLNT_E_SERVICE_NOT_RUNNING
    };
    for (int i = 0; i < 2; i++) {
        mock_reset();
        g_mock.next_pkt_hr = BLOOD_HR_FROM_U32(disc_hrs[i]);
        assert(blood_audio_open(1u, 0u, 0u, 100u, 500u, def_dev, 1u, &info) == BLOOD_AUDIO_OK);
        blood_audio_win_test_signal_event(mock_get_event());
        wait_for_cond_ms(pred_com_uninit_1, 2000u);
        assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
        assert(st.state == BLOOD_AUDIO_STATE_DISCONNECTED);
        assert(st.paused == BLOOD_AUDIO_STATS_FLAG_INPUT);
        assert(blood_audio_read(info.handle, f, 2u, 0u, &w) == BLOOD_AUDIO_ERR_DISCONNECTED);
        blood_audio_close(info.handle);
        mock_assert_clean();
    }
}

static bool pred_in_render_release(void) { return g_mock.in_render_release; }

static void test_drain_inflight_sentinel(void) {
    blood_audio_win_test_set_ops(&g_mock_ops);
    mock_reset();
    g_mock.buffer_frames = 4u;
    g_mock.block_render_release = true;

    OpenInfo info;
    uint8_t def_dev[1] = { 0u };
    assert(blood_audio_open(0u, 0u, 0u, 10u, 500u, def_dev, 1u, &info) == BLOOD_AUDIO_OK);
    float samples[8] = { 0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f, 0.7f, 0.8f };
    uint64_t wrote = 0u;
    assert(blood_audio_write(info.handle, samples, 8u, 100u, &wrote) == BLOOD_AUDIO_OK && wrote == 4u);

    blood_audio_win_test_signal_event(mock_get_event());
    wait_for_cond_ms(pred_in_render_release, 2000u);

    /* Ring is now empty, yet ReleaseBuffer has NOT returned -> drain MUST NOT succeed yet! */
    RawStats st;
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.buffered_frames == 0u);
    assert(blood_audio_drain(info.handle, 0u) == BLOOD_AUDIO_ERR_TIMEOUT);

    /* Release gate -> drain completes immediately */
    os_mutex_lock(&g_mock.mu);
    g_mock.release_render_gate = true;
    os_cond_broadcast(&g_mock.cv);
    os_mutex_unlock(&g_mock.mu);
    assert(blood_audio_drain(info.handle, 2000u) == BLOOD_AUDIO_OK);

    blood_audio_close(info.handle);
    mock_assert_clean();
}

typedef struct CloseWaitArg {
    uint64_t handle;
    int32_t  rc;
    bool     is_write;
} CloseWaitArg;

static OS_THREAD_RET close_wait_worker(void *arg) {
    CloseWaitArg *a = (CloseWaitArg *)arg;
    float buf[8] = { 0.0f };
    uint64_t n = 0u;
    if (a->is_write) {
        a->rc = blood_audio_write(a->handle, buf, 8u, 5000u, &n);
    } else {
        a->rc = blood_audio_read(a->handle, buf, 8u, 5000u, &n);
    }
    OS_THREAD_RETURN_ZERO;
}

static void test_close_wakes_blocked_io(void) {
    blood_audio_win_test_set_ops(&g_mock_ops);
    mock_reset();
    g_mock.mix_fmt.sample_rate = 1000u;
    g_mock.mix_fmt.channels = 1u;
    g_mock.mix_fmt.block_align = 4u;

    /* Blocked read woken by close */
    OpenInfo info;
    uint8_t def_dev[1] = { 0u };
    assert(blood_audio_open(1u, 0u, 0u, 4u, 500u, def_dev, 1u, &info) == BLOOD_AUDIO_OK);
    CloseWaitArg ra = { info.handle, 0, false };
    OsThread rt;
    assert(os_thread_start(&rt, close_wait_worker, &ra));
    test_sleep_ms(30u);
    blood_audio_close(info.handle);
    assert(os_thread_join(&rt));
    assert(ra.rc == BLOOD_AUDIO_ERR_CLOSED);
    mock_assert_clean();

    /* Blocked write (full ring) woken by close */
    mock_reset();
    g_mock.mix_fmt.sample_rate = 1000u;
    g_mock.mix_fmt.channels = 1u;
    g_mock.mix_fmt.block_align = 4u;
    assert(blood_audio_open(0u, 0u, 0u, 4u, 500u, def_dev, 1u, &info) == BLOOD_AUDIO_OK);
    float fill[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    uint64_t w = 0u;
    assert(blood_audio_write(info.handle, fill, 4u, 0u, &w) == BLOOD_AUDIO_OK && w == 4u);
    CloseWaitArg wa = { info.handle, 0, true };
    OsThread wt;
    assert(os_thread_start(&wt, close_wait_worker, &wa));
    test_sleep_ms(30u);
    blood_audio_close(info.handle);
    assert(os_thread_join(&wt));
    assert(wa.rc == BLOOD_AUDIO_ERR_CLOSED);
    mock_assert_clean();
}

static bool pred_blocked_1(void) { return g_mock.blocked_open_count >= 1u; }
static bool pred_blocked_8(void) { return g_mock.blocked_open_count >= 8u; }
static bool pred_uninit_1(void) { return g_mock.com_uninit_calls >= 1; }
static bool pred_uninit_8(void) { return g_mock.com_uninit_calls >= 8; }

static void test_open_timeout_and_orphan_cap(void) {
    blood_audio_win_test_set_ops(&g_mock_ops);

    /* Single timed-out open -> TIMEOUT, orphan == 1, unblock -> clean COM release & uninit */
    mock_reset();
    g_mock.block_in_initialize = true;
    OpenInfo info;
    uint8_t def_dev[1] = { 0u };
    uint64_t t0 = blood_audio_now_ms();
    int32_t rc = blood_audio_open(0u, 0u, 0u, 100u, 40u, def_dev, 1u, &info);
    uint64_t elapsed = blood_audio_now_ms() - t0;
    assert(rc == BLOOD_AUDIO_ERR_TIMEOUT);
    assert(elapsed < 2000u);
    wait_for_cond_ms(pred_blocked_1, 2000u);
    assert(blood_audio_win_test_orphan_count() == 1u);
    assert(blood_audio_win_test_permit_count() == 1u);

    os_mutex_lock(&g_mock.mu);
    g_mock.release_blocked_opens = true;
    os_cond_broadcast(&g_mock.cv);
    os_mutex_unlock(&g_mock.mu);
    wait_for_cond_ms(pred_uninit_1, 2000u);
    for (int i = 0; i < 200 && blood_audio_win_test_permit_count() > 0u; i++) {
        test_sleep_ms(5u);
    }
    mock_assert_clean();

    /* 8 orphaned opens fill permit cap -> 9th returns BUSY immediately */
    mock_reset();
    g_mock.block_in_initialize = true;
    for (int i = 0; i < 8; i++) {
        assert(blood_audio_open(0u, 0u, 0u, 100u, 20u, def_dev, 1u, &info) ==
               BLOOD_AUDIO_ERR_TIMEOUT);
    }
    wait_for_cond_ms(pred_blocked_8, 2000u);
    assert(blood_audio_win_test_orphan_count() == 8u);
    assert(blood_audio_win_test_permit_count() == 8u);
    assert(blood_audio_open(0u, 0u, 0u, 100u, 500u, def_dev, 1u, &info) == BLOOD_AUDIO_ERR_BUSY);
    assert(g_mock.max_concurrent_blocked == 8u);

    os_mutex_lock(&g_mock.mu);
    g_mock.release_blocked_opens = true;
    os_cond_broadcast(&g_mock.cv);
    os_mutex_unlock(&g_mock.mu);
    wait_for_cond_ms(pred_uninit_8, 2000u);
    for (int i = 0; i < 400 && blood_audio_win_test_permit_count() > 0u; i++) {
        test_sleep_ms(5u);
    }
    mock_assert_clean();
}

typedef struct DrainArg {
    uint64_t handle;
    int32_t  rc;
} DrainArg;

static OS_THREAD_RET drain_worker(void *arg) {
    DrainArg *a = (DrainArg *)arg;
    a->rc = blood_audio_drain(a->handle, 5000u);
    OS_THREAD_RETURN_ZERO;
}

static bool pred_in_com_uninit(void) { return g_mock.in_com_uninit; }
static bool pred_in_render_get(void) { return g_mock.in_render_get; }
static bool pred_render_rel_zero_1(void) { return g_mock.render_rel_zero_calls >= 1u; }
static uint32_t g_alt_target = 0u;
static bool pred_cap_alt_target(void) { return g_mock.cap_alt_step >= g_alt_target; }

static void test_review_regressions(void) {
    OpenInfo info;
    RawStats st;
    uint8_t def_dev[1] = { 0u };

    /* 1. Ops struct copied by value (clobbering stack struct after set_ops is harmless) */
    {
        BloodWasapiOps stack_ops = g_mock_ops;
        blood_audio_win_test_set_ops(&stack_ops);
        memset(&stack_ops, 0, sizeof(stack_ops));
    }
    mock_reset();
    assert(blood_audio_open(0u, 0u, 0u, 100u, 500u, def_dev, 1u, &info) == BLOOD_AUDIO_OK);
    blood_audio_close(info.handle);
    mock_assert_clean();
    blood_audio_win_test_set_ops(&g_mock_ops);

    /* 2. Hung CoUninitialize on failed open is bounded by open_timeout_ms */
    mock_reset();
    g_mock.activate_hr = BLOOD_HR_FROM_U32(BLOOD_HR_E_ACCESSDENIED);
    g_mock.block_in_com_uninit = true;
    assert(blood_audio_open(0u, 0u, 0u, 100u, 40u, def_dev, 1u, &info) == BLOOD_AUDIO_ERR_TIMEOUT);
    wait_for_cond_ms(pred_in_com_uninit, 2000u);
    assert(blood_audio_win_test_orphan_count() == 1u);
    os_mutex_lock(&g_mock.mu);
    g_mock.release_com_uninit = true;
    os_cond_broadcast(&g_mock.cv);
    os_mutex_unlock(&g_mock.mu);
    wait_for_cond_ms(pred_com_uninit_1, 2000u);
    for (int i = 0; i < 200 && blood_audio_win_test_permit_count() > 0u; i++) {
        test_sleep_ms(5u);
    }
    mock_assert_clean();

    /* 3. Failed final ReleaseBuffer while draining returns DISCONNECTED (never OK) */
    mock_reset();
    g_mock.buffer_frames = 4u;
    g_mock.block_render_release = true;
    g_mock.render_rel_hr = BLOOD_HR_FROM_U32(BLOOD_HR_AUDCLNT_E_DEVICE_INVALIDATED);
    assert(blood_audio_open(0u, 0u, 0u, 10u, 500u, def_dev, 1u, &info) == BLOOD_AUDIO_OK);
    float samples[8] = { 0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f, 0.7f, 0.8f };
    uint64_t wrote = 0u;
    assert(blood_audio_write(info.handle, samples, 8u, 100u, &wrote) == BLOOD_AUDIO_OK && wrote == 4u);
    blood_audio_win_test_signal_event(mock_get_event());
    wait_for_cond_ms(pred_in_render_release, 2000u);
    DrainArg da = { info.handle, 0 };
    OsThread dt;
    assert(os_thread_start(&dt, drain_worker, &da));
    test_sleep_ms(20u);
    os_mutex_lock(&g_mock.mu);
    g_mock.release_render_gate = true;
    os_cond_broadcast(&g_mock.cv);
    os_mutex_unlock(&g_mock.mu);
    assert(os_thread_join(&dt));
    assert(da.rc == BLOOD_AUDIO_ERR_DISCONNECTED);
    blood_audio_close(info.handle);
    mock_assert_clean();

    /* 4. set_paused(1) during GetBuffer stops dequeue of frames written after pause */
    mock_reset();
    g_mock.buffer_frames = 4u;
    g_mock.block_render_get = true;
    assert(blood_audio_open(0u, 0u, 0u, 10u, 500u, def_dev, 1u, &info) == BLOOD_AUDIO_OK);
    blood_audio_win_test_signal_event(mock_get_event());
    wait_for_cond_ms(pred_in_render_get, 2000u);
    assert(blood_audio_set_paused(info.handle, 1u) == BLOOD_AUDIO_OK);
    assert(blood_audio_write(info.handle, samples, 8u, 100u, &wrote) == BLOOD_AUDIO_OK && wrote == 4u);
    os_mutex_lock(&g_mock.mu);
    g_mock.release_render_get = true;
    os_cond_broadcast(&g_mock.cv);
    os_mutex_unlock(&g_mock.mu);
    wait_for_cond_ms(pred_render_rel_zero_1, 2000u);
    wait_for_cond_ms(pred_stopped_1, 2000u);
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.buffered_frames == 4u && st.paused == BLOOD_AUDIO_STATS_FLAG_PAUSED);
    blood_audio_close(info.handle);
    mock_assert_clean();

    /* 5. Blocked drain woken by close returns CLOSED */
    mock_reset();
    g_mock.buffer_frames = 4u;
    assert(blood_audio_open(0u, 0u, 0u, 100u, 500u, def_dev, 1u, &info) == BLOOD_AUDIO_OK);
    assert(blood_audio_write(info.handle, samples, 8u, 100u, &wrote) == BLOOD_AUDIO_OK && wrote == 4u);
    DrainArg cda = { info.handle, 0 };
    OsThread cdt;
    assert(os_thread_start(&cdt, drain_worker, &cda));
    test_sleep_ms(20u);
    blood_audio_close(info.handle);
    assert(os_thread_join(&cdt));
    assert(cda.rc == BLOOD_AUDIO_ERR_CLOSED);
    mock_assert_clean();

    /* 6. Alternating transient E_FAIL and empty capture wakes reset consec_errors */
    mock_reset();
    g_mock.cap_alternate_fail_empty = true;
    assert(blood_audio_open(1u, 0u, 0u, 100u, 500u, def_dev, 1u, &info) == BLOOD_AUDIO_OK);
    for (uint32_t i = 0u; i < 20u; i++) {
        os_mutex_lock(&g_mock.mu);
        g_alt_target = i + 1u;
        os_mutex_unlock(&g_mock.mu);
        blood_audio_win_test_signal_event(mock_get_event());
        wait_for_cond_ms(pred_cap_alt_target, 2000u);
    }
    assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
    assert(st.state == BLOOD_AUDIO_STATE_RUNNING);
    blood_audio_close(info.handle);
    mock_assert_clean();

    /* 7. Oversized capture packet (num_frames > buffer_frames) disconnects (silent & non-silent) */
    for (int silent = 0; silent < 2; silent++) {
        mock_reset();
        g_mock.buffer_frames = 8u;
        assert(blood_audio_open(1u, 0u, 0u, 100u, 500u, def_dev, 1u, &info) == BLOOD_AUDIO_OK);
        mock_push_pkt(NULL, 0u, 9u, silent ? BLOOD_AUDCLNT_BUFFERFLAGS_SILENT : 0u, silent != 0, false);
        blood_audio_win_test_signal_event(mock_get_event());
        wait_for_cond_ms(pred_com_uninit_1, 2000u);
        assert(blood_audio_stats(info.handle, &st) == BLOOD_AUDIO_OK);
        assert(st.state == BLOOD_AUDIO_STATE_DISCONNECTED);
        blood_audio_close(info.handle);
        mock_assert_clean();
    }
}

int main(void) {
    test_hresult_mapping();
    test_guids();
    test_mix_format_parsing();
    test_s16_roundtrip();
    test_wait_chunk_clamp();
    test_validation_and_null_ops();
    test_com_init_balance_and_error_paths();
    test_playback_float_and_s16_and_pause();
    test_capture_610_stale_event_and_silence();
    test_capture_pacer_and_packet_cap();
    test_disconnect_and_padding_overflow();
    test_drain_inflight_sentinel();
    test_close_wakes_blocked_io();
    test_open_timeout_and_orphan_cap();
    test_review_regressions();
    printf("audio_win_test: all 15 test suites passed\n");
    return 0;
}
