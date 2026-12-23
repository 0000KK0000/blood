# audio.io.native

Opt-in native audio host package (`namespace audio.io.native`) implementing `audio.io.Host` over a
7-symbol C11 ABI (`blood_audio_*`), paired with shared C11 real-time primitives.

- **Opt-in trust boundary:** Declares an `ffi` block compiling trusted native C/Objective-C code
  with host process privileges. Uses zero `unsafe` in Blood, and declares `caps: [.Fs]` solely to
  satisfy `audio.io`'s manifest cap (`audio.write_wav`). Consumers grant `allow_ffi: true` and
  provide `{ audio.io.native.Sys, audio.io.native.Live }` at an authorized root.
- **Platform status:**
  - **Linux:** `linux/audio_linux.c`, loading `libasound.so.2` lazily via `dlopen` (zero
    `libasound2-dev` build dependency, no `DT_NEEDED`, returning `Error.Unsupported` when absent)
    with a monotonic `open_timeout_ms` wait and an atomic pre-spawn permit cap of 8
    in-flight/orphaned opens so blocked `snd_pcm_hw_params` calls detach without `pthread_cancel`.
  - **macOS:** `mac/audio_macos.m` (CoreAudio AUHAL `AudioUnit` + AVFoundation, compiled with
    `-fobjc-arc`). Output render and input capture callbacks are plain C functions with zero
    Objective-C/ARC sends, locks, allocations, or blocking calls. Capture checks microphone
    authorization strictly read-only via `+[AVCaptureDevice authorizationStatusForMediaType:]`
    and maps `Denied`, `Restricted`, and `NotDetermined` (plus any unknown status) to
    `Error.PermissionDenied` without ever triggering a macOS TCC permission dialog; host apps
    that want interactive consent must request it themselves (with `NSMicrophoneUsageDescription`
    in `Info.plist`) before opening an `InputStream`. Opens run on a detached helper thread using
    `pthread_cond_timedwait_relative_np`, a mutex-synchronized deadline-aware start-commit/abandon
    gate (so timed-out opens do not enter `AudioOutputUnitStart`, and a timeout racing after
    `AudioOutputUnitStart` is already entered immediately stops and destroys the unit on return),
    and the same 8-permit in-flight/orphan cap (no unbounded `pthread_join`). Device loss,
    `coreaudiod` restarts, and mid-stream format changes transition streams to
    `Error.DeviceDisconnected` via handle-token-indexed property listeners (with bounded non-RT
    retries on transient query errors, reserved retry-removal capacity with backpressure, and no
    raw-pointer UAF on concurrent `close`). If `AudioOutputUnitStop`, `AudioUnitUninitialize`,
    or `AudioComponentInstanceDispose` fails, callback-visible state is quarantined (with bounded
    admission and non-RT retry on later opens/closes) instead of freed.
  - **Windows:** `win/audio_win.c` (shared-mode event-driven WASAPI via `COBJMACROS`, linking
    `ole32` and `uuid` with inline `static const` GUIDs). All COM and WASAPI calls run on each
    stream's dedicated `COINIT_MULTITHREADED` worker thread (never on the caller's thread, which
    may be STA), with `open_timeout_ms` waiting and the same 8-permit in-flight/orphan cap
    (timed-out opens detach via `CloseHandle`, never `TerminateThread`). Supports 32-bit IEEE
    float, 16-bit PCM, and `WAVE_FORMAT_EXTENSIBLE` float32/PCM16 mix formats (reporting the
    device's actual negotiated rate and channel count), drains all queued capture packets per
    wake to tolerate stale WASAPI events, writes zero float32 frames without reading `data` when
    `AUDCLNT_BUFFERFLAGS_SILENT` is set, and maps device loss to `Error.DeviceDisconnected`.
    Note: the C11 state machine is verified on Linux via `-DBLOOD_AUDIO_TEST_HOOKS` (including
    ASan/UBSan/LSan and TSan); Windows SDK `<audioclient.h>` compilation requires a Windows host
    or Windows runner (`.github/workflows/windows.yml` does not run `pkg/audio/**` on PRs).
  - **WebAssembly:** Short-circuits to `Error.Unsupported`.
- **macOS verification note:** Tests emit no audio and never open the default output device or
  prompt TCC. In `mac/audio_macos_test.m` (`-DBLOOD_AUDIO_TEST_HOOKS`), missing or `NULL` hook
  providers fail closed and the real-UID translation check traps any unexpected `AudioUnit`
  creation or start call. In `mac_tests.blood`, `Live` verifies `Error.Closed` on unknown handles
  and looks up the sentinel nonexistent UID `blood-nonexistent-uid-0000`, which fails
  `Error.DeviceNotFound` (or `Error.PermissionDenied` / `Error.DeviceNotFound` for capture)
  before instantiating any `AudioUnit` (assuming no virtual audio driver registers that UID).

## Files

- `package.blood` — manifest with `symbols: ["blood_audio_*"]` and per-OS C11/ObjC link blocks.
- `sys.blood` — `@repr(C, nopad) @derive(abi.C, Copy, Eq, Show)` `OpenInfo` and `RawStats`, the
  `priv fn`-gated `Sys` extern service, and `host_abi_c_header()`.
- `live.blood` — status-code constants, `map_status`, `validate_open_info`, `decode_raw_stats`,
  `validate_empty_transfer`, and the stateless `Live` layer for `audio.io.Host`.
- `audio_host_abi_gen.h` — generated C11 header verified byte-for-byte against `host_abi_c_header()`.
- `audio_host_abi.h` — status codes, direction/flag/state constants, default-device sentinel helper,
  bounds, and `_Static_assert` checks.
- `audio_ring.h` — lock-free SPSC power-of-two interleaved `float` frame ring with separate 64-byte
  cache lines, wrapping `uint64_t` indices, acquire/release ordering, lock-free init verification,
  non-finite sample sanitization, and capture/playback xrun counters.
- `audio_signal.h` — lockless RT-to-waiter monotonic wake signal using a two-SC-fence Dekker barrier
  with distinct `WOKEN`/`TIMEOUT`/`ERROR` results (`eventfd` + `poll` on Linux, Mach semaphores on
  macOS, auto-reset `CreateEventW` on Windows).
- `audio_table.h` — 64-slot generation-tagged (`2^32 - 1` generations per slot, skipping `0`),
  borrow-counted handle table with per-slot non-RT I/O serialization locks and safe wakeup-and-drain
  close semantics.
- `linux/audio_linux.c`, `linux/audio_linux_test.c`, `linux_tests.blood` — Linux ALSA `dlopen`
  backend, hook-based C11 tests, and Blood harness.
- `mac/audio_macos.m`, `mac/audio_macos_test.m`, `mac_tests.blood` — macOS CoreAudio AUHAL +
  AVFoundation backend, hook-based Objective-C/C11 tests, and Blood harness.
- `win/audio_win.c`, `win/audio_win_test.c`, `win_tests.blood` — Windows shared-mode WASAPI
  backend, host-compilable hook-based C11 tests, and Blood harness.
- `audio_ring_test.c`, `audio_table_test.c` — standalone C11 concurrency, wraparound, and ABA tests.
- `abi_tests.blood`, `live_tests.blood` — ABI parity, C11 compilation, validation, and harness tests.

## Wiring Example

```blood
// In package.blood:
// deps: [Dep { name: "audio.io.native", caps: [.Fs], allow_ffi: true }]

provide { audio.io.native.Sys, audio.io.native.Live } {
    let stream = audio.io.OutputStream.open(audio.io.StreamConfig.playback())?
    defer audio.io.OutputStream.close(move stream)
    // ...
}
```
