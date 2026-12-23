/* Single C11 SSOT for the `audio.io.native` host ABI (`pkg/audio/io/native`).
 * Struct layouts (`OpenInfo`, `RawStats`) and all 7 `blood_audio_*` prototypes are derived
 * from `sys.blood` via `@derive(abi.C)` into `audio_host_abi_gen.h`. */
#ifndef BLOOD_AUDIO_HOST_ABI_H
#define BLOOD_AUDIO_HOST_ABI_H

#include "audio_host_abi_gen.h"

/* Status codes returned by `blood_audio_*` (matching `pkg/audio/io/native/live.blood`). */
#define BLOOD_AUDIO_OK               0
#define BLOOD_AUDIO_ERR_INVALID      (-1)
#define BLOOD_AUDIO_ERR_UNSUPPORTED  (-2)
#define BLOOD_AUDIO_ERR_NO_DEVICE    (-3)
#define BLOOD_AUDIO_ERR_NOT_FOUND    (-4)
#define BLOOD_AUDIO_ERR_PERMISSION   (-5)
#define BLOOD_AUDIO_ERR_BUSY         (-6)
#define BLOOD_AUDIO_ERR_TIMEOUT      (-7)
#define BLOOD_AUDIO_ERR_DISCONNECTED (-8)
#define BLOOD_AUDIO_ERR_CLOSED       (-9)
#define BLOOD_AUDIO_ERR_FORMAT       (-10)
#define BLOOD_AUDIO_ERR_BACKEND      (-11)

/* Stream direction values passed to `blood_audio_open`. */
#define BLOOD_AUDIO_DIR_OUTPUT 0u
#define BLOOD_AUDIO_DIR_INPUT  1u

/* Bitflags stored in `RawStats.paused` (preserves `0` / `1` for output paused state while
 * carrying stream direction so empty reads/writes can validate direction without crossing FFI
 * on an empty sample slice). Input streams must NOT set `PAUSED`. Higher bits must be `0`. */
#define BLOOD_AUDIO_STATS_FLAG_PAUSED 0x1u
#define BLOOD_AUDIO_STATS_FLAG_INPUT  0x2u
#define BLOOD_AUDIO_STATS_FLAGS_MASK  (BLOOD_AUDIO_STATS_FLAG_PAUSED | BLOOD_AUDIO_STATS_FLAG_INPUT)

/* Stream lifecycle values stored in `RawStats.state`.
 * `blood_audio_stats` contract for backends:
 * - A live disconnected stream MUST return `BLOOD_AUDIO_OK` with
 *   `out->state == BLOOD_AUDIO_STATE_DISCONNECTED` and valid direction flags.
 * - A stale, closing, or closed handle returns `BLOOD_AUDIO_ERR_CLOSED`.
 * `Live` relies on this to validate empty-slice handle and direction before applying
 * disconnected-stream semantics (matching `Host.Memory`). */
#define BLOOD_AUDIO_STATE_RUNNING      0u
#define BLOOD_AUDIO_STATE_DISCONNECTED 1u
#define BLOOD_AUDIO_STATE_CLOSED       2u

/* Default-device wire convention for `blood_audio_open`:
 * `Live.open` encodes `device_id: .None` as the 1-byte sentinel `[0]` so no zero-length slice
 * crosses FFI. `device_id_len == 0` is also accepted as default device defensively.
 * Backends must separately reject malformed `ptr == NULL && len != 0u` as `ERR_INVALID`. */
static inline bool blood_audio_is_default_device(const uint8_t *ptr, size_t len) {
    return len == 0u || (len == 1u && ptr != NULL && ptr[0] == 0u);
}

/* Shared bounds (matching `pkg/audio/io/io.blood`). */
#define BLOOD_AUDIO_MAX_SLOTS        64u
#define BLOOD_AUDIO_MIN_RATE         1u
#define BLOOD_AUDIO_MAX_RATE         384000u
#define BLOOD_AUDIO_MAX_CHANNELS     32u
#define BLOOD_AUDIO_MAX_BUFFER_MS    60000u
#define BLOOD_AUDIO_MAX_OPEN_MS      60000u
#define BLOOD_AUDIO_MAX_DEVICE_ID    1024u
#define BLOOD_AUDIO_MAX_RING_BYTES   ((uint64_t)67108864u) /* 64 MiB */
#define BLOOD_AUDIO_TIMEOUT_INFINITE UINT64_MAX

/* Explicit ABI layout sanity checks mirroring `audio_host_abi_gen.h`. */
_Static_assert(sizeof(BloodAudioOpenInfo) == 32u, "BloodAudioOpenInfo size");
_Static_assert(_Alignof(BloodAudioOpenInfo) == 8u, "BloodAudioOpenInfo align");
_Static_assert(offsetof(BloodAudioOpenInfo, handle) == 0u, "BloodAudioOpenInfo.handle");
_Static_assert(offsetof(BloodAudioOpenInfo, sample_rate) == 8u, "BloodAudioOpenInfo.sample_rate");
_Static_assert(offsetof(BloodAudioOpenInfo, channels) == 12u, "BloodAudioOpenInfo.channels");
_Static_assert(offsetof(BloodAudioOpenInfo, pad) == 14u, "BloodAudioOpenInfo.pad");
_Static_assert(offsetof(BloodAudioOpenInfo, capacity_frames) == 16u, "BloodAudioOpenInfo.capacity_frames");
_Static_assert(offsetof(BloodAudioOpenInfo, os_error) == 24u, "BloodAudioOpenInfo.os_error");
_Static_assert(offsetof(BloodAudioOpenInfo, pad2) == 28u, "BloodAudioOpenInfo.pad2");

_Static_assert(sizeof(BloodAudioRawStats) == 40u, "BloodAudioRawStats size");
_Static_assert(_Alignof(BloodAudioRawStats) == 8u, "BloodAudioRawStats align");
_Static_assert(offsetof(BloodAudioRawStats, buffered_frames) == 0u, "BloodAudioRawStats.buffered_frames");
_Static_assert(offsetof(BloodAudioRawStats, capacity_frames) == 8u, "BloodAudioRawStats.capacity_frames");
_Static_assert(offsetof(BloodAudioRawStats, dropped_frames) == 16u, "BloodAudioRawStats.dropped_frames");
_Static_assert(offsetof(BloodAudioRawStats, xruns) == 24u, "BloodAudioRawStats.xruns");
_Static_assert(offsetof(BloodAudioRawStats, paused) == 32u, "BloodAudioRawStats.paused");
_Static_assert(offsetof(BloodAudioRawStats, state) == 36u, "BloodAudioRawStats.state");

_Static_assert(sizeof(size_t) >= sizeof(uint32_t), "size_t at least 32-bit");
_Static_assert(sizeof(float) == 4u, "IEEE-754 32-bit float required");

#endif /* BLOOD_AUDIO_HOST_ABI_H */
