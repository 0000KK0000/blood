# audio.io

Pure-Blood audio device I/O service contract (`Host`), uniquely owned linear playback and capture
streams (`OutputStream`, `InputStream`), blocking one-shot helpers (`play_buffer`, `play_wav`),
zero-allocation channel remixing (`remix_into`), and deterministic test layers (`Host.Memory`,
`Host.Null`).

- **Capabilities & FFI:** Zero C FFI, zero `unsafe`, and zero calls to `std.sys.Fs`. The manifest
  declares `caps: [.Fs]` solely to satisfy `pkg/audio`'s manifest cap (`write_wav`).
- **Native host:** OS audio backends live in the separate opt-in `audio.io.native` package so pure
  libraries and tests never pull in native libraries or require `allow_ffi: true`.

## Modules

- `io.blood` — limit constants, `Direction`, `Format`, `StreamConfig`, `StreamId`, `OpenedStream`,
  `StreamStats`, `Error`, `shareable service Host`, and `sanitize_sample`.
- `stream.blood` — `validate_config`, `validate_frame_slice`, `duration_to_timeout_ms`,
  `linear struct OutputStream`, and `linear struct InputStream`.
- `play.blood` — zero-allocation `remix_into(src, src_channels, dst_channels, mut dst)` and
  blocking `play_buffer` / `play_wav` (reusing `audio.PolyphaseResampler` and `audio.decode_wav`).
- `memory.blood` — deterministic `Host.Memory` / `MemoryCtrl` (`AutoDrain` and `Manual` modes,
  error/format/disconnect/input injection, never sleeps) and stateless zero-allocation `Host.Null`.
- `io_tests.blood`, `play_tests.blood`, `memory_tests.blood` — hermetic tests with zero audible output.

## Contract Notes

- `write_within` and `read_within` return whole frame counts and return `0` on timeout or empty
  slice (never `Error.Timeout`).
- `drain_within` succeeds once buffered frames reach `0`, fails `Error.Timeout` if frames remain,
  and fails `Error.InvalidInput` immediately while paused.
- Slice lengths not divisible by `format.channels` fail `Error.InvalidInput`. Non-finite output
  samples (`NaN`, `±Inf`) are replaced with `0.0f32` via `sanitize_sample` at the output boundary.
- `remix_into` sanitizes non-finite source samples to `0.0f32` before mapping or `N -> 1` averaging.
- `Host.Null` is stateless (`/dev/null` sink and silent source): it validates config, slice
  alignment, and stream direction; `set_paused` is a no-op (`stats().paused` is always `false`),
  `drain_within` always succeeds, and stale `StreamId`s are not rejected after `close`.

## Quick Example

```blood
provide { audio.io.Host.Memory } {
    audio.io.MemoryCtrl.set_negotiated_format(
        .Output,
        .Some(audio.io.Format { sample_rate: 48000u32, channels: 1u16 }),
    )
    let clip = audio.Buffer.silent(44100u32, 441u64)
    audio.io.play_buffer(clip)?
    let recorded = audio.io.MemoryCtrl.recorded_outputs()
    assert recorded.len() == 1u64 && recorded[0].drained && recorded[0].closed
}
```
