# audio.io.native

Opt-in native audio host package (`namespace audio.io.native`) implementing `audio.io.Host` over a
7-symbol C11 ABI (`blood_audio_*`), paired with shared C11 real-time primitives.

- **Opt-in trust boundary:** Declares an `ffi` block compiling trusted native C code with host
  process privileges. Uses zero `unsafe` in Blood, and declares `caps: [.Fs]` solely to satisfy
  `audio.io`'s manifest cap (`audio.write_wav`). Consumers grant `allow_ffi: true` and provide
  `{ audio.io.native.Sys, audio.io.native.Live }` at an authorized root.
- **Platform status:** Linux uses `linux/audio_linux.c`, loading `libasound.so.2` lazily via
  `dlopen` (zero `libasound2-dev` build dependency, no `DT_NEEDED`, returning `Error.Unsupported`
  when absent) with a monotonic `open_timeout_ms` wait and an atomic pre-spawn permit cap of 8
  in-flight/orphaned opens so blocked `snd_pcm_hw_params` calls detach without `pthread_cancel`.
  macOS and Windows still compile `audio_stub.c`; WebAssembly short-circuits to `Error.Unsupported`.

## Files

- `package.blood` — manifest with `symbols: ["blood_audio_*"]` and per-OS C11 link blocks.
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
- `audio_stub.c` — `Unsupported` stub exporting all 7 `blood_audio_*` symbols.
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
