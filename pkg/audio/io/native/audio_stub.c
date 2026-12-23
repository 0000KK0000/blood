/* Cross-platform stub implementation of `blood_audio_*` returning `BLOOD_AUDIO_ERR_UNSUPPORTED`.
 * Compiled on desktop OSes while native ALSA, CoreAudio, and WASAPI backends land in follow-up PRs. */
#include "audio_host_abi.h"

#include <stddef.h>
#include <string.h>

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
    (void)dir;
    (void)req_rate;
    (void)req_channels;
    (void)buffer_ms;
    (void)open_timeout_ms;
    (void)device_id_ptr;
    (void)device_id_len;
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    return BLOOD_AUDIO_ERR_UNSUPPORTED;
}

int32_t blood_audio_write(
    uint64_t handle,
    const float *samples_ptr,
    size_t samples_len,
    uint64_t timeout_ms,
    uint64_t *out_frames
) {
    (void)handle;
    (void)samples_ptr;
    (void)samples_len;
    (void)timeout_ms;
    if (out_frames != NULL) {
        *out_frames = 0u;
    }
    return BLOOD_AUDIO_ERR_UNSUPPORTED;
}

int32_t blood_audio_read(
    uint64_t handle,
    float *out_ptr,
    size_t out_len,
    uint64_t timeout_ms,
    uint64_t *out_frames
) {
    (void)handle;
    (void)out_ptr;
    (void)out_len;
    (void)timeout_ms;
    if (out_frames != NULL) {
        *out_frames = 0u;
    }
    return BLOOD_AUDIO_ERR_UNSUPPORTED;
}

int32_t blood_audio_drain(uint64_t handle, uint64_t timeout_ms) {
    (void)handle;
    (void)timeout_ms;
    return BLOOD_AUDIO_ERR_UNSUPPORTED;
}

int32_t blood_audio_set_paused(uint64_t handle, uint32_t paused) {
    (void)handle;
    (void)paused;
    return BLOOD_AUDIO_ERR_UNSUPPORTED;
}

int32_t blood_audio_stats(uint64_t handle, struct RawStats *out) {
    (void)handle;
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    return BLOOD_AUDIO_ERR_UNSUPPORTED;
}

void blood_audio_close(uint64_t handle) {
    (void)handle;
}
